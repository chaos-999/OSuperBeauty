extern int proc_active_next(int *cur);
#include "proc/proc.h"
#include "signal.h"
#include "memlayout.h"
#include "defs.h"
#include "errno.h"

extern char sig_trampoline[];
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
static uint64 sig_ctx_used;
static volatile int sig_ctx_busy;

static struct sig_context *sig_ctx_alloc(void)
{
    push_off();
    while (__sync_lock_test_and_set(&sig_ctx_busy, 1)) { }
    uint64 u = sig_ctx_used;
    int idx = -1;
    if (u != ~0ULL) {
        for (idx = 0; idx < SIG_CTX_POOL; idx++) {
            if (!(u & (1ULL << idx))) {
                sig_ctx_used = u | (1ULL << idx);
                break;
            }
        }
    }
    __sync_lock_release(&sig_ctx_busy);
    pop_off();
    if (idx >= 0) return &sig_ctx_pool[idx];
    return (struct sig_context *)kalloc();
}

static void sig_ctx_free(struct sig_context *ctx)
{
    if (ctx == 0) return;
    if (ctx >= &sig_ctx_pool[0] && ctx < &sig_ctx_pool[SIG_CTX_POOL]) {
        int idx = (int)(ctx - &sig_ctx_pool[0]);
        push_off();
        while (__sync_lock_test_and_set(&sig_ctx_busy, 1)) { }
        sig_ctx_used &= ~(1ULL << idx);
        __sync_lock_release(&sig_ctx_busy);
        pop_off();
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
    p->sig_context = 0;
}

// 清理信号处理系统
void sig_cleanup(struct proc *p) {
    acquire(&p->sig_handlers->lock);
    p->sig_handlers->refcount--;
    int refcount = p->sig_handlers->refcount;
    release(&p->sig_handlers->lock);

    if (refcount == 0) {
        kfree(p->sig_handlers);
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
int sig_register(int signum, struct sigaction *act, struct sigaction *oldact) {
    struct proc *p = myproc();

    if (!sig_valid(signum)) {
        return -1;
    }

    // SIGKILL和SIGSTOP不能被捕获或忽略
    if (signum == SIGKILL || signum == SIGSTOP) {
        return -1;
    }

    acquire(&p->sig_handlers->lock);

    if (oldact) {
        *oldact = p->sig_handlers->handlers[signum];
    }

    if (act) {
        p->sig_handlers->handlers[signum] = *act;
        // 确保不能屏蔽SIGKILL和SIGSTOP
        sig_delset(&p->sig_handlers->handlers[signum].sa_mask, SIGKILL);
        sig_delset(&p->sig_handlers->handlers[signum].sa_mask, SIGSTOP);
    }

    release(&p->sig_handlers->lock);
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
#define SIGFRAME_SIZE      1024
#define SIGFRAME_UC_OFF    128   /* siginfo_t is 128 bytes */
#define UC_SIGMASK_OFF     40
#define UC_MCONTEXT_OFF    176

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
void sig_handler_entry(struct proc *p, int signum, struct sigaction *sa) {
    // 分配信号上下文
    struct sig_context *ctx = sig_ctx_alloc();
    if (!ctx) {
        p->killed = 1;
        return;
    }

    // 保存当前状态
    ctx->saved_tf = *p->trapframe;
    ctx->old_mask = p->sig_blocked;
    ctx->prev = p->sig_context;
    ctx->frame_sp = 0;
    ctx->frame_uc = 0;
    p->sig_context = ctx;

    // 设置新的信号屏蔽字
    p->sig_blocked.__val[0] |= sa->sa_mask.__val[0];
    sig_addset(&p->sig_blocked, signum);

    /*
     * Build a real Linux rt_sigframe below the interrupted user stack.
     * Handlers that only take (int) ignore a1/a2; SA_SIGINFO handlers
     * (musl pthread_cancel, glibc) get valid siginfo/ucontext pointers.
     */
    uint64 sp = p->trapframe->sp;
    if (sp < 2 * PGSIZE || sp >= MAXVA) {
        p->killed = 1;
        p->exit_signal = SIGSEGV;
        return;
    }
    uint64 fsp = (sp - SIGFRAME_SIZE - 64) & ~(uint64)15;
    if (fsp < PGSIZE || fsp + SIGFRAME_SIZE >= sp) {
        p->killed = 1;
        p->exit_signal = SIGSEGV;
        return;
    }

    /*
     * 1 KiB on the kernel stack instead of a kalloc()ed page: kalloc zeroes
     * 4 KiB (and kfree fills 4 KiB with junk), so every signal used to pay
     * ~8 KiB of extra stores plus the buddy allocator walk.  Only
     * SIGFRAME_SIZE bytes are ever copied to user space, and this function
     * is never re-entered while one frame is live.
     */
    uint8 frame[SIGFRAME_SIZE];
    uint8 *buf = frame;
    memset(buf, 0, SIGFRAME_SIZE);
    /*
     * siginfo_t: si_signo, si_errno, si_code, then the _rt union at offset
     * 16.  SI_MESGQ deliveries (POSIX mqueue notification) carry si_pid,
     * si_uid and si_value there; every other signal keeps SI_USER.
     */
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
    *(int *)(buf + 0) = signum;
    *(int *)(buf + 4) = 0;
    *(int *)(buf + 8) = si_code;
    if (si_code == SI_MESGQ) {
        *(int *)(buf + 16) = si_pid;
        *(int *)(buf + 20) = si_uid;
        *(uint64 *)(buf + 24) = si_value;
    }
    // ucontext_t
    uint8 *uc = buf + SIGFRAME_UC_OFF;
    *(uint64 *)(uc + UC_SIGMASK_OFF) = ctx->old_mask.__val[0];
    fill_mcontext(uc + UC_MCONTEXT_OFF, &ctx->saved_tf);

    int copyerr = copyout(p->pagetable, fsp, (char *)buf, SIGFRAME_SIZE);
    if (copyerr < 0) {
        p->killed = 1;
        p->exit_signal = SIGSEGV;
        return;
    }

    ctx->frame_sp = fsp;
    ctx->frame_uc = fsp + SIGFRAME_UC_OFF;

    // 设置信号处理器执行环境
#ifdef RISCV
    p->trapframe->ra = SIG_TRAMPOLINE;
    p->trapframe->epc = (uint64)sa->sa_handler;
#elif defined(LOONGARCH)
    p->trapframe->ra = SIG_TRAMPOLINE;
    p->trapframe->era = (uint64)sa->sa_handler;
#endif
    p->trapframe->sp = fsp;
    p->trapframe->a0 = signum;
    p->trapframe->a1 = fsp;          /* &siginfo */
    p->trapframe->a2 = ctx->frame_uc; /* &ucontext */
}

// 投递信号
int sig_deliver(struct proc *p) {
    if (p->sig_pending == 0) {
        return 0;
    }

    acquire(&p->sig_handlers->lock);

    // 查找待处理的信号
    for (int sig = 1; sig <= MAX_SIGNALS; sig++) {
        if ((p->sig_pending & (1ULL << (sig - 1))) && !sig_ismember(&p->sig_blocked, sig)) {
            // 清除待处理标记
            p->sig_pending &= ~(1ULL << (sig - 1));

            struct sigaction *sa = &p->sig_handlers->handlers[sig];

            release(&p->sig_handlers->lock);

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
                acquire(&p->sig_handlers->lock);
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
                }
                return 1;  // 信号已投递
            }

            acquire(&p->sig_handlers->lock);
        }
    }

    release(&p->sig_handlers->lock);

    /* No handler was entered (ignored signal): undo the temporary mask. */
    if (p->sig_suspend_restore) {
        p->sig_blocked = p->sig_suspend_mask;
        p->sig_suspend_restore = 0;
    }
    return 0;
}

// 恢复信号处理前的上下文
void sig_restore_context(void) {
    struct proc *p = myproc();

    if (!p->sig_context) {
        p->killed = 1;
        return;
    }

    struct sig_context *ctx = p->sig_context;

    // 恢复原始状态
    *p->trapframe = ctx->saved_tf;
    /* uservec() takes tp (cpuid()) from here; the scheduler writes it per
     * dispatch, so restoring a saved trapframe must refresh it too. */
    p->trapframe->kernel_hartid = 0;
    p->sig_blocked = ctx->old_mask;

    /*
     * If a Linux rt_sigframe was handed to the handler, load the
     * (possibly rewritten) ucontext back.  musl's SIGCANCEL handler
     * redirects mcontext.pc to __cp_cancel and adds SIGCANCEL to
     * uc_sigmask; both changes must take effect here.
     */
    if (ctx->frame_uc) {
        /*
         * mcontext is 32 registers on RISC-V (epc lives inside the 256
         * bytes), but LoongArch stores sc_pc followed by 32 registers:
         * 33 * 8 bytes.  Sizing this for 32 words truncated the final
         * word, so LA rt_sigreturn restored $s8 from out-of-bounds
         * stack (LTP fcntl14 kept FILEDATA's base in s8 -> write(0x1cb)).
         */
#ifdef LOONGARCH
        uint8 ubuf[UC_MCONTEXT_OFF + 33 * sizeof(uint64)];
#else
        uint8 ubuf[UC_MCONTEXT_OFF + 32 * sizeof(uint64)];
#endif
        if (copyin(p->pagetable, (char *)ubuf, ctx->frame_uc, sizeof(ubuf)) == 0) {
            uint64 m0 = *(uint64 *)(ubuf + UC_SIGMASK_OFF);
            apply_mcontext(p->trapframe, ubuf + UC_MCONTEXT_OFF);
            /* SIGKILL/SIGSTOP can never be blocked, even via a sigframe. */
            m0 &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            p->sig_blocked.__val[0] = m0;
        }
    }

    // 释放上下文
    p->sig_context = ctx->prev;
    sig_ctx_free(ctx);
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
        acquire(&p->sig_handlers->lock);
        sig_handler_t h = p->sig_handlers->handlers[SIGCHLD].sa_handler;
        release(&p->sig_handlers->lock);
        if (h == SIG_DFL || h == SIG_IGN) return 0;
    }
    return 1;
}

/* Linux fork/clone without CLONE_SIGHAND: child inherits a *copy* of the
 * handler table and the blocked mask; pending signals are cleared. */
void sig_inherit(struct proc *dst, struct proc *src) {
    acquire(&src->sig_handlers->lock);
    for (int i = 1; i <= MAX_SIGNALS; i++)
        dst->sig_handlers->handlers[i] = src->sig_handlers->handlers[i];
    release(&src->sig_handlers->lock);
    dst->sig_blocked = src->sig_blocked;
    dst->sig_pending = 0;
}

/* Linux exec semantics: caught signals revert to SIG_DFL, ignored signals
 * stay ignored, and pending signal state from the old image is discarded.
 * Without this, a child inherits the shell's SIGSEGV/SIGCHLD handlers via
 * fork, then execs a new program whose address space does not contain the
 * old handler code; the first fault jumps into unmapped code on LA. */
void sig_reset_on_exec(struct proc *p) {
    for (int i = 1; i <= MAX_SIGNALS; i++) {
        if (p->sig_handlers->handlers[i].sa_handler != SIG_IGN) {
            p->sig_handlers->handlers[i].sa_handler = SIG_DFL;
            sig_emptyset(&p->sig_handlers->handlers[i].sa_mask);
            p->sig_handlers->handlers[i].sa_flags = 0;
            p->sig_handlers->handlers[i].sa_restorer = 0;
        }
    }
    p->sig_pending = 0;
    p->sigq_signo = 0;
    p->sig_context = 0;
}

/* Returns 1 when a stopped task was resumed, so the caller can wake its
 * parent (waitpid WCONTINUED) after dropping p->lock. */
static int signal_wake(struct proc *p, int sig) {
    int resumed = 0;

    p->sig_pending |= (1ULL << (sig - 1));
    if (sig == SIGKILL) {
        p->killed = 1;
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
    if ((sig == SIGKILL || !sig_ismember(&p->sig_blocked, sig)) &&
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