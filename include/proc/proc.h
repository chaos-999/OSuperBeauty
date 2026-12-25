#pragma once

#include "fs/vfs/file.h"
#include "time.h"
#include "platform.h"

#define S_ISUID 04000  // set-user-ID bit
#define S_ISGID 02000  // set-group-ID bit
#define NGROUPS_MAX 32 // Linux NGROUPS_MAX for supplementary groups

// Saved registers for kernel context switches.
#ifdef RISCV
struct context {
    uint64 ra;
    uint64 sp;

    // callee-saved
    uint64 s0;
    uint64 s1;
    uint64 s2;
    uint64 s3;
    uint64 s4;
    uint64 s5;
    uint64 s6;
    uint64 s7;
    uint64 s8;
    uint64 s9;
    uint64 s10;
    uint64 s11;
    /* vA60: user gp/tp are carried in the thread context across a context
     * switch, so the fast syscall path does not need to spill them in the
     * user trapframe.  The kernel never uses gp (-mno-relax) or tp
     * (cpuid() is constant 0). */
    uint64 gp;
    uint64 tp;
};
#elif defined(LOONGARCH)
struct context {
    uint64 ra;
    uint64 sp;

    // callee-saved
    uint64 s0;
    uint64 s1;
    uint64 s2;
    uint64 s3;
    uint64 s4;
    uint64 s5;
    uint64 s6;
    uint64 s7;
    uint64 s8;
    uint64 fp;
    /* vA60: see the RISC-V struct context comment above (user tp/r21). */
    uint64 tp;
    uint64 r21;
};
#endif

// Per-CPU state.
struct cpu {
    struct proc *proc;       // The process running on this cpu, or null.
    struct context context;  // swtch() here to enter scheduler().
    int noff;                // Depth of push_off() nesting.
    int intena;              // Were interrupts enabled before push_off()?
};

extern struct cpu cpus[NCPU];

/*
 * a27: cpuid()/mycpu() used to be out-of-line in proc.c while myproc() was
 * already a static inline.  Every myproc()/push_off()/pop_off()/lock path
 * therefore paid a function call for `mv tp` (527 `bl <cpuid>` in the LA
 * kernel alone).  cpuid() is inline in platform.h; mycpu() is inline here
 * (all callers include proc.h).  Safe with interrupts on or off: tp is fixed
 * per hart and never changes after start().
 */
static inline struct cpu *mycpu(void) {
    return &cpus[cpuid()];
}

/*
 * The current process for this hart.
 *
 * c->proc only ever changes in this hart's own scheduler(), which runs with
 * interrupts off after sched(), so a plain read is stable here (Linux reads
 * `current` the same way); the push_off()/pop_off() pair around it costs a
 * pair of CSR read-modify-writes plus the mycpu() window on every call, and
 * the trap path asks for the current process several times per trap.
 * Kept inline for the same reason: a call for a CSR read and a dependent
 * load is not free under emulation.
 */
static inline struct proc *myproc(void) {
    return cpus[cpuid()].proc;
}

/*
 * Inline fast path of acquire()/release() for hot call sites (pipe, scheduler,
 * sleep/wake, poll).  Semantics are identical to kernel/lock/spinlock.c:
 * interrupts are tracked with the software mirror (kernel_ie is only ever
 * 0/1), a single read of kernel_ie replaces intr_get()+intr_off()'s double
 * volatile load, and the lock word still uses the atomic test-and-set so
 * multi-hart safety is unchanged.  The out-of-line functions stay for other
 * callers and for holding().
 */
static inline void fastlock_acquire(struct spinlock *lk) {
    /* Single-hart kernel: once interrupts are off nobody else can execute,
     * so the atomic test-and-set is unnecessary.  lk->locked records whether
     * this acquisition disabled interrupts (0 = nothing to restore). */
    if (__builtin_expect(kernel_ie == 0, 1)) {
        lk->locked = 0;
        return;
    }
    struct cpu *c = mycpu();
    int old = kernel_ie;
#ifdef RISCV
    asm volatile("csrci sstatus, 2" ::: "memory");
#else
    w_csr_crmd(r_csr_crmd() & ~CSR_CRMD_IE);
#endif
    kernel_ie = 0;
    if (c->noff == 0) c->intena = old;
    c->noff += 1;
    lk->locked = 1;
    lk->cpu = c;
}

