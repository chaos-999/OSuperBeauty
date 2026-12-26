extern int proc_active_next(int *cur);
#include "proc/proc.h"
#include "signal.h"
#include "memlayout.h"
#include "defs.h"
#include "errno.h"
#include "lock/fastlock.h"

extern char sig_trampoline[];

#define SIGFRAME_SIZE      1024
#define SIGFRAME_UC_OFF    128   /* siginfo_t is 128 bytes */
#define UC_SIGMASK_OFF     40
#define UC_MCONTEXT_OFF    176
#ifdef LOONGARCH
#define SIG_MCTX_BYTES     (33 * 8)  /* pc + 32 gregs */
#else
#define SIG_MCTX_BYTES     (32 * 8)  /* gregs[0] is pc */
#endif
// #ifdef RISCV
// extern char sig_handler[];
// #endif

extern struct proc proc[NPROC];

/*
 * v2203: signal context pool.  Every delivered signal used to kalloc() a 4 KiB
 * page (zeroing all of it under the buddy lock) and kfree() it on sigreturn.
 * struct sig_context is only a saved trapframe + mask + two pointers (~350 B),
 * and an empty-handler signal round trip does no other allocation, so the page
 * zeroing dominated signal latency (lmbench Signal handler overhead).
 * A small static pool avoids the buddy allocator entirely; overflow falls back
 * to kalloc()/kfree() so deep nesting and many concurrent tasks stay correct.
 */
#define SIG_CTX_POOL 64
static struct sig_context sig_ctx_pool[SIG_CTX_POOL];
/* One inline slot per process keeps the common single-level signal round
 * trip out of the global pool entirely (no lock, no bitmap atomic ops). */
static struct sig_context sig_ctx_inline[NPROC];
static uint64 sig_ctx_used;
static struct spinlock sig_ctx_lock;

/* Index of the lowest set bit in a non-zero 64-bit mask (the kernel link
 * has no libgcc, so __builtin_ctzll would reference __ctzdi2). */
static const unsigned char sig_lowbit_tab[64] = {
    0, 1, 48, 2, 57, 49, 28, 3, 61, 58, 50, 42, 38, 29, 17, 4,
    62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12, 5,
    63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
    46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19, 9, 13, 8, 7, 6,
};
static inline int sig_lowbit(uint64 x) {
    return (int)sig_lowbit_tab[((x & (0ULL - x)) * 0x03f79d71b4cb0a89ULL) >> 58];
}

/*
 * Resident single-page reader for the saved rt_sigframe ucontext.  The
 * address in ctx->frame_uc is kernel-generated from a checked fsp
 * (>= PGSIZE, frame within MAXVA, 64-byte aligned), so the generic range
 * and shadow checks of uvm_quick_userptr() are redundant here: only the
 * page-crossing check and the present/user PTE check are required.
 */
static inline void *sig_quick_ucptr(pagetable_t pagetable, uint64 va) {
    if (PGROUNDDOWN(va) != PGROUNDDOWN(va + UC_MCONTEXT_OFF + SIG_MCTX_BYTES - 1))
        return 0;
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    struct uvm_pt_cache_entry *e = uvm_pt_cache;
    pte_t *pt;
    if (e[0].pg == pagetable && e[0].base == base)
        pt = e[0].pt;
    else if (e[1].pg == pagetable && e[1].base == base)
        pt = e[1].pt;
    else
        return uvm_quick_userptr(pagetable, va, UC_MCONTEXT_OFF + SIG_MCTX_BYTES, 0);
    if (!pt) return 0;
    pte_t pte = pt[PX(0, va)];
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return (void *)(pa + (va & (PGSIZE - 1)));
}

/*
 * Only the prefix of the 1 KiB rt_sigframe that carries siginfo, the
 * ucontext header/mask and the saved GP context (plus the first fp-state
 * slot) is ever consumed by the kernel or the libc return path.  The
 * remaining padding bytes need not be zeroed on every signal delivery.
 * 576 bytes = 9 RV cache blocks = 18 LASX stores on LA.
 */
#define SIGFRAME_CLEAR     ((UC_MCONTEXT_OFF + SIG_MCTX_BYTES + 128 + 63) & ~63ULL)
#ifdef RISCV
static inline void sig_clear_frame(uint8 *p) {
    uint64 a = (uint64)p;
    asm volatile(
        "mv t0, %0\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        "addi t0, t0, 64\n\t"
        ".word 0x0042a00f\n\t"
        :
        : "r"(a)
        : "t0", "memory");
}
#endif

static inline int sighand_lock_insert(struct proc *p) {
    return fastspin_enter(&p->sig_handlers->lock);
}

static inline void sighand_lock_remove(struct proc *p, int was_on) {
    fastspin_exit(&p->sig_handlers->lock, was_on);
}