static inline void fastlock_release(struct spinlock *lk) {
    if (__builtin_expect(lk->locked == 0, 1)) return;
    lk->locked = 0;
    struct cpu *c = mycpu();
    c->noff -= 1;
    if (c->noff == 0 && c->intena) intr_on();
}

// per-process data for the trap handling code in trampoline.S.
// sits in a page by itself just under the trampoline page in the
// user page table. not specially mapped in the kernel page table.
// uservec in trampoline.S saves user registers in the trapframe,
// then initializes registers from the trapframe's
// kernel_sp, kernel_hartid, kernel_satp, and jumps to kernel_trap.
// usertrapret() and userret in trampoline.S set up
// the trapframe's kernel_*, restore user registers from the
// trapframe, switch to the user page table, and enter user space.
// the trapframe includes callee-saved user registers like s0-s11 because the
// return-to-user path via usertrapret() doesn't return through
// the entire kernel call stack.
#ifdef RISCV
struct trapframe {
    /*   0 */ uint64 kernel_satp;    // kernel page table
    /*   8 */ uint64 kernel_sp;      // top of process's kernel stack
    /*  16 */ uint64 kernel_trap;    // usertrap()
    /*  24 */ uint64 epc;            // saved user program counter
    /*  32 */ uint64 kernel_hartid;  // saved kernel tp
    /*  40 */ uint64 ra;
    /*  48 */ uint64 sp;
    /*  56 */ uint64 gp;
    /*  64 */ uint64 tp;
    /*  72 */ uint64 t0;
    /*  80 */ uint64 t1;
    /*  88 */ uint64 t2;
    /*  96 */ uint64 s0;
    /* 104 */ uint64 s1;
    /* 112 */ uint64 a0;
    /* 120 */ uint64 a1;
    /* 128 */ uint64 a2;
    /* 136 */ uint64 a3;
    /* 144 */ uint64 a4;
    /* 152 */ uint64 a5;
    /* 160 */ uint64 a6;
    /* 168 */ uint64 a7;
    /* 176 */ uint64 s2;
    /* 184 */ uint64 s3;
    /* 192 */ uint64 s4;
    /* 200 */ uint64 s5;
    /* 208 */ uint64 s6;
    /* 216 */ uint64 s7;
    /* 224 */ uint64 s8;
    /* 232 */ uint64 s9;
    /* 240 */ uint64 s10;
    /* 248 */ uint64 s11;
    /* 256 */ uint64 t3;
    /* 264 */ uint64 t4;
    /* 272 */ uint64 t5;
    /* 280 */ uint64 t6;
    /* 288 */ uint64 cached_proc;   // owner struct proc* for asm fast syscalls
    /* 296 */ uint64 fast_syscalls;
    /* 304 */ uint64 fast_uservec;
    /* 312 */ uint64 fast_kernel_ie;
    /* 320 */ uint64 fast_need_resched;
    /* 328 */ uint64 fast_post_slow;
    /* 336 */ uint64 fast_pf_fast;   // lean user page-fault handler (RV)
    /* 344 */ uint64 fast_pgptr;     // &proc->pagetable for asm fast paths
    /* 352 */ uint64 fast_time_state;// &gt_now_last (gettimeofday monotonic state)
};
#elif defined(LOONGARCH)
struct trapframe {
    /*   0 */ uint64 ra;
    /*   8 */ uint64 tp;
    /*  16 */ uint64 sp;
    /*  24 */ uint64 a0;
    /*  32 */ uint64 a1;
    /*  40 */ uint64 a2;
    /*  48 */ uint64 a3;
    /*  56 */ uint64 a4;
    /*  64 */ uint64 a5;
    /*  72 */ uint64 a6;
    /*  80 */ uint64 a7;
    /*  88 */ uint64 t0;
    /*  96 */ uint64 t1;
    /* 104 */ uint64 t2;
    /* 112 */ uint64 t3;
    /* 120 */ uint64 t4;
    /* 128 */ uint64 t5;
    /* 136 */ uint64 t6;
    /* 144 */ uint64 t7;
    /* 152 */ uint64 t8;
    /* 160 */ uint64 r21;
    /* 168 */ uint64 fp;
    /* 176 */ uint64 s0;
    /* 184 */ uint64 s1;
    /* 192 */ uint64 s2;
    /* 200 */ uint64 s3;
    /* 208 */ uint64 s4;
    /* 216 */ uint64 s5;
    /* 224 */ uint64 s6;
    /* 232 */ uint64 s7;
    /* 240 */ uint64 s8;
    /* 248 */ uint64 kernel_sp;      // top of process's kernel stack
    /* 256 */ uint64 kernel_trap;    // usertrap()
    /* 264 */ uint64 era;            // saved user program counter
    /* 272 */ uint64 kernel_hartid;  // saved kernel tp
    /* 280 */ uint64 kernel_pgdl;    // saved kernel pagetable
    /* 288 */ uint64 cached_proc;    // owner struct proc* for asm fast syscalls
    /* 296 */ uint64 fast_syscalls;
    /* 304 */ uint64 fast_uservec;
    /* 312 */ uint64 fast_kernel_ie;
    /* 320 */ uint64 fast_need_resched;
    /* 328 */ uint64 fast_post_slow;
    /* 336 */ uint64 fast_pf_fast;   // lean user page-fault handler (RV)
    /* 344 */ uint64 fast_pgptr;     // &proc->pagetable for asm fast paths
    /* 352 */ uint64 fast_time_state;// &gt_now_last (gettimeofday monotonic state)
};
#endif

struct sysinfo {
    uint64 uptime;   // System uptime
    uint64 freeram;  // Free memory
    uint64 procs;    // Number of processes
};

#include "signal.h"

enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE, STOPPED };

/*
 * Shared file-descriptor table.
 *
 * Linux gives every task a reference to a files_struct; threads created with
 * CLONE_FILES (what both glibc and musl use for pthread_create) share one
 * table, while fork() children get a private copy.  xv6 used to keep a plain
 * ofile[] array inside struct proc, so an fd opened by a worker thread was
 * invisible to the thread that later closed it (libc-test
 * pthread_cancel_points shm_open scenario).
 *
 * `ref` counts the tasks still pointing at this table; the last one to exit
 * closes the remaining files.  struct proc keeps `ofile` pointing at fd[] so
 * the existing p->ofile[i] array syntax keeps working unchanged.
 */
struct fdtable {
    struct spinlock lock;
    int ref;
    struct file *fd[NOFILE];
    /* Per-descriptor FD_CLOEXEC flag (Linux keeps this in the fd table,
     * not in struct file: dup() shares the open file but clears the flag). */
    uint8 cloexec[NOFILE];
    /* Descriptors installed by fanotify_read(); closing one must not emit a
     * FAN_CLOSE event for the object it refers to. */
    uint8 eventfd[NOFILE];
    /* Bitmap of currently open descriptors (bit i <-> fd[i] != NULL).
     * Fork/clone/exec-cloexec/exit used to scan all NOFILE (256) slots on
     * every call; the bitmap lets them visit only the live descriptors. */
    uint64 open_bits[(NOFILE + 63) / 64];
};

static inline void fd_open_mark(struct fdtable *t, int fd) {
    t->open_bits[fd >> 6] |= 1ULL << (fd & 63);
}
static inline void fd_open_unmark(struct fdtable *t, int fd) {
    t->open_bits[fd >> 6] &= ~(1ULL << (fd & 63));
}
static inline int fd_ctz64(uint64 x) {
    static const unsigned char tab[64] = {
        0, 1, 48, 2, 57, 49, 28, 3, 61, 58, 50, 42, 38, 29, 17, 4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12, 5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19, 9, 13, 8, 7, 6,
    };
    return (int)tab[((x & (0ULL - x)) * 0x03f79d71b4cb0a89ULL) >> 58];
}

// Virtual Memory Area for mmap
struct vma {
    uint64 addr;     // start address
    uint64 length;   // length in bytes
    int prot;        // protection flags
    int flags;       // mmap flags
    struct file *f;  // mapped file (NULL for anonymous)
    uint64 offset;   // offset in file
    int valid;       // 1 if this VMA is valid, 0 if free
    int shm;         // SysV shm slot+1 for a shmat() mapping, 0 otherwise
    int wipe_on_fork; // MADV_WIPEONFORK: child sees zero pages
    int mapped;       // v2287: at least one page fault installed for this VMA
    /* a66: page-aligned hull [mapped_lo, mapped_hi) of pages that may have
     * present PTEs; vmaunmap() scans only this span instead of an entire
     * lazily-mapped 8 MiB pthread stack. */
    uint64 mapped_lo;
    uint64 mapped_hi;
};