static inline int sig_ctx_is_inline(struct sig_context *ctx)
{
    return (uint64)ctx >= (uint64)&sig_ctx_inline[0] &&
           (uint64)ctx < (uint64)&sig_ctx_inline[NPROC];
}

static __attribute__((noinline)) struct sig_context *sig_ctx_alloc_slow(struct proc *p)
{
    int was_on = fastspin_enter(&sig_ctx_lock);
    uint64 u = sig_ctx_used;
    int idx = -1;
    if (u == 0) {
        /* Common case: no signal context live, slot 0 is the lowest free. */
        idx = 0;
        sig_ctx_used = 1;
    } else if (u != ~0ULL) {
        uint64 inv = ~u;
        if (inv) {
            idx = sig_lowbit(inv);
            if (idx >= SIG_CTX_POOL) idx = -1;
        }
        if (idx >= 0) sig_ctx_used = u | (1ULL << idx);
    }
    fastspin_exit(&sig_ctx_lock, was_on);
    if (idx >= 0) return &sig_ctx_pool[idx];
    return (struct sig_context *)kalloc();
}

static inline struct sig_context *sig_ctx_alloc(struct proc *p)
{
    if (p->sig_context == 0)
        return &sig_ctx_inline[p->pslot];
    return sig_ctx_alloc_slow(p);
}

static void sig_ctx_free(struct sig_context *ctx)
{
    if (ctx == 0) return;
    if (sig_ctx_is_inline(ctx)) return;
    if (ctx >= &sig_ctx_pool[0] && ctx < &sig_ctx_pool[SIG_CTX_POOL]) {
        int idx = (int)(ctx - &sig_ctx_pool[0]);
        int was_on = fastspin_enter(&sig_ctx_lock);
        sig_ctx_used &= ~(1ULL << idx);
        fastspin_exit(&sig_ctx_lock, was_on);
        return;
    }
    kfree(ctx);
}

// 初始化进程的信号处理系统
void sig_init(struct proc *p) {
    /* v2203: kalloc() zeroed a whole 4 KiB page and then the loop below
     * rewrote every default field with zero (SIG_DFL == 0).  Zero only the
     * actual struct size from a non-zeroed block instead. */
    p->sig_handlers = (struct sig_handlers *)kmalloc_nz(sizeof(struct sig_handlers));
    if (!p->sig_handlers) {
        panic("sig_init: out of memory");
    }

    memset(p->sig_handlers, 0, sizeof(struct sig_handlers));
    initlock(&p->sig_handlers->lock, "sighandlers");
    p->sig_handlers->refcount = 1;  // 初始引用计数为 1

    sig_emptyset(&p->sig_blocked);
    p->sig_pending = 0;
    proc_fast_sync(p);
    p->sig_context = 0;
}

/* Allocation-only variant for fork()/clone() without CLONE_SIGHAND: the
 * caller immediately overwrites the whole handlers[] array in sig_inherit(),
 * so zeroing the ~2 KiB array here was pure duplicate work.  On any early
 * failure freeproc() only reads refcount/lock, which are initialised. */
void sig_init_defer(struct proc *p) {
    p->sig_handlers = (struct sig_handlers *)kmalloc_nz(sizeof(struct sig_handlers));
    if (!p->sig_handlers) {
        panic("sig_init: out of memory");
    }
    initlock(&p->sig_handlers->lock, "sighandlers");
    p->sig_handlers->refcount = 1;
    sig_emptyset(&p->sig_blocked);
    p->sig_pending = 0;
    proc_fast_sync(p);
    p->sig_context = 0;
}

// 清理信号处理系统
void sig_cleanup(struct proc *p) {
    int refcount;
    struct sig_handlers *sh = p->sig_handlers;
    /* a80: non-leader thread reap holds p->lock with interrupts off on one
     * hart; plain refcount decrement avoids the atomic handler-table lock
     * pair per pthread exit.  Shared CLONE_SIGHAND processes and the last
     * reference still take the lock (and free below). */
    if (p->tid != p->tgid && sh->refcount > 1) {
        refcount = --sh->refcount;
    } else {
        int was_on = sighand_lock_insert(p);
        sh->refcount--;
        refcount = sh->refcount;
        sighand_lock_remove(p, was_on);
    }

    if (refcount == 0) {
        kfree(sh);
        p->sig_handlers = 0;
    }

    // 清理所有挂起的信号上下文
    struct sig_context *ctx = p->sig_context;
    while (ctx) {
        struct sig_context *next = ctx->prev;
        sig_ctx_free(ctx);
        ctx = next;
    }
    p->sig_context = 0;
}