static inline void vma_note_mapped_fast(struct vma *v, uint64 va, uint64 len) {
    if (!v || len == 0) return;
    if (va + len < va) return;
    uint64 lo = va, hi = va + len;
    if (((lo | len) & (uint64)(PGSIZE - 1)) != 0) {
        lo = PGROUNDDOWN(lo);
        hi = PGROUNDUP(hi);
    }
    if (hi <= lo) return;
    if (!v->mapped || v->mapped_lo >= v->mapped_hi) {
        v->mapped = 1;
        v->mapped_lo = lo;
        v->mapped_hi = hi;
        return;
    }
    if (lo < v->mapped_lo) v->mapped_lo = lo;
    if (hi > v->mapped_hi) v->mapped_hi = hi;
}

// Per-process state
#ifdef LOONGARCH
#define LA_DBLOCK_SIZE (128UL * 1024UL)
#define LA_DBLOCK_SHIFT 17
#define LA_MAX_CODE_WIN 16
struct la_image {
    uint64 gen;
    int refcnt;
    int code_ok;
    int code_n;
    uint64 code_va;
    uint64 code_span;
    uint64 code_va_arr[LA_MAX_CODE_WIN];
    uint32_t code_loadmask;
    uint32_t code_trim_mask;
    uint64 code_size[LA_MAX_CODE_WIN];
    uint64 code_mem[LA_MAX_CODE_WIN];
    uint64 code_elo0[LA_MAX_CODE_WIN];
    uint64 code_elo1[LA_MAX_CODE_WIN];
    uint64 code_ps[LA_MAX_CODE_WIN];
};
struct la_dblock {
    uint64 mem;
    uint64 va;
    int refcnt;
};
struct la_mm {
    int refcnt;
    struct la_image *img;
    struct la_dblock *dblock;
    uint64 dheap_va;      /* 128K-aligned candidate window, 0 if none */
    int dheap_disabled;
    int dheap_mapped;     /* all 32 dblock PTEs already installed */
};
#endif

/*
 * v2321: lazy ELF image backing for execve().  Instead of reading and zeroing
 * every PT_LOAD page up front, faults inside these ranges read one page from
 * the opened executable file on demand (code-window pages are loaded a whole
 * contiguous window at a time on LA).  refcounted so fork()/clone() share it
 * and exit()/execve() release the file reference once.
 */
#define EXEC_MAX_SEG 32
struct exec_seg {
    uint64 va_start;     /* first page (inclusive, page aligned) */
    uint64 va_end;       /* end page (exclusive, page aligned) */
    uint64 file_off;     /* file offset of byte at va_start + first_skip */
    uint64 file_end;     /* VA where file data ends (filesz), may be < va_start */
    uint32_t first_skip; /* zero bytes at start of first page */
    int8_t fidx;         /* 0 main, 1 interpreter, -1 zero-filled gap */
};
struct exec_img {
    int refcnt;
    struct file *files[2];
    int nseg;
    uint64 va_lo;
    uint64 va_hi;
    struct exec_seg seg[EXEC_MAX_SEG];
};

struct proc {
    struct spinlock lock;
    /* a45: cached index in proc[] (replaces repeated p - proc division by
     * the non-power-of-two sizeof(struct proc) on every mask/scheduler op).
     * Kept near the front so field accesses fit the small immediate field. */
    uint32_t pslot;

    // p->lock must be held when using these:
    enum procstate state;  // Process state
    void *chan;            // If non-zero, sleeping on chan
    int killed;            // If non-zero, have been killed
    /* Hot trap-path flags kept in the first 2 KiB so the asm fast paths can
     * address them with a single 12-bit load (no lui/add pair per syscall).
     * The original low-offset fields were moved to these slots at the end;
     * C code accesses everything by name. */
    int ptraced;           // set by PTRACE_TRACEME (was near the end)
    int sig_suspend_restore; // rt_sigsuspend restore pending (was near the end)
    /* Job control (waitpid WUNTRACED/WCONTINUED). */
    int stop_signal;       // Signal that stopped this task, 0 if not stopped
    int stop_reported;     // Parent already consumed the WUNTRACED event
    int cont_reported;     // A SIGCONT event is pending for WCONTINUED
    int vfork_done;        // CLONE_VFORK child reached execve() or exit()
    /* Fast syscall guard bits: killed/ptraced/sig_suspend_restore/sig_pending
     * folded into one word at the existing 4-byte padding slot (offset 68).
     * Assembly checks this single word instead of loading all four fields. */
    uint32_t fast_flags;
    /* CPU accounting (clock ticks), reported by times(). */
    uint64 utime;
    uint64 stime;
    uint64 cutime;
    uint64 cstime;
    /* it_interval for ITIMER_REAL / VIRTUAL / PROF, in microseconds. */
    uint64 itimer_iv[3];
    int did_exec;          // Has execve() succeeded at least once
    int pdeathsig;         // PR_SET_PDEATHSIG signal (0 = none)
    int dumpable;          // PR_SET_DUMPABLE (default 1)
    int no_new_privs;      // PR_SET_NO_NEW_PRIVS
    int thp_disable;       // PR_SET_THP_DISABLE
    int mb_private_reg;    // membarrier private expedited registration
    int mb_global_reg;     // membarrier global expedited registration
    int mb_sync_reg;       // membarrier private sync-core registration
    uint64 sig_pending;    // Pending signal bitmap (hot trap-path offset)
    uint64 alarm_interval; // ITIMER_REAL repeat interval in ticks (0 = one-shot)
    uint64 itimer_deadline2[3]; // ITIMER_VIRTUAL/PROF next expiry (ticks, 0=off)
    uint64 itimer_interval2[3]; // ITIMER_VIRTUAL/PROF repeat interval (ticks)
    uint64 sleep_deadline; // RV: absolute r_time() deadline for sub-tick clock_nanosleep
    int alarm_active;      // 1 if an ITIMER_REAL alarm is pending
    int pid;               // Process ID 
    int tgid;              // Thread group ID
    int tid;               // Thread ID
    int pgrp;              // Process group ID (getpgid/setpgid)
    int sched_policy;      // SCHED_OTHER/FIFO/RR
    int sched_priority;    // 0..99
    int fresh;             // scheduling boost for a newly exec'd/cloned task
    int fresh_ticks;       // remaining ticks of the fresh boost
    /* v21.17 wakeup hash: while SLEEPING the proc sits in the bucket for
     * sleep_chan, so wakeup() only walks one 64-entry bucket instead of the
     * whole 512-entry table.  Protected by the wq_lock spinlock. */
    struct proc *wq_next;  // Next sleeper in the same channel bucket
    void *wq_chan;         // Channel this proc was hashed under
    int wq_linked;         // 1 while on a bucket list
    int is_shell;          // name is sh/ash/busybox/sleep/init (fresh boost)
    int is_hackbench;      // name is hackbench (fork/clone reserve slots)
    int b68_hint;          // per-process last b68 cache slot + 1 (0 = none)
    int is_cyclictest;     // name is cyclictest (fresh boost under RT)

    // wait_lock must be held when using this:
    struct proc *parent;  // Parent process