// 注册信号处理器
int sig_register(struct proc *p, int signum, struct sigaction *act, struct sigaction *oldact) {
    if (!sig_valid(signum)) {
        return -1;
    }

    // SIGKILL和SIGSTOP不能被捕获或忽略
    if (signum == SIGKILL || signum == SIGSTOP) {
        return -1;
    }

    /* A private handler table (the common single-threaded case) cannot be
     * changed by another task, so skip the atomic lock pair entirely. */
    int locked = p->sig_handlers->refcount != 1;
    int was_on = 0;
    if (locked) was_on = sighand_lock_insert(p);

    if (oldact) {
        *oldact = p->sig_handlers->handlers[signum];
    }

    if (act) {
        p->sig_handlers->handlers[signum] = *act;
        // 确保不能屏蔽SIGKILL和SIGSTOP
        p->sig_handlers->handlers[signum].sa_mask.__val[0] &=
            ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
        p->sig_handlers->changed_mask |= 1ULL << (signum - 1);
    }

    if (locked) sighand_lock_remove(p, was_on);
    return 0;
}

// 修改信号屏蔽字
int sig_mask_change(struct proc *p, int how, sigset_t *set, sigset_t *oldset) {

    if (oldset) {
        *oldset = p->sig_blocked;
    }

    if (!set) {
        return 0;
    }

    switch (how) {
        case SIG_BLOCK:
            p->sig_blocked.__val[0] |= set->__val[0];
            break;
        case SIG_UNBLOCK:
            p->sig_blocked.__val[0] &= ~set->__val[0];
            break;
        case SIG_SETMASK:
            p->sig_blocked = *set;
            break;
        default:
            return -1;
    }

    // 确保SIGKILL和SIGSTOP永远不被屏蔽
    sig_delset(&p->sig_blocked, SIGKILL);
    sig_delset(&p->sig_blocked, SIGSTOP);

    return 0;
}

// 默认信号处理
void sig_default_action(struct proc *p, int signum) {
    switch (signum) {
        case SIGHUP:
        case SIGINT:
        case SIGQUIT:
        case SIGILL:
        case SIGTRAP:
        case SIGABRT:
        case SIGBUS:
        case SIGFPE:
        case SIGKILL:
        case SIGSEGV:
        case SIGPIPE:
        case SIGALRM:
        case SIGTERM:
        case SIGUSR1:
        case SIGUSR2:
        /* Linux default actions for the remaining terminating signals.
         * waitpid01 raises every signal with a terminating default and
         * expects WIFSIGNALED(); SIGPOLL, SIGPROF and SIGSTKFLT were
         * silently ignored, so those children exited with status 0. */
        case SIGSTKFLT:
        case SIGXCPU:
        case SIGXFSZ:
        case SIGVTALRM:
        case SIGPROF:
        case SIGIO:
        case SIGPWR:
        case SIGSYS:
            // 终止进程
            p->killed = 1;
            proc_fast_sync(p);
            p->exit_signal = signum;
            break;

        case SIGCHLD:
            // 忽略子进程状态改变
            break;

        case SIGCONT:
            /* signal_wake()已经唤醒 STOPPED 任务；这里无需额外动作。 */
            break;

        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
            /* Linux job control: SIG_DFL stop signals suspend the task
             * until SIGCONT.  waitpid(WUNTRACED) must see the event. */
            proc_stop(p, signum);
            break;

        default:
            // 其他信号默认忽略
            break;
    }
}

/*
 * ---------------------------------------------------------------------
 * Linux SA_SIGINFO frame
 *
 * glibc and musl (riscv64 and loongarch64) both hand handlers
 *   (signum, siginfo_t *, ucontext_t *)
 * and their ucontext_t layout is
 *   0   uc_flags
 *   8   uc_link
 *   16  stack_t uc_stack            (24 bytes)
 *   40  sigset_t uc_sigmask         (128 bytes)
 *   168 padding to 16-byte alignment of mcontext
 *   176 uc_mcontext
 *       riscv64:     u64 gregs[32]; gregs[0] = pc
 *       loongarch64: u64 pc; u64 gregs[32]
 *
 * musl's SIGCANCEL handler (pthread_cancel.c) does:
 *   sigaddset(&uc->uc_sigmask, SIGCANCEL)   -> ucontext + 40
 *   UC_REG(uc, IP) = __cp_cancel            -> ucontext + 176
 * and returns through the signal trampoline.  The kernel's rt_sigreturn
 * therefore has to load the modified context back from user memory,
 * exactly like Linux does.
 * ---------------------------------------------------------------------
 */
#ifdef RISCV
static void fill_mcontext(uint8 *mc, struct trapframe *tf) {
    uint64 *g = (uint64 *)mc;
    g[0] = tf->epc;
    g[1] = tf->ra;
    g[2] = tf->sp;
    g[3] = tf->gp;
    g[4] = tf->tp;
    g[5] = tf->t0;
    g[6] = tf->t1;
    g[7] = tf->t2;
    g[8] = tf->s0;
    g[9] = tf->s1;
    g[10] = tf->a0;
    g[11] = tf->a1;
    g[12] = tf->a2;
    g[13] = tf->a3;
    g[14] = tf->a4;
    g[15] = tf->a5;
    g[16] = tf->a6;
    g[17] = tf->a7;
    g[18] = tf->s2;
    g[19] = tf->s3;
    g[20] = tf->s4;
    g[21] = tf->s5;
    g[22] = tf->s6;
    g[23] = tf->s7;
    g[24] = tf->s8;
    g[25] = tf->s9;
    g[26] = tf->s10;
    g[27] = tf->s11;
    g[28] = tf->t3;
    g[29] = tf->t4;
    g[30] = tf->t5;
    g[31] = tf->t6;
}

static void apply_mcontext(struct trapframe *tf, uint8 *mc) {
    uint64 *g = (uint64 *)mc;
    tf->epc = g[0];
    tf->ra = g[1];
    tf->sp = g[2];
    tf->gp = g[3];
    tf->tp = g[4];
    tf->t0 = g[5];
    tf->t1 = g[6];
    tf->t2 = g[7];
    tf->s0 = g[8];
    tf->s1 = g[9];
    tf->a0 = g[10];
    tf->a1 = g[11];
    tf->a2 = g[12];
    tf->a3 = g[13];
    tf->a4 = g[14];
    tf->a5 = g[15];
    tf->a6 = g[16];
    tf->a7 = g[17];
    tf->s2 = g[18];
    tf->s3 = g[19];
    tf->s4 = g[20];
    tf->s5 = g[21];
    tf->s6 = g[22];
    tf->s7 = g[23];
    tf->s8 = g[24];
    tf->s9 = g[25];
    tf->s10 = g[26];
    tf->s11 = g[27];
    tf->t3 = g[28];
    tf->t4 = g[29];
    tf->t5 = g[30];
    tf->t6 = g[31];
}
#elif defined(LOONGARCH)
static void fill_mcontext(uint8 *mc, struct trapframe *tf) {
    uint64 *m = (uint64 *)mc;
    uint64 *g = &m[1];
    m[0] = tf->era;
    g[0] = 0;           /* r0 */
    g[1] = tf->ra;
    g[2] = tf->tp;
    g[3] = tf->sp;
    g[4] = tf->a0;
    g[5] = tf->a1;
    g[6] = tf->a2;
    g[7] = tf->a3;
    g[8] = tf->a4;
    g[9] = tf->a5;
    g[10] = tf->a6;
    g[11] = tf->a7;
    g[12] = tf->t0;
    g[13] = tf->t1;
    g[14] = tf->t2;
    g[15] = tf->t3;
    g[16] = tf->t4;
    g[17] = tf->t5;
    g[18] = tf->t6;
    g[19] = tf->t7;
    g[20] = tf->t8;
    g[21] = tf->r21;
    g[22] = tf->fp;
    g[23] = tf->s0;
    g[24] = tf->s1;
    g[25] = tf->s2;
    g[26] = tf->s3;
    g[27] = tf->s4;
    g[28] = tf->s5;
    g[29] = tf->s6;
    g[30] = tf->s7;
    g[31] = tf->s8;
}

static void apply_mcontext(struct trapframe *tf, uint8 *mc) {
    uint64 *m = (uint64 *)mc;
    uint64 *g = &m[1];
    tf->era = m[0];
    tf->ra = g[1];
    tf->tp = g[2];
    tf->sp = g[3];
    tf->a0 = g[4];
    tf->a1 = g[5];
    tf->a2 = g[6];
    tf->a3 = g[7];
    tf->a4 = g[8];
    tf->a5 = g[9];
    tf->a6 = g[10];
    tf->a7 = g[11];
    tf->t0 = g[12];
    tf->t1 = g[13];
    tf->t2 = g[14];
    tf->t3 = g[15];
    tf->t4 = g[16];
    tf->t5 = g[17];
    tf->t6 = g[18];
    tf->t7 = g[19];
    tf->t8 = g[20];
    tf->r21 = g[21];
    tf->fp = g[22];
    tf->s0 = g[23];
    tf->s1 = g[24];
    tf->s2 = g[25];
    tf->s3 = g[26];
    tf->s4 = g[27];
    tf->s5 = g[28];
    tf->s6 = g[29];
    tf->s7 = g[30];
    tf->s8 = g[31];
}
#endif

// 处理信号入口
/*
 * Slow frame construction: copyout of the 1 KiB frame when the destination
 * crosses a page or is not resident.  Kept out of the hot function so the
 * resident path does not pay a 1120-byte stack frame/prologue.
 */