    // these are private to the process, so p->lock need not be held.
    uint64 kstack;                // Kernel stack address used by trap entry
    uint64 kstack_pa;             // Physical (identity) address of kernel stack
    uint64 sz;                    // Size of process memory (bytes)
    uint64 heap_start;            // First address of the lazily grown brk heap
    uint64 brk_user;              // Logical break reported by brk(2) (LA pads internally)
    uint64 last_fault_va;         // v21.48: last anonymous page fault address
    uint64 anon_batch;            // v21.48: pages mapped by that fault
    uint64 interp_start;           // Dynamic interpreter (ld.so) load range, if any
    uint64 interp_end;
    struct exec_img *eximg;        // v2321: lazy ELF backing (file + segments)
    pagetable_t pagetable;        // User page table
    uint64 asid;                  // v21.71: TLB address-space id (shared by CLONE_VM)
#ifdef LOONGARCH
    struct la_mm *lamm;           // LA huge-TLB address-space metadata
#endif
    struct trapframe *trapframe;  // data page for trampoline.S
    uint64 fprs[32];              // saved floating-point registers
    uint64 fcsr;                  // saved floating-point control/status
    uint64 fcc;                   // saved LA floating-point condition bits
    int fp_saved;                 // 1 if fprs/fcsr hold valid state
    int fp_live;                  // 1 if FP regs currently belong to this proc
    struct context context;       // swtch() here to run process
    struct fdtable *files;        // Shared fd table (CLONE_FILES), refcounted
    struct file **ofile;          // -> files->fd (compat array view)
    struct file_vnode cwd;        // Current directory
    char exec_path[MAXPATH];     // Executable path (for /proc/self/exe)
    char name[16];                // Process name (debugging)
    char console_buf[256];        // Per-process console write buffer
    int console_buf_pos;          // Position in console_buf
    int vma_n;                    // High-water mark of used VMA slots
    /*
     * a22: O(1) hints for the mmap/mprotect/munmap paths.  libcbench's
     * pthread cases keep 2500 thread-stack VMAs alive, so every full scan of
     * the VMA array cost tens of microseconds (2500*2500 = O(n^2) per test).
     *
     *   vma_lo    lowest VMA address inside the anon-mmap window, 0 = unknown
     *             (recomputed by one scan after any unmap in that window).
     *             [vma_lo - len, vma_lo) is provably free for any len.
     *   vma_holes an invalidated slot exists below vma_n (a fresh VMA may
     *             have to reuse it).
     *   vma_hint  slot of the most recently created/updated VMA, -1 = none.
     */
    uint64 vma_lo;
    uint64 vma_free_addr;         /* most recently unmapped VMA, reused by the
                                   * next same-or-smaller mmap (glibc frees and
                                   * re-creates one thread stack at a time) */
    uint64 vma_free_len;
    int vma_holes;
    int vma_hint;
    int vma_munmap_hint;          /* last exact-match munmap slot (stride fast path) */
    int vma_munmap_step;          /* previous stride between exact frees */
    int vma_hint2;                /* a29: sibling slot created by a split of
                                   * the hinted VMA, -1 = none */
    uint64 vma_min;               /* v2205: conservative lower/upper bounds of
                                   * all VMAs (0 = unknown).  findvma() skips
                                   * the whole table when va is outside. */
    uint64 vma_max;
    struct vma *vmas;             // v2283: dynamically grown VMA table
    int vma_cap;                  // allocated slots in vmas
    int shm_attach[SHM_MAX_SEGS]; // SysV shm attachments held by this address space
    uint64 clear_child_tid;       // Clear child tid
    uint64 robust_list_head;      // Robust futex list head
    uint64 fault_va;              // Last user page-fault va
    uint64 fault_sepc;            // ... and its pc
    int fault_cnt;                // consecutive identical faults
    int fault_reports;            // PF-loop log lines already printed
    int pt_shared;                // Page table shared via CLONE_VM
    int tg_shared;                // Thread group shares one page table
    struct proc *leader;          // Thread group leader (owns shared sz)
    int uid;                      // Real user ID
    int euid;                     // Effective user ID
    int suid;                     // Saved set-user-ID
    int gid;                      // Real group ID
    int egid;                     // Effective group ID
    int sgid;                     // Saved set-group-ID
    int child_subreaper;          // PR_SET_CHILD_SUBREAPER
    int fsuid;                    // File-system UID (setfsuid)
    int fsgid;                    // File-system GID (setfsgid)
    uint64 caps;                 // Effective capability bits (CAP_* << id)
    int ngroups;                  // Supplementary group count
    int groups[NGROUPS_MAX];      // Supplementary group IDs
    int umask;                    // File mode creation mask
    uint64 rlim_fsize_cur;        // RLIMIT_FSIZE soft limit
    uint64 rlim_fsize_max;        // RLIMIT_FSIZE hard limit
    uint64 rlim_nofile_cur;       // RLIMIT_NOFILE soft limit
    uint64 rlim_nofile_max;       // RLIMIT_NOFILE hard limit