static __attribute__((noinline)) int sig_handler_entry_slow(
    struct proc *p, int signum, int si_code, int si_pid, int si_uid,
    uint64 si_value, uint64 fsp, uint64 old_mask, struct trapframe *tf) {
    uint8 frame[SIGFRAME_SIZE];
    uint8 *buf = frame;
    memset(buf, 0, SIGFRAME_UC_OFF + UC_MCONTEXT_OFF);
    *(int *)(buf + 0) = signum;
    *(int *)(buf + 4) = 0;
    *(int *)(buf + 8) = si_code;
    if (si_code == SI_MESGQ) {
        *(int *)(buf + 16) = si_pid;
        *(int *)(buf + 20) = si_uid;
        *(uint64 *)(buf + 24) = si_value;
    }
    uint8 *uc = buf + SIGFRAME_UC_OFF;
    *(uint64 *)(uc + UC_SIGMASK_OFF) = old_mask;
    fill_mcontext(uc + UC_MCONTEXT_OFF, tf);
    memset(buf + SIGFRAME_UC_OFF + UC_MCONTEXT_OFF + SIG_MCTX_BYTES, 0,
           SIGFRAME_SIZE - (SIGFRAME_UC_OFF + UC_MCONTEXT_OFF + SIG_MCTX_BYTES));
    return copyout(p->pagetable, fsp, (char *)buf, SIGFRAME_SIZE);
}

void sig_handler_entry(struct proc *p, int signum, struct sigaction *sa) {
    // 分配信号上下文
    struct sig_context *ctx = sig_ctx_alloc(p);
    if (!ctx) {
        p->killed = 1;
        proc_fast_sync(p);
        return;
    }

    // 保存当前状态
    ctx->old_mask = p->sig_blocked;
    ctx->prev = p->sig_context;
    ctx->frame_uc = 0;
    p->sig_context = ctx;

    // 设置新的信号屏蔽字（单字直接合并，避免通用 word 索引计算）
    p->sig_blocked.__val[0] |= sa->sa_mask.__val[0] | (1ULL << (signum - 1));

    /*
     * Build a real Linux rt_sigframe below the interrupted user stack.
     * Handlers that only take (int) ignore a1/a2; SA_SIGINFO handlers
     * (musl pthread_cancel, glibc) get valid siginfo/ucontext pointers.
     */
    struct trapframe *tf = p->trapframe;
    uint64 sp = tf->sp;
    if (sp < 2 * PGSIZE || sp >= MAXVA) {
        p->killed = 1;
        proc_fast_sync(p);
        p->exit_signal = SIGSEGV;
        return;
    }
    /* Keep the frame 64-byte aligned so the RV cbo.zero clear needs no
     * unaligned head loop and the ABI's 16-byte stack alignment holds. */
    uint64 fsp = (sp - SIGFRAME_SIZE - 64) & ~(uint64)63;
    if (fsp < PGSIZE || fsp + SIGFRAME_SIZE >= sp) {
        p->killed = 1;
        proc_fast_sync(p);
        p->exit_signal = SIGSEGV;
        return;
    }

    int si_code = 0;
    uint64 si_value = 0;
    int si_pid = 0, si_uid = 0;
    if (p->sigq_signo == signum) {
        si_code = p->sigq_code;
        si_value = p->sigq_value;
        si_pid = p->sigq_pid;
        si_uid = p->sigq_uid;
        p->sigq_signo = 0;
    }

    /*
     * fsp has already passed the stack-range checks above and is 64-byte
     * aligned.  Resolve the leaf PTE directly: only the page-crossing check
     * (the frame may straddle a page when the slow path is needed), the
     * cached leaf-table lookup and the writable-PTE checks remain.
     */
    void *up = NULL;
    {
        uint64 va0 = PGROUNDDOWN(fsp);
        if (PGROUNDDOWN(fsp + SIGFRAME_SIZE - 1) == va0) {
            uint64 base = fsp & ~(uint64)UVM_CHUNK_MASK;
            struct uvm_pt_cache_entry *e = uvm_pt_cache;
            pte_t *pt;
            if (e[0].pg == p->pagetable && e[0].base == base)
                pt = e[0].pt;
            else if (e[1].pg == p->pagetable && e[1].base == base)
                pt = e[1].pt;
            else
                pt = uvm_2m_pt_walk(p->pagetable, base);
            if (pt) {
                pte_t pte = pt[PX(0, fsp)];
                if ((pte & (PTE_V | PTE_U | PTE_W)) == (PTE_V | PTE_U | PTE_W) &&
                    !(pte & PTE_COW) && !is_zero_page(PTE2PA(pte))) {
                    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
                    pa |= DMWIN_MASK;
#endif
                    up = (void *)(pa + (fsp - va0));
                }
            }
        }
    }
    int copyerr;
    if (up) {
        uint8 *ub = (uint8 *)up;
#ifdef RISCV
        sig_clear_frame(ub);
#else
        memset(ub, 0, SIGFRAME_CLEAR);
#endif
        *(int *)(ub + 0) = signum;
        *(int *)(ub + 8) = si_code;
        if (si_code == SI_MESGQ) {
            *(int *)(ub + 16) = si_pid;
            *(int *)(ub + 20) = si_uid;
            *(uint64 *)(ub + 24) = si_value;
        }
        uint8 *uc = ub + SIGFRAME_UC_OFF;
        *(uint64 *)(uc + UC_SIGMASK_OFF) = ctx->old_mask.__val[0];
        fill_mcontext(uc + UC_MCONTEXT_OFF, tf);
        copyerr = 0;
    } else {
        copyerr = sig_handler_entry_slow(p, signum, si_code, si_pid, si_uid,
                                         si_value, fsp, ctx->old_mask.__val[0], tf);
    }
    if (copyerr < 0) {
        p->killed = 1;
        proc_fast_sync(p);
        p->exit_signal = SIGSEGV;
        return;
    }

    ctx->frame_uc = fsp + SIGFRAME_UC_OFF;

    // 设置信号处理器执行环境
#ifdef RISCV
    tf->ra = SIG_TRAMPOLINE;
    tf->epc = (uint64)sa->sa_handler;
#elif defined(LOONGARCH)
    tf->ra = SIG_TRAMPOLINE;
    tf->era = (uint64)sa->sa_handler;
#endif
    tf->sp = fsp;
    tf->a0 = signum;
    tf->a1 = fsp;          /* &siginfo */
    tf->a2 = ctx->frame_uc; /* &ucontext */
}

// 投递信号
int sig_deliver(struct proc *p) {
    if (p->sig_pending == 0) {
        return 0;
    }

    /*
     * Scan only the pending-and-unblocked bitmask: the old loop tested all
     * 64 signal numbers with a per-bit sig_ismember() check, so SIGUSR1
     * alone walked ten signals.  __builtin_ctzll jumps straight to the
     * lowest deliverable signal, matching the old ascending order.
     */
    for (;;) {
        uint64 vis = p->sig_pending & ~p->sig_blocked.__val[0];
        if (!vis)
            break;
        int sig = sig_lowbit(vis) + 1;

        struct sig_handlers *sh = p->sig_handlers;
        int locked = sh->refcount != 1;
        int was_on = 0;
        if (locked) was_on = sighand_lock_insert(p);
        p->sig_pending &= ~(1ULL << (sig - 1));
        proc_fast_sync(p);
        struct sigaction *sa = &sh->handlers[sig];
        if (locked) sighand_lock_remove(p, was_on);

        /*
         * A traced task stops for every signal that is about to be
         * delivered (Linux signal-delivery-stop) so the tracer can
         * inspect it; the tracer's PTRACE_CONT decides whether the
         * signal is delivered.  SIGKILL is not stoppable.  The signal
         * was consumed above, so a plain PTRACE_CONT (data 0)
         * suppresses it, as on Linux.
         */
        if (p->ptraced && sig != SIGKILL) {
            proc_ptrace_stop(p, sig);
            continue;
        }

        if (sa->sa_handler == SIG_DFL) {
            sig_default_action(p, sig);
        } else if (sa->sa_handler != SIG_IGN) {
            sig_handler_entry(p, sig, sa);
            /*
             * rt_sigsuspend: the handler must see the temporary mask
             * while running, but sigreturn has to restore the mask the
             * caller had before sigsuspend.  sig_handler_entry() saved
             * the temporary mask in ctx->old_mask; replace it.
             */
            if (p->sig_suspend_restore) {
                if (p->sig_context)
                    p->sig_context->old_mask = p->sig_suspend_mask;
                p->sig_suspend_restore = 0;
                proc_fast_sync(p);
            }
            return 1;  // 信号已投递
        }
    }

    /* No handler was entered (ignored signal): undo the temporary mask. */
    if (p->sig_suspend_restore) {
        p->sig_blocked = p->sig_suspend_mask;
        p->sig_suspend_restore = 0;
        proc_fast_sync(p);
    }
    return 0;
}

// 恢复信号处理前的上下文
/*
 * Common restore helper.  When direct != 0 and the saved frame is a single
 * resident page, returns the kernel direct-map pointer to its mcontext
 * without writing the trapframe (the fast rt_sigreturn path restores the
 * hardware registers straight from it); returns 0 when the fallback wrote
 * the trapframe or the task was killed.
 */