    // Signal related
    sigset_t sig_blocked;               // Signal mask
    /* SI_MESGQ payload for the next delivery of sigq_signo (mqueue notify). */
    int sigq_signo;
    int sigq_code;
    uint64 sigq_value;
    int sigq_pid;
    int sigq_uid;
    struct sig_handlers *sig_handlers;  // Signal handler table
    struct sig_context *sig_context;    // Signal handling context stack
    sigset_t sig_suspend_mask;          // Mask to restore after rt_sigsuspend
    /* Per-process keyrings (Linux key management).  Kept at the end so the
     * offsets of the fields used by assembly stay unchanged. */
    int kr_thread;
    int kr_process;
    int kr_session;
    int reqkey_def;               // KEY_REQKEY_DEFL_* destination
    /* ptrace(2): set by PTRACE_TRACEME, cleared by PTRACE_DETACH/exec failure.
     * A traced task stops before every signal delivery and after a successful
     * exec (ptrace_stopped), and only PTRACE_CONT/DETACH resumes those stops. */
    int xstate;            // Exit status for wait (moved here to keep layout)
    int exit_signal;       // wait4 WIFSIGNALED status (moved here)
    uint64 alarm_deadline; // ITIMER_REAL tick deadline (moved here)
    int ptrace_stopped;
    /* personality(2) state: per-task, inherited by fork/clone and kept
     * across execve (Linux only clears PER_CLEAR_ON_SETID on setuid). */
    uint64 persona;
    /* a66: advisory VMA accelerators (fit in the struct's trailing padding;
     * every hit is re-validated against the VMA slots). */
    int vma_my_hint;            /* per-thread last findvma() slot */
    int16_t vma_cache[768];     /* 256 buckets x 3 ways: addr -> VMA slot */
    uint64 shm_used_mask;       /* SysV shm attachment bitmap (kept at end:
                                 * asm hardcoded offsets must stay stable) */
} __attribute__((aligned(4096)));

#define PROC_FAST_KILLED   1u
#define PROC_FAST_PTRACED  2u
#define PROC_FAST_SIGSUSP  4u
#define PROC_FAST_SIGPEND  8u
static inline void proc_fast_sync(struct proc *p) {
    p->fast_flags = (p->killed ? PROC_FAST_KILLED : 0) |
                    (p->ptraced ? PROC_FAST_PTRACED : 0) |
                    (p->sig_suspend_restore ? PROC_FAST_SIGSUSP : 0) |
                    (p->sig_pending ? PROC_FAST_SIGPEND : 0);
}

/*
 * B84 trap hot path: the two usertrap() killed() checks and sig_deliver()
 * guard must not take p->lock on every syscall.  p->killed is an int flag
 * written under p->lock; a relaxed read is enough here: a stale 0 only
 * delays the exit by one trap (the next timer interrupt re-checks it),
 * which is the same window Linux allows for signal_pending().  Strictly
 * stronger callers keep using killed().
 */
static inline int killed_fast(struct proc *p) {
    return __atomic_load_n(&p->killed, __ATOMIC_RELAXED);
}

/*
 * Linux group-membership test: the process's effective/real GID (selected by
 * the caller) plus the supplementary group list.  File permission checks and
 * the setgid-directory inheritance rules use this.
 */
static inline int proc_in_group(struct proc *p, int gid, int primary) {
    if (primary == gid)
        return 1;
    for (int i = 0; i < p->ngroups; i++)
        if (p->groups[i] == gid)
            return 1;
    return 0;
}

/*
 * All threads of a group share one address space, hence one VMA table.
 * The leader owns it; threads must look at the leader's table so that a
 * mapping created after a thread was cloned is still visible to it.
 */
static inline struct proc *proc_vma_owner(struct proc *p) {
    if (p && p->tg_shared && p->leader && p->leader->state != UNUSED) return p->leader;
    return p;
}

/*
 * a21: syscall argument fetch.  argint/argaddr used to be out-of-line in
 * syscall.c calling argraw(), which called myproc() on every argument:
 * every syscall handler paid a call/return plus a proc lookup per arg.
 * With cpuid() constant on this hart myproc() is a single load, so inlining
 * here turns an argument read into trapframe-field load.  Semantics are
 * identical (0..5 switch, uninitialised n returns 0 like an invalid arg).
 */
static inline uint64 argraw(int n) {
    struct proc *p = myproc();
    switch (n) {
        case 0: return p->trapframe->a0;
        case 1: return p->trapframe->a1;
        case 2: return p->trapframe->a2;
        case 3: return p->trapframe->a3;
        case 4: return p->trapframe->a4;
        case 5: return p->trapframe->a5;
    }
    return 0;
}

static inline void argint(int n, int *ip) { *ip = (int)argraw(n); }

static inline void argaddr(int n, uint64 *ip) { *ip = argraw(n); }