static uint64 sig_restore_common(struct proc *p, int direct) {
    if (!p->sig_context) {
        p->killed = 1;
        proc_fast_sync(p);
        return 0;
    }

    struct sig_context *ctx = p->sig_context;
    uint64 direct_mc = 0;
    int restored = 0;
    if (ctx->frame_uc) {
        void *up = sig_quick_ucptr(p->pagetable, ctx->frame_uc);
        if (up) {
            uint8 *ub = (uint8 *)up;
            uint64 m0 = *(uint64 *)(ub + UC_SIGMASK_OFF);
            if (!direct)
                apply_mcontext(p->trapframe, ub + UC_MCONTEXT_OFF);
            else
                direct_mc = (uint64)(ub + UC_MCONTEXT_OFF);
            m0 &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            p->sig_blocked.__val[0] = m0;
            restored = 1;
        } else {
            uint8 ubuf[UC_MCONTEXT_OFF + SIG_MCTX_BYTES];
            if (copyin(p->pagetable, (char *)ubuf, ctx->frame_uc,
                       sizeof(ubuf)) == 0) {
                uint64 m0 = *(uint64 *)(ubuf + UC_SIGMASK_OFF);
                apply_mcontext(p->trapframe, ubuf + UC_MCONTEXT_OFF);
                m0 &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
                p->sig_blocked.__val[0] = m0;
                restored = 1;
            }
        }
    }
    if (!restored) {
        p->killed = 1;
        proc_fast_sync(p);
        p->exit_signal = SIGSEGV;
        p->sig_blocked = ctx->old_mask;
        direct_mc = 0;
    }

    p->sig_context = ctx->prev;
    if (ctx != &sig_ctx_inline[p->pslot])
        sig_ctx_free(ctx);
    return direct_mc;
}

void sig_restore_context(struct proc *p) {
    sig_restore_common(p, 0);
}

uint64 sig_restore_context_direct(struct proc *p) {
    return sig_restore_common(p, 1);
}

void sig_apply_mcontext(struct proc *p, uint64 mctx) {
    apply_mcontext(p->trapframe, (uint8 *)mctx);
}

int signal_pending(struct proc *p) {
    return (p->sig_pending & ~p->sig_blocked.__val[0]) != 0;
}

/* Like signal_pending() but matches Linux's "ignored signals don't interrupt
 * a blocking syscall" rule: a pending SIGCHLD whose disposition is SIG_DFL
 * (whose default action is ignore) or SIG_IGN must not cause EINTR.  Sleeping
 * threads whose sibling exits otherwise wake up early. */
int signal_pending_interruptible(struct proc *p) {
    uint64 pend = p->sig_pending & ~p->sig_blocked.__val[0];
    if (!pend) return 0;
    uint64 chld = 1ULL << (SIGCHLD - 1);
    if (pend == chld) {
        int was_on = sighand_lock_insert(p);
        sig_handler_t h = p->sig_handlers->handlers[SIGCHLD].sa_handler;
        sighand_lock_remove(p, was_on);
        if (h == SIG_DFL || h == SIG_IGN) return 0;
    }
    return 1;
}

/* Linux fork/clone without CLONE_SIGHAND: child inherits a *copy* of the
 * handler table and the blocked mask; pending signals are cleared. */
void sig_inherit(struct proc *dst, struct proc *src) {
    int was_on = sighand_lock_insert(src);
    struct sig_handlers *shd = dst->sig_handlers;
    struct sig_handlers *shs = src->sig_handlers;
    uint64 mask = shs->changed_mask;
    memset(shd->handlers, 0, sizeof(shd->handlers));
    shd->changed_mask = mask;
    if (__builtin_expect(mask != 0, 0)) {
        for (int i = 0; i < MAX_SIGNALS; i++) {
            if (mask & (1ULL << i))
                shd->handlers[i + 1] = shs->handlers[i + 1];
        }
    }
    sighand_lock_remove(src, was_on);
    dst->sig_blocked = src->sig_blocked;
    dst->sig_pending = 0;
    proc_fast_sync(dst);
}

/* Linux exec semantics: caught signals revert to SIG_DFL, ignored signals
 * stay ignored, and pending signal state from the old image is discarded.
 * Without this, a child inherits the shell's SIGSEGV/SIGCHLD handlers via
 * fork, then execs a new program whose address space does not contain the
 * old handler code; the first fault jumps into unmapped code on LA. */
void sig_reset_on_exec(struct proc *p) {
    uint64 mask = p->sig_handlers->changed_mask;
    for (int i = 1; i <= MAX_SIGNALS; i++) {
        if (!(mask & (1ULL << (i - 1)))) continue;
        if (p->sig_handlers->handlers[i].sa_handler != SIG_IGN) {
            p->sig_handlers->handlers[i].sa_handler = SIG_DFL;
            sig_emptyset(&p->sig_handlers->handlers[i].sa_mask);
            p->sig_handlers->handlers[i].sa_flags = 0;
            p->sig_handlers->handlers[i].sa_restorer = 0;
            p->sig_handlers->changed_mask &= ~(1ULL << (i - 1));
        }
    }
    p->sig_pending = 0;
    proc_fast_sync(p);
    p->sigq_signo = 0;
    p->sig_context = 0;
}

/* Returns 1 when a stopped task was resumed, so the caller can wake its
 * parent (waitpid WCONTINUED) after dropping p->lock. */
static int signal_wake(struct proc *p, int sig) {
    int resumed = 0;

    p->sig_pending |= (1ULL << (sig - 1));
    proc_fast_sync(p);
    if (sig == SIGKILL) {
        p->killed = 1;
        proc_fast_sync(p);
        p->exit_signal = SIGKILL;
    }
    if (p->state == STOPPED) {
        if (sig == SIGKILL) {
            proc_set_runnable(p);
            resumed = 1;
        } else if (sig == SIGCONT && !p->ptrace_stopped) {
            /* Linux consumes the stop; the parent gets one WCONTINUED.
             * A ptrace stop is only resumed by PTRACE_CONT/PTRACE_DETACH,
             * so SIGCONT must not clear it (Linux ptrace semantics). */
            p->stop_signal = 0;
            p->stop_reported = 0;
            p->cont_reported = 1;
            proc_set_runnable(p);
            resumed = 1;
        }
    }
    /* Any unblocked signal must interrupt a kernel sleep (futex/sem_wait,
     * nanosleep, pipe, ...), not just SIGKILL.  pthread_cancel/tkill is a
     * normal signal and otherwise leaves the target asleep forever. */
    if ((sig == SIGKILL ||
         !(p->sig_blocked.__val[0] & (1ULL << (sig - 1)))) &&
        p->state == SLEEPING)
        proc_set_runnable(p);
    return resumed;
}

// 发送信号到进程
int send_signal(int pid, int sig) {
    if (!sig_valid(sig)) return -EINVAL;
    struct proc *p = proc_lookup_id(pid, 0);   /* returns p->lock held */
    if (!p) return -ESRCH;
    int notify = signal_wake(p, sig);
    release(&p->lock);
    if (notify) proc_wake_parent(p);
    return 0;
}

/*
 * mq_notify(SIGEV_SIGNAL) delivery.  The kernel signal is process-directed
 * (Linux uses PIDTYPE_TGID) and carries a SI_MESGQ siginfo payload; the
 * per-signal payload slot is consumed by sig_handler_entry().
 */
int send_signal_mesgq(int pid, int sig, uint64 value, int spid, int suid) {
    if (!sig_valid(sig)) return -EINVAL;
    struct proc *p = proc_lookup_id(pid, 0);   /* returns p->lock held */
    if (!p) return -ESRCH;
    p->sigq_signo = sig;
    p->sigq_code = SI_MESGQ;
    p->sigq_value = value;
    p->sigq_pid = spid;
    p->sigq_uid = suid;
    int notify = signal_wake(p, sig);
    release(&p->lock);
    if (notify) proc_wake_parent(p);
    return 0;
}

// 发送信号到指定线程（pthread_cancel/tkill/tgkill 走这里）
int send_signal_tid(int tid, int sig) {
    if (!sig_valid(sig)) return -EINVAL;
    struct proc *p = proc_lookup_id(tid, 1);   /* returns p->lock held */
    if (!p) return -ESRCH;
    int notify = signal_wake(p, sig);
    release(&p->lock);
    if (notify) proc_wake_parent(p);
    return 0;
}

/*
 * Linux kill(-1, sig) semantics: deliver to every process the caller may
 * signal, except the caller itself and PID 1 (init).  LTP leaves live
 * grandchildren reparented to init; without this they stay runnable and
 * stretch every pipe/sleep round trip by the length of the run queue,
 * which is what made lmbench's pipe latency jump from 9.5ms to 1.7s.
 */
int send_signal_all(int sig) {
    if (!sig_valid(sig))
        return -EINVAL;

    struct proc *self = myproc();
    struct proc *p;
    int n = 0;

    int cur = 0, sl;
    while ((sl = proc_active_next(&cur)) >= 0) {
        p = &proc[sl];
        acquire(&p->lock);
        if (p->state != UNUSED && p->state != ZOMBIE &&
            p != self && p->pid != 1) {
            /* Linux only signals processes the caller has permission for;
             * init and the LTP runner are root, so the uid check is a
             * no-op there but keeps unprivileged callers correct. */
            if (self->euid == 0 || p->uid == self->uid || p->euid == self->euid ||
                p->suid == self->euid) {
                int notify = signal_wake(p, sig);
                n++;
                release(&p->lock);
                if (notify) proc_wake_parent(p);
                continue;
            }
        }
        release(&p->lock);
    }
    return n;
}

// 发送信号到线程
int send_signal_thread(int tid, int sig) {
    return send_signal_tid(tid, sig);
}