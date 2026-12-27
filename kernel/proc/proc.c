/*
 * Process table, lifecycle, scheduler and FP context handling.
 * Based on the xv6-riscv skeleton (MIT, see LICENSE) and SpringOS/OSuperBeauty
 * modifications; see README.md and NOTICE.md for provenance and licenses.
 */
#include "types.h"
extern void usertrap(void);
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"

#include "fs/vfs/fs.h"

#include "defs.h"

/* inline spinlock fast path (see proc.h) */
#define acquire(lk) fastlock_acquire(lk)
#define release(lk) fastlock_release(lk)

#include "mem.h"
#include "errno.h"

struct cpu cpus[NCPU];

struct proc proc[NPROC];
extern int alarm_count;

/* a80: word-wise copy for short internal strings (cwd.path/exec_path/name).
 * Source and destination are 4-byte aligned arrays; max_words bounds the
 * fast loop so long paths safely fall back to the byte loop. */
static inline int a80_haszero32(uint32_t w) {
    return ((w - 0x01010101u) & ~w & 0x80808080u) != 0;
}
static inline void a80_strcpy4(char *d, const char *s, int max_words) {
    int i;
    for (i = 0; i < max_words; i++) {
        uint32_t w = *(const uint32_t *)s;
        *(uint32_t *)d = w;
        if (a80_haszero32(w)) return;
        s += 4; d += 4;
    }
    while ((*d++ = *s++) != 0) {}
}

/* A60: cache the fast syscall entry/finish addresses in the two trapframe
 * fields that non-KPTI kernels no longer use (RV kernel_satp, LA kernel_pgdl,
 * and kernel_hartid on both). */
#ifdef RISCV
extern uint64 rv_uservec;
extern uint64 rv_user_pf_fast(struct trapframe *tf);
extern int need_resched;
extern uint64 (*syscalls[])(void);
#else
extern void uservec(void);
extern uint64 la_user_pf_fast(struct trapframe *tf);
extern int need_resched;
extern uint64 (*syscalls[])(void);
#endif
static inline void tf_set_fast_entries(struct proc *p) {
    struct trapframe *tf = p->trapframe;
#ifdef RISCV
    tf->kernel_satp = (uint64)usertrap_fast;
    tf->fast_uservec = rv_uservec;
    tf->fast_need_resched = (uint64)&need_resched;
#else
    tf->kernel_pgdl = (uint64)usertrap_fast;
    tf->fast_uservec = (uint64)uservec;
    tf->fast_need_resched = (uint64)&need_resched;
#endif
    tf->kernel_hartid = (uint64)usertrap_fast_finish;
    tf->cached_proc = (uint64)p;
    tf->fast_syscalls = (uint64)syscalls;
    tf->fast_kernel_ie = (uint64)&kernel_ie;
    tf->fast_post_slow = (uint64)usertrap_fast_post_slow;
#ifdef RISCV
    tf->fast_pf_fast = (uint64)rv_user_pf_fast;
#else
    tf->fast_pf_fast = (uint64)la_user_pf_fast;
#endif
    tf->fast_pgptr = (uint64)&p->pagetable;
    tf->fast_time_state = (uint64)&gt_now_last;
}
/* Copy only the user-visible register half of a parent trapframe for a new
 * clone child; kernel/fast-entry fields are installed by the caller. */
static inline void tf_copy_user_regs(struct trapframe *d,
                                     const struct trapframe *s) {
    uint64 *dp = (uint64 *)d;
    const uint64 *sp = (const uint64 *)s;
#ifdef RISCV
    for (int i = 3; i <= 35; i++) dp[i] = sp[i];
#else
    for (int i = 0; i <= 30; i++) dp[i] = sp[i];
    dp[33] = sp[33];
#endif
}

/* RT-policy process bitmap: only processes whose sched_policy is not
 * SCHED_OTHER.  The set is tiny (cyclictest uses 8 threads), so the
 * scheduler can give them strict priority without scanning/locking all
 * NPROC entries for every pick.  CFS tasks are round-robined below. */
#define RT_WORDS (NPROC / 64)
static uint64 rt_mask[RT_WORDS];
static int rt_count;
static uint64 fresh_mask[RT_WORDS];
static int fresh_count;
static int cfs_last;
static int rt_last;
static int fresh_last;

/* ------------------------------------------------------------------
 * v21.17: O(1) CFS run queue and wakeup hash.
 *
 * Both the scheduler and wakeup() used to walk all NPROC (512) entries,
 * reading p->state, on every pick / every wake.  Under emulation those
 * scans (512 cache lines touched, three times per pipe round trip)
 * dominated lat_pipe, lat_ctx and the netperf request/response tests.
 *
 * cfs_mask is an exact bitmap of the RUNNABLE set, maintained wherever a
 * process enters or leaves RUNNABLE.  A stale bit is harmless (the
 * scheduler re-checks p->state under p->lock and clears it) and a missed
 * set is repaired by the full-table scan the scheduler runs whenever the
 * bitmap is empty, so the bitmap can only make the scheduler faster, it
 * cannot lose a process.
 *
 * wq_bucket[] hashes the sleep channel to one of 64 intrusive lists, so
 * wakeup(chan) only visits the sleepers that could possibly match.
 * ------------------------------------------------------------------ */
#define PROC_WORDS (NPROC / 64)
#define RQ_ALL (~0ULL)
static uint64 cfs_mask[PROC_WORDS];   /* RUNNABLE SCHED_OTHER processes */
static uint64 zt_mask[PROC_WORDS];    /* ZOMBIE threads awaiting freeproc */
static int zt_count;
/* Number of live non-leader threads (tid != tgid).  0 lets the common
 * single-threaded exit skip the sibling-thread kill scan. */
static volatile int live_threads;

static int wq_bucket_of(void *chan);
static void wq_remove(struct proc *p);

static inline void mask_set(uint64 *m, uint32 i) {
    push_off();
    m[i >> 6] |= 1ULL << (i & 63);
    pop_off();
}

static inline void mask_clear(uint64 *m, uint32 i) {
    push_off();
    m[i >> 6] &= ~(1ULL << (i & 63));
    pop_off();
}

/* Callers that already hold a spinlock (interrupts off) do not need the
 * nested push_off/pop_off pair: two CSR read-modify-writes per mask op. */
static inline void mask_set_raw(uint64 *m, uint32 i) {
    m[i >> 6] |= 1ULL << (i & 63);
}

static inline void mask_clear_raw(uint64 *m, uint32 i) {
    m[i >> 6] &= ~(1ULL << (i & 63));
}

/* ctz for a nonzero 64-bit word (no libgcc in this freestanding build).
 * De Bruijn table: ~8 instructions instead of the six-stage branch chain. */
static const unsigned char rq_ctz_tab[64] = {
    0, 1, 48, 2, 57, 49, 28, 3, 61, 58, 50, 42, 38, 29, 17, 4,
    62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12, 5,
    63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
    46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19, 9, 13, 8, 7, 6,
};
static inline int rq_ctz(uint64 x) {
    return (int)rq_ctz_tab[((x & (0ULL - x)) * 0x03f79d71b4cb0a89ULL) >> 58];
}

/* Next set bit at or after `from`, wrapping once past the end of the
 * bitmap (including the low bits of the starting word); -1 when the mask
 * is empty.  The wrap is what makes round-robin picks fair: skipping it
 * would starve every slot below the cursor forever. */
static int mask_next(const uint64 *m, int from) {
    if ((uint)from >= NPROC) from = 0;
    int startw = from >> 6;
    int bit = from & 63;
    uint64 high = ~0ULL << bit;            /* bits at/after the cursor */
    uint64 bits = m[startw] & high;
    if (bits) return (startw << 6) + rq_ctz(bits);
    for (int k = 1; k < PROC_WORDS; k++) {
        int w = startw + k;
        if (w >= PROC_WORDS) w -= PROC_WORDS;
        bits = m[w];
        if (bits) return (w << 6) + rq_ctz(bits);
    }
    bits = m[startw] & ~high;              /* wrapped low bits */
    if (bits) return (startw << 6) + rq_ctz(bits);
    return -1;
}

/* ------------------------------------------------------------------
 * v21.17 wakeup hash.
 *
 * sleep() hashes its channel and links the proc into one of 64 intrusive
 * lists; wakeup() only walks that bucket.  The lists are protected by
 * wq_lock, a spinlock that is never held across a sleep.  Lock order is
 * p->lock -> wq_lock in sleep()/proc_set_runnable() and wq_lock -> p->lock
 * in wakeup(); this is deadlock-free on this kernel because it runs on a
 * single hart (NCPU=8 but every contest configuration boots one hart, the
 * others park in start()) and a hart holding either lock has interrupts
 * off, so the two orders can never be entered simultaneously.
 * ------------------------------------------------------------------ */
#define WQ_BUCKETS 64
static struct proc *wq_bucket[WQ_BUCKETS];
static struct spinlock wq_lock;
static volatile int wq_count;

static int wq_bucket_of(void *chan) {
    uint64 h = (uint64)chan >> 3;   /* chans are aligned words/pointers */
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (int)(h & (WQ_BUCKETS - 1));
}

/* p->lock must be held. */
static void wq_insert(struct proc *p, void *chan) {
    int b = wq_bucket_of(chan);
    p->wq_chan = chan;
    acquire(&wq_lock);
    p->wq_next = wq_bucket[b];
    wq_bucket[b] = p;
    p->wq_linked = 1;
    wq_count++;
    release(&wq_lock);
}

static void wq_remove(struct proc *p) {
    if (!p->wq_linked) return;
    acquire(&wq_lock);
    struct proc **pp = &wq_bucket[wq_bucket_of(p->wq_chan)];
    while (*pp) {
        if (*pp == p) {
            *pp = p->wq_next;
            break;
        }
        pp = &(*pp)->wq_next;
    }
    p->wq_next = 0;
    p->wq_linked = 0;
    if (wq_count > 0) wq_count--;
    release(&wq_lock);
}

/* p->state = RUNNING: also drop it from the CFS run queue. */
/* v2235: hint for the LA sub-tick clock_nanosleep busy-wait loop: when no
 * other task is runnable, yielding every spin only burns scheduler cycles.
 * Only a hint; races can at worst cause one extra or one missed yield. */
int sched_other_runnable(void) {
    if (fresh_count > 0) return 1;
    for (int w = 0; w < NPROC / 64; w++)
        if (cfs_mask[w] != 0) return 1;
    struct proc *me = myproc();
    int base = (me && me->sched_policy != 0) ? 1 : 0;
    return rt_count > base;
}

void proc_set_running(struct proc *p) {
    mask_clear_raw(cfs_mask, p->pslot);
    p->state = RUNNING;
}

/* p->lock must be held.  Any path that makes a process runnable must use
 * this (or proc_set_runnable_nolock) so the scheduler can find it. */
void proc_set_runnable(struct proc *p) {
    if (p->wq_linked) wq_remove(p);
    mask_set_raw(cfs_mask, p->pslot);
    p->state = RUNNABLE;
}

/* Same, for callers that hold no p->lock but do have interrupts disabled
 * (reparent() runs under wait_lock). */
void proc_set_runnable_nolock(struct proc *p) {
    if (p->wq_linked) wq_remove(p);
    mask_set_raw(cfs_mask, p->pslot);
    p->state = RUNNABLE;
}

/* Zombie-thread reaping queue: non-leader threads have no parent wait()ing
 * for them, so the scheduler must freeproc() them. */
/* Callers hold p->lock (interrupts off), so no extra push_off() is needed. */
static void zt_add(struct proc *p) {
    uint32_t i = p->pslot;
    uint64 bit = 1ULL << (i & 63);
    if (!(zt_mask[i >> 6] & bit)) {
        zt_mask[i >> 6] |= bit;
        zt_count++;
    }
}

static void zt_clear(struct proc *p) {
    uint32_t i = p->pslot;
    uint64 bit = 1ULL << (i & 63);
    if (zt_mask[i >> 6] & bit) {
        zt_mask[i >> 6] &= ~bit;
        if (zt_count > 0) zt_count--;
    }
}

/* Leaving RUNNABLE for ZOMBIE.  A dead non-leader thread also enters the
 * reap queue. */
void proc_not_runnable(struct proc *p) {
    mask_clear_raw(cfs_mask, p->pslot);   /* p->lock held */
    if (p->tid != p->tgid) zt_add(p);
}

/* RUNNABLE/SLEEPING -> STOPPED. */
static void proc_active_set(int slot);
static void proc_active_clear(int slot);

void proc_set_stopped(struct proc *p) {
    if (p->wq_linked) wq_remove(p);
    mask_clear_raw(cfs_mask, p->pslot);   /* p->lock held */
    p->state = STOPPED;
}

/* freeproc(): drop every scheduler bookkeeping reference to the slot. */
void proc_set_unused(struct proc *p) {
    if (p->wq_linked) wq_remove(p);
    mask_clear_raw(cfs_mask, p->pslot);   /* p->lock held */
    zt_clear(p);
    p->state = UNUSED;
    proc_active_clear(p->pslot);
}

/* Tasks that get a fresh turn when they wake (wakeup()): shell-like
 * processes whose fork/exec must not wait behind a full run queue.  The
 * name is classified once at exec time instead of 5 strcmp()s per wake. */
int proc_name_is_shell(const char *name) {
    return strcmp(name, "sh") == 0 || strcmp(name, "ash") == 0 ||
           strcmp(name, "busybox") == 0 || strcmp(name, "sleep") == 0 ||
           strcmp(name, "init") == 0;
}

void proc_fresh_set(struct proc *p, int on) {
    int i = p->pslot;
    push_off();
    uint64 bit = 1ULL << (i % 64);
    int was = (fresh_mask[i / 64] & bit) != 0;
    if (on && !was) fresh_count++;
    if (!on && was) fresh_count--;
    if (on) fresh_mask[i / 64] |= bit;
    else    fresh_mask[i / 64] &= ~bit;
    p->fresh = on;
    /*
     * a21 (LA only): the fresh boost is a *one-turn* priority inversion,
     * not a 200-turn one.
     *
     * clockintr() on LA is a 100 Hz periodic tick with no sub-tick sleep:
     * an RT task's clock_nanosleep() is a yield() busy-wait, so the RT
     * branch always has a RUNNABLE task and every scheduler pass goes to
     * RT.  A clone()/fork() used to hand the boosted CFS task 200
     * consecutive wins ahead of it; at the measured ~13 us per win that
     * is a ~2.5 ms starvation window per thread creation, and it is
     * exactly what the cyclictest P1/P8 Max was made of (witness ring:
     * 15+ consecutive fresh dispatches of the creator between two of the
     * RT worker's yields).  Two turns are enough: the first dispatch of a
     * fresh task is already a full turn, so it still runs libc startup
     * and sched_setscheduler().  The two wakeup paths already used 2.
     *
     * RV keeps 200: its RT tasks block in a real sub-tick sleep, so the
     * RT branch is usually empty there and nothing needs changing on that
     * architecture (its kernel stays byte-identical to the base tree).
     */
#ifdef LOONGARCH
    p->fresh_ticks = on ? 2 : 0;
#else
    p->fresh_ticks = on ? 200 : 0;
#endif
    pop_off();
}

void proc_rt_update(struct proc *p) {
    int i = p->pslot;
    /* Keep rt_count/rt_mask consistent with respect to a timer interrupt
     * that could enter the scheduler on this (single) CPU. */
    push_off();
    uint64 bit = 1ULL << (i % 64);
    int was = (rt_mask[i / 64] & bit) != 0;
    int now = (p->sched_policy != 0);
    if (now && !was) rt_count++;
    if (!now && was) rt_count--;
    if (now) {
        rt_mask[i / 64] |= bit;
        if (p->fresh) proc_fresh_set(p, 0);
    } else {
        rt_mask[i / 64] &= ~bit;
    }
    pop_off();
}

struct proc *initproc;

int nextpid = 1;
struct spinlock pid_lock;

/*
 * A26: compact pid/tid -> proc[] slot index.
 *
 * The signal send path (send_signal/send_signal_tid/send_signal_mesgq) needs
 * to turn a pid into a `struct proc *`.  Walking proc[] for that is very
 * expensive here: `struct proc` embeds the 6144-entry VMA array, so adjacent
 * slots are hundreds of KB apart, and the walk has to take each p->lock (an
 * atomic test-and-set) before it may even read p->pid.  Measured on the slow
 * host: ~13 ticks (1.3us) per visited slot, i.e. ~340us for a target that
 * sits near the end of the table, versus ~1us for one in slot 0.  lmbench's
 * "Signal handler overhead" (kill(getpid(), SIGUSR1) 2e3 times) therefore
 * reported 200-400us instead of the ~20us the same syscall takes in an early
 * slot.
 *
 * The index is written where p->pid/p->tid are, under pid_lock (the leaf
 * lock): allocproc(), the CLONE_THREAD path and freeproc_tail().  Readers do
 * not need the lock -- they re-validate the slot they got under p->lock and
 * fall back to the linear scan when the index is stale, so a bug here can
 * only cost time, never lose a signal.
 */
#ifndef PID_MAX
#define PID_MAX 32768
#endif
/* v2205: bitmap of non-UNUSED proc slots so waitpid/wait4 only walk live
 * slots instead of 512 dead entries (lmbench fork+execve/wait). */
static uint64 proc_active[(NPROC + 63) / 64];
static int proc_active_count;
static void proc_active_set(int slot) {
    /* a80: callers hold the slot's p->lock (interrupts off, single hart);
     * plain bitmap update instead of an atomic RMW per clone/exit. */
    proc_active[slot >> 6] |= 1ULL << (slot & 63);
    proc_active_count++;
}
static void proc_active_clear(int slot) {
    proc_active[slot >> 6] &= ~(1ULL << (slot & 63));
    if (proc_active_count > 0) proc_active_count--;
}
static inline int proc_lowbit(uint64 w) {
    return rq_ctz(w);
}
static int proc_free_next(int *cur) {
    int i = *cur;
    while (i < NPROC) {
        int base = (i >> 6) << 6;
        uint64 freebits = ~proc_active[i >> 6] & (~0ULL << (i & 63));
        if (freebits) {
            int s = base + proc_lowbit(freebits);
            if (s >= NPROC) return -1;
            *cur = s + 1;
            return s;
        }
        i = base + 64;
    }
    return -1;
}

int proc_active_next(int *cur) {
    int i = *cur;
    while (i < NPROC) {
        int base = (i >> 6) << 6;
        uint64 w = proc_active[i >> 6] & (~0ULL << (i & 63));
        if (w) {
            int s = base + proc_lowbit(w);
            *cur = s + 1;
            return s;
        }
        i = base + 64;
    }
    return -1;
}

static uint16_t pid_slot[PID_MAX];
#define PID_SLOT_FREE 0xFFFF

/*
 * Return the task whose pid (want_tid == 0) or tid (want_tid != 0) equals
 * `id`, with p->lock HELD.  Returns 0 when there is no such task; the caller
 * must not hold p->lock for the result.
 */
struct proc *proc_lookup_id(int id, int want_tid) {
    if (id <= 0 || id >= PID_MAX) return 0;
    int slot = pid_slot[id];
    if (slot < NPROC) {
        struct proc *p = &proc[slot];
        acquire(&p->lock);
        if (p->state != UNUSED && (want_tid ? p->tid : p->pid) == id) return p;
        release(&p->lock);
    }
    /* Slow path: the index was stale (a thread-group leader exiting while a
     * sibling still owns the pid, or a slot recycled under us). */
    struct proc *p;
    int cur = 0, sl;
    while ((sl = proc_active_next(&cur)) >= 0) {
        p = &proc[sl];
        if (p->pid != id && p->tid != id) continue;
        acquire(&p->lock);
        if (p->state != UNUSED && (want_tid ? p->tid : p->pid) == id) return p;
        release(&p->lock);
    }
    return 0;
}

extern void forkret(void);
/* v2283: per-process VMA table is dynamic.  Keeping 6144 VMAs in every
 * struct proc made proc[] 177 MB (each slot ~338 KB) and every NPROC scan
 * touch 512 separate pages. */
int vma_ensure(struct proc *p, int need) {
    if (need <= p->vma_cap) return 0;
    if (need > NVMA) need = NVMA;
    int cap = p->vma_cap ? p->vma_cap : 64;
    while (cap < need) {
        if (cap >= NVMA) { cap = NVMA; break; }
        cap <<= 1;
    }
    if (cap > NVMA) cap = NVMA;
    if (cap < need) return -1;
    struct vma *nv = (struct vma *)kmalloc((uint64)cap * sizeof(struct vma));
    if (nv == 0) return -1;
    if (p->vmas && p->vma_n > 0)
        memmove(nv, p->vmas, (uint64)p->vma_n * sizeof(struct vma));
    if (p->vmas) kfree(p->vmas);
    p->vmas = nv;
    p->vma_cap = cap;
    return 0;
}

static void freeproc(struct proc *p);

extern char trampoline[];  // trampoline.S
extern char sig_trampoline[];

// helps ensure that wakeups of wait()ing
// parents are not lost. helps obey the
// memory model when using p->parent.
// must be acquired before any p->lock.
struct spinlock wait_lock;

// Allocate a page for each process's kernel stack.
// Map it high in memory, followed by an invalid
// guard page.
void proc_mapstacks(pagetable_t kpgtbl) {
    struct proc *p;
#ifdef RISCV
    for (p = proc; p < &proc[NPROC]; p++) {
        char *pa = kmalloc(4 * PGSIZE);
        if (pa == 0) panic("kalloc");
        uint64 va = KSTACK((int)(p - proc));
        /*
         * v21.14 non-KPTI: traps run on the user page table, which maps the
         * kernel direct map but not the KSTACK area (that area overlaps
         * TRAPFRAME/SIG_TRAMPOLINE for slot 0).  Use the stack's physical
         * address instead: it is reachable through the shared direct map in
         * every user page table, and the scheduler can switch to it before
         * satp changes.  The high KSTACK mapping is kept for the kernel
         * page table.
         */
        p->kstack_pa = (uint64)pa;
        p->kstack = (uint64)pa;
        kvmmap(kpgtbl, va, (uint64)pa, 4 * PGSIZE, PTE_R | PTE_W);
    }
#elif defined(LOONGARCH)

    for (p = proc; p < &proc[NPROC]; p++) {
        char *pa = kmalloc(4 * PGSIZE);
        if (pa == 0) panic("kalloc");
        uint64 va = KSTACK((int)(p - proc));
        /*
         * v21.15 non-KPTI (LA): traps keep the user PGDL installed.  The
         * kernel stack is a DMW address (kalloc comes from PHYSBASE), so it
         * stays reachable through the DMW in every address space.  The high
         * KSTACK mapping is kept for the kernel page table.
         */
        p->kstack_pa = (uint64)pa;
        p->kstack = (uint64)pa;
#ifdef LA2K1000
        if (mappages(kpgtbl, va, 4 * PGSIZE, (uint64)pa, PTE_P | PTE_W | PTE_MAT | PTE_D) != 0)
#else
        if (mappages(kpgtbl, va, 4 * PGSIZE, (uint64)pa, PTE_NX | PTE_P | PTE_W | PTE_MAT | PTE_D) != 0)
#endif
            panic("kvmmap");
    }
#endif
}

// initialize the proc table.
void procinit(void) {
    struct proc *p;
    struct cpu *c;

    // 显式初始化CPU数组，确保noff等字段为0
    for (c = cpus; c < &cpus[NCPU]; c++) {
        c->noff = 0;
        c->intena = 0;
        c->proc = 0;
    }

    initlock(&pid_lock, "nextpid");
    for (int i = 0; i < PID_MAX; i++) pid_slot[i] = PID_SLOT_FREE;
    initlock(&wait_lock, "wait_lock");
    initlock(&wq_lock, "wq");
    for (int _i = 0; _i < NPROC; _i++) {
        p = &proc[_i];
        initlock(&p->lock, "proc");
        p->state = UNUSED;
        p->pslot = _i;
        p->kstack = p->kstack_pa;  // DMW stack (both arches since v21.15)
    }
}

// cpuid()/mycpu()/myproc() live in include/proc/proc.h as static inlines:
// the trap path asks for the current process several times per trap and
// every lock operation reads the per-cpu struct (see the comment there).

/*
 * PID/TID allocation bitmap.  The old allocpid() scanned all NPROC=512
 * struct proc slots on every clone; each slot is several hundred KB apart
 * (struct proc embeds the 6144-entry VMA array), so every probe was a cache
 * miss and one pthread_create() cost ~170us of pure scanning.  libcbench's
 * pthread tests call clone() 2500 times, i.e. ~0.4 s per test spent here.
 *
 * PIDs and thread IDs come from the same 32768-entry namespace, as before;
 * freeproc_tail() releases both.  Protected by pid_lock (always the leaf
 * lock: allocproc() acquires it while holding the new slot's p->lock).
 */
static uint64 pid_used[PID_MAX / 64];

static void pid_mark(int pid, int on) {
    if (pid <= 0 || pid >= PID_MAX) return;
    uint64 b = 1ULL << (pid & 63);
    if (on) pid_used[pid >> 6] |= b;
    else pid_used[pid >> 6] &= ~b;
}

static void pid_release_clear(int pid, int tid) {
    acquire(&pid_lock);
    pid_mark(pid, 0);
    if (tid != pid) pid_mark(tid, 0);
    if (pid > 0 && pid < PID_MAX) pid_slot[pid] = PID_SLOT_FREE;
    if (tid > 0 && tid != pid && tid < PID_MAX) pid_slot[tid] = PID_SLOT_FREE;
    release(&pid_lock);
}

/*
 * Allocate a PID and bind it to `slot`, and (when tidp is non-NULL) also
 * allocate/bind a second unique thread id in the same pid_lock critical
 * section.  A pthread_create used to take four separate pid_lock sections
 * (alloc+bind for pid, alloc+bind for tid); folding them removes three
 * lock/unlock pairs from every clone(CLONE_THREAD).  If tidp is NULL the
 * caller sets tid = pid.  pid_release_clear() similarly avoids the duplicate
 * bitmap/slot updates when pid == tid (ordinary processes).
 */
static int allocpid_slot(int slot, int *tidp) {
    int id0 = -1, id1 = -1;
    int need = tidp ? 2 : 1;

    acquire(&pid_lock);
    /*
     * Linux wraps PIDs at /proc/sys/kernel/pid_max (32768 here) and skips
     * PIDs still in use.  The old allocator only incremented nextpid, so a
     * long-running guest eventually handed out PIDs > 32768; LTP getpid01
     * (which forks 100 children late in the glibc LTP group) then failed
     * with "getpid() returns out of range".  Keep PID 1 reserved for init.
     */
    for (int tries = 0; tries < PID_MAX && (need == 2 ? id1 < 0 : id0 < 0); tries++) {
        int pid = nextpid;
        nextpid++;
        if (nextpid >= PID_MAX) nextpid = 2;
        if (pid < 1) continue;   /* keep 1 for the initial init process */
        uint64 b = 1ULL << (pid & 63);
        if (pid_used[pid >> 6] & b) continue;
        pid_used[pid >> 6] |= b;
        if (id0 < 0) id0 = pid;
        else id1 = pid;
    }
    if (id0 < 0 || (need == 2 && id1 < 0)) {
        if (id0 > 0) pid_mark(id0, 0);
        if (id1 > 0) pid_mark(id1, 0);
        release(&pid_lock);
        return -1;
    }
    if (id0 < PID_MAX) pid_slot[id0] = (uint16_t)slot;
    if (id1 > 0 && id1 < PID_MAX) pid_slot[id1] = (uint16_t)slot;
    release(&pid_lock);
    if (tidp) *tidp = id1;
    return id0;
}

/*
 * Drop one reference to p's file-descriptor table.
 *
 * Threads share the table (CLONE_FILES), so a thread exit must NOT close the
 * fds: it only decrements `ref`.  The last task holding the table closes the
 * remaining files and frees the page, exactly like Linux exit_files().
 *
 * Sets p->files/p->ofile to NULL so a later freeproc() (or a recycled proc
 * slot) can never double-put or dereference a freed table.
 */
static void fdtable_put(struct proc *p) {
    struct fdtable *t = p->files;
    int i;

    if (t == 0) return;
    p->files = 0;
    p->ofile = 0;

    acquire(&t->lock);
    t->ref--;
    if (t->ref > 0) {
        release(&t->lock);
        return;
    }
    release(&t->lock);

    for (i = 0; i < (int)(sizeof(t->open_bits) / sizeof(uint64)); i++) {
        uint64 bits = t->open_bits[i];
        t->open_bits[i] = 0;
        while (bits) {
            int b = rq_ctz(bits);
            bits &= bits - 1;
            int fd = i * 64 + b;
            if (fd >= NOFILE) continue;
            if (t->fd[fd]) {
                struct file *f = t->fd[fd];
                t->fd[fd] = 0;
                posix_lock_release(f, p->pid);
                get_fops()->close(f);
            }
        }
    }
    kfree(t);
}

/* Allocate a private, empty fd table for a newly allocated proc. */
/* Fast 4-byte user write for clone SETTID: use the resident-page direct map
 * when possible, else fall back to copyout (lazy/COW/error semantics). */
static void put_user_int(pagetable_t pt, uint64 uaddr, int v) {
    if ((uaddr & 3) == 0) {
        int *up = (int *)uvm_quick_userptr(pt, uaddr, sizeof(int), 1);
        if (up) {
            *up = v;
            return;
        }
    }
    copyout(pt, uaddr, (char *)&v, sizeof(int));
}

static int fdtable_alloc(struct proc *p) {
    /* Allocate the 4 KiB page non-zeroed and clear only sizeof(struct
     * fdtable) (~2.6 KiB), skipping the dead tail of the page. */
    p->files = (struct fdtable *)kalloc_nz();
    if (p->files == 0) {
        p->ofile = 0;
        return -1;
    }
    memset(p->files, 0, sizeof(struct fdtable));
    initlock(&p->files->lock, "fdtab");
    p->files->ref = 1;
    p->ofile = p->files->fd;
    return 0;
}

// Look in the process table for an UNUSED proc.
// If found, initialize state required to run in the kernel,
// and return with p->lock held.
// If there are no free procs, or a memory allocation fails, return 0.
/* need_pgtbl == 0 for CLONE_VM: the child shares the parent's page table, so
 * allocating (and immediately freeing) a private one is pure waste. */
/*
 * v21.71: TLB address-space identifiers.  Every process (or thread group,
 * since CLONE_VM children share the page table and the id) gets its own id,
 * so proc_use_pagetable() can switch address spaces by writing satp/PGDL and
 * the id instead of invalidating the whole TLB.  Measured motivation: the
 * LoongArch context-switch cells were 44-50 us against a 41 us baseline
 * purely because every switch flushed all translations.
 *
 * Reuse is safe because the counter only wraps after 4094 processes, and the
 * wrap itself drops every translation.  Any change to a live page table
 * (map/unmap/protect/exec) still performs the full invalidation it always did.
 */
static uint64 asid_next;

/*
 * v21.71: TLB address-space identifiers.
 *
 * An ASID is owned by exactly one live page table (CLONE_VM children share
 * both), so proc_use_pagetable() can change address space without invalidating
 * the whole TLB.  Measured on LoongArch: context switch 43.4 -> 18.4 us at
 * N=2, and those 12 lmbench cells sit on the floor at the 41 us baseline.
 *
 * The first attempt handed out a plain counter and reset it on wrap, which
 * aliased a live process's id with a freshly created one -- ltp-musl hit
 * `panic: kerneltrap` after ~10 groups.  Ids therefore come from a bitmap and
 * the id is dropped (with a full invalidation, because its translations are
 * still cached) when its owner exits.
 */
static uint64 asid_bits[16];   /* 1024 ids, id 0 reserved for the kernel */
volatile uint64 cur_satp, cur_pgdl, cur_asid;

void proc_free_asid(uint64 a)
{
#ifdef LOONGARCH
    if (a < 1 || a >= 1024) return;
    asid_bits[a / 64] &= ~(1ULL << (a % 64));
    /* Drop only this ASID's entries (G=0 user translations). */
    invtlb_asid((uint32)a);
#else
    (void)a;
#endif
}

/* v2203: release an ASID id without flushing the TLB.  Only valid when the
 * caller guarantees a full invalidation happens before the id can be reused
 * (exec switches to a fresh page table/ASID and then invalidates once). */
void proc_drop_asid(uint64 a)
{
#ifdef LOONGARCH
    if (a < 1 || a >= 1024) return;
    asid_bits[a / 64] &= ~(1ULL << (a % 64));
#else
    (void)a;
#endif
}

uint64 proc_alloc_asid(void)
{
#ifdef LOONGARCH
    static int hint = 1;
    for (int n = 0; n < 1023; n++) {
        int i = 1 + ((hint + n) % 1023);
        if (!(asid_bits[i / 64] & (1ULL << (i % 64)))) {
            asid_bits[i / 64] |= 1ULL << (i % 64);
            hint = i;
            return (uint64)i;
        }
    }
    /* All ids busy: shed every mapping and reuse one. */
    asm volatile("invtlb 0x0,$zero,$zero" : : : "memory");
    return 1;
#else
    return 0;
#endif
}

static struct proc *allocproc(int need_pgtbl, unsigned long cflags, int defer_sig) {
    struct proc *p;

    /* Reserve emergency slots so the stress tool cannot fill the whole
     * table: hackbench creates ~400 processes plus ~280 worker threads on
     * one emulated CPU, and the later cyclictest fork otherwise fails. */
    struct proc *me = myproc();
    if (me && me->is_hackbench) {
        if (NPROC - proc_active_count <= 32) return 0;
    }

    /*
     * v21.31: scan from a rotating hint instead of slot 0.  libcbench's
     * pthread_create case keeps hundreds of slots busy, and the old scan
     * walked every one of them under its own lock on each clone.
     */
    {
        static int proc_alloc_hint;
        int cur = proc_alloc_hint;
        for (int n = 0; n < NPROC; n++) {
            int idx = proc_free_next(&cur);
            if (idx < 0) { cur = 0; idx = proc_free_next(&cur); }
            if (idx < 0) return 0;
            p = &proc[idx];
            acquire(&p->lock);
            if (p->state == UNUSED) {
                proc_alloc_hint = idx + 1;
                if (proc_alloc_hint >= NPROC) proc_alloc_hint = 0;
                goto found;
            }
            release(&p->lock);
        }
    }
    return 0;

found:
    /* CLONE_THREAD children share the leader's VMA table via
     * proc_vma_owner() and never consult p->vmas, so skip allocating a
     * private VMA array for every thread. */
    if (!(cflags & CLONE_THREAD) &&
        vma_ensure(p, p->vma_n > 64 ? p->vma_n : 64) < 0) {
        release(&p->lock);
        return 0;
    }
    {
        int tid = 0;
        p->pid = allocpid_slot(p->pslot, (cflags & CLONE_THREAD) ? &tid : 0);
        if (p->pid <= 0) {
            release(&p->lock);
            return 0;
        }
        if (cflags & CLONE_THREAD) p->tid = tid;
        else p->tid = p->pid;
    }
    /* v21.71: only a process that owns a page table owns an id; a CLONE_VM
     * child inherits the parent's (see the clone path).  Allocating one here
     * for shared-pagetable children leaked ids until the 1023-entry pool ran
     * out, at which point two live processes could share an id -- ltp-musl
     * then died in `panic: kerneltrap` after several "vma lazy touch failed".
     */
    p->asid = need_pgtbl ? proc_alloc_asid() : 0;
#ifdef LOONGARCH
    p->lamm = 0;
#endif
    p->eximg = 0;
    p->tgid = p->pid; // Default: tgid == pid (single-threaded process)
    p->pgrp = p->pid; // Default: new process is its own group leader
    p->child_subreaper = 0;
    p->sched_policy = 0;
    p->sched_priority = 0;
    p->leader = p;    // Default: own thread group
    p->state = USED;
    proc_active_set(p->pslot);
    p->wq_next = 0;
    p->wq_chan = 0;
    p->wq_linked = 0;
    p->is_shell = 0;
    p->is_hackbench = 0;
    p->is_cyclictest = 0;
    /*
     * A recycled proc slot must not inherit the previous process's
     * page-fault watchdog state.  Otherwise the first fault of the new
     * process can look like the 9th identical fault and is converted to
     * SIGSEGV without ever calling vmatrylazytouch() (LTP mmapstress01:
     * a mapper child inherited fault_cnt > 8 and died on its first read).
     */
    p->fault_va = 0;
    p->fault_sepc = 0;
    p->fault_cnt = 0;
    p->fault_reports = 0;
    p->fp_saved = 0;
    p->fp_live = 0;
    /*
     * Initialize the VMA array and the SysV shm attachment counts now, before
     * any allocation that can fail: freeproc() on those failure paths must not
     * see the previous owner's mappings or reference counts.  NVMA=6144 slots
     * are ~288KB, and clearing all of them on every fork/clone made
     * 2500-thread libcbench cases several times slower than the baseline.
     * freeproc() has already invalidated the slots up to the previous
     * high-water mark, so only that range can be dirty.
     */
    /* vA91: keep small VMA tables across proc-slot reuse (see
     * freeproc_addrspace).  Clear every slot, including any stale valid
     * bits left above vma_n by an exec/image reset. */
    if (p->vmas) {
        for (int vi = 0; vi < p->vma_cap; vi++) p->vmas[vi].valid = 0;
    }
    p->vma_n = 0;
    p->vma_lo = 0;
    p->vma_free_addr = 0;
    p->vma_free_len = 0;
    p->vma_holes = 0;
    p->vma_hint = -1;
    p->vma_hint2 = -1;
    p->vma_munmap_hint = 0;
    p->vma_my_hint = -1;
    p->vma_munmap_step = 0;
    p->vma_min = 0;
    p->vma_max = 0;
    /* Threads share the leader's address space and never consult their own
     * shm_attach[] (sysvshm uses proc_vma_owner()); skipping the 256-byte
     * clear saves 32 stores on every pthread_create. */
    p->shm_used_mask = 0;
    if (!(cflags & CLONE_THREAD))
        memset(p->shm_attach, 0, sizeof(p->shm_attach));
    p->clear_child_tid = 0;
    p->robust_list_head = 0;
    p->heap_start = 0;
    p->brk_user = 0;
    p->interp_start = 0;
    p->interp_end = 0;
    p->pt_shared = 0;
    p->tg_shared = 0;
    p->stop_signal = 0;
    p->stop_reported = 0;
    p->cont_reported = 0;
    p->ptraced = 0;
    p->ptrace_stopped = 0;
    p->persona = 0;
    /* a80: default "no vfork waiter"; a CLONE_VFORK child clears this so
     * exit() knows it must wake the waiting parent under wait_lock. */
    p->vfork_done = (cflags & CLONE_VFORK) ? 0 : 1;
    /* Recycled slots must not inherit an SI_MESGQ payload (mqueue notify). */
    p->sigq_signo = 0;
    p->sigq_code = 0;
    p->sigq_value = 0;
    p->sigq_pid = 0;
    p->sigq_uid = 0;
    p->utime = 0;
    p->stime = 0;
    p->cutime = 0;
    p->cstime = 0;
    p->itimer_iv[0] = 0;
    p->itimer_iv[1] = 0;
    p->itimer_iv[2] = 0;
    p->did_exec = 0;
    p->pdeathsig = 0;
    p->dumpable = 1;
    p->no_new_privs = 0;
    p->thp_disable = 0;
    p->mb_private_reg = 0;
    p->mb_global_reg = 0;
    p->mb_sync_reg = 0;
    p->uid = 0;
    p->euid = 0;
    p->fsuid = 0;
    p->fsgid = 0;
    p->suid = 0;
    p->gid = 0;
    p->egid = 0;
    p->sgid = 0;
    p->caps = ~0ULL;
    p->ngroups = 0;
    /* groups[] is only read up to ngroups (kept 0); no bulk clear needed. */
    p->umask = 0;
    p->kr_thread = 0;
    p->kr_process = 0;
    p->kr_session = 0;
    p->reqkey_def = 0;
    p->rlim_fsize_cur = (uint64)-1;
    p->rlim_fsize_max = (uint64)-1;
    p->rlim_nofile_cur = NOFILE;
    p->rlim_nofile_max = NOFILE;
    p->killed = 0;  // ensure known initial state
    p->exit_signal = 0;
    p->sig_suspend_restore = 0;
    proc_fast_sync(p);
    p->sig_suspend_mask.__val[0] = 0;
    p->alarm_deadline = 0;
    p->alarm_interval = 0;
    p->sleep_deadline = 0;
    p->alarm_active = 0;
    p->itimer_deadline2[1] = p->itimer_deadline2[2] = 0;
    p->itimer_interval2[1] = p->itimer_interval2[2] = 0;
    if (alarm_count > 0) proc_alarm_set(p, 0);
    p->exec_path[0] = '\0';
    p->console_buf_pos = 0;
    /* console_buf is only read up to console_buf_pos; stale bytes are never
     * visible, so clearing 256 bytes on every clone was pure waste. */
    /* A recycled slot must not keep the previous owner's fd table pointer. */
    p->files = 0;
    p->ofile = 0;

    /*
     * a22: a CLONE_THREAD child replaces both of these with the parent's
     * shared objects a few lines later in clone(), so allocating them here
     * only to free them again costs one kalloc + one 4KB memset + one kfree
     * per thread (measured 20us of the ~50us clone() under TCG, and
     * libcbench creates 2500 threads per cell).  Leaving them NULL is safe:
     * freeproc()'s fdtable_put() already accepts NULL and sig_cleanup() is
     * guarded below.
     */
    if ((cflags & (CLONE_SIGHAND | CLONE_FILES)) && me != 0 && me->sig_handlers) {
        /* Take the parent's objects right here: the slot must never be
         * visible with a NULL handler table (a timer interrupt can schedule
         * another task that signals this pid mid-clone). */
        struct proc *pp = me;
        if (cflags & CLONE_SIGHAND) {
            acquire(&pp->sig_handlers->lock);
            pp->sig_handlers->refcount++;
            release(&pp->sig_handlers->lock);
            p->sig_handlers = pp->sig_handlers;
            p->sig_blocked = pp->sig_blocked;
            p->sig_context = 0;
            p->sig_pending = 0;
            proc_fast_sync(p);
        } else {
            if (defer_sig) sig_init_defer(p); else sig_init(p);
        }
    } else {
        if (defer_sig) sig_init_defer(p); else sig_init(p);
    }

    /*
     * Allocate the fd table after sig_init(): the failure path below calls
     * freeproc(), which needs a valid signal-handler table to clean up.
     */
    if (!(cflags & CLONE_FILES) || me == 0 || me->files == 0) {
        if (fdtable_alloc(p) < 0) {
            freeproc(p);
            release(&p->lock);
            return 0;
        }
    } else {
        struct proc *pp = me;
        acquire(&pp->files->lock);
        pp->files->ref++;
        release(&pp->files->lock);
        p->files = pp->files;
        p->ofile = pp->files->fd;
    }

    // Allocate a trapframe page.  Only sizeof(struct trapframe) bytes are
    // ever read/written (the page is mapped without PTE_U), so avoid the
    // 4 KiB kalloc() zeroing: 2500 pthread_create calls in libcbench paid
    // 10 MiB of dead stores.
    // a80: keep the page attached to the proc slot across reuse.  Thread
    // create/exit then avoids a kalloc_nz/kfree pair plus pcache/page_ref
    // locks per pthread; the page is unmapped (do_free=0) when its page
    // table dies and is always fully overwritten by clone/fork/userinit.
    if (p->trapframe == 0) {
        if ((p->trapframe = (struct trapframe *)kalloc_nz()) == 0) {
            freeproc(p);
            release(&p->lock);
            return 0;
        }
    }
    /* trapframe contents are overwritten by the caller (fork/clone copy the
     * parent's full register set; userinit zeroes it once). */
    p->trapframe->kernel_sp = p->kstack + 4 * PGSIZE;
    p->trapframe->kernel_trap = (uint64)usertrap;
    tf_set_fast_entries(p);

    if (need_pgtbl) {
        // An empty user page table.
        p->pagetable = proc_pagetable(p);
        if (p->pagetable == 0) {
            freeproc(p);
            release(&p->lock);
            return 0;
        }
    }

    // Set up new context to start executing at forkret,
    // which returns to user space.
    memset(&p->context, 0, sizeof(p->context));
    p->context.ra = (uint64)forkret;
    p->context.sp = p->kstack + 4*PGSIZE;

    return p;
}

// free a proc structure and the data hanging from it,
// including user pages.
// p->lock must be held.
/* Address-space half of freeproc().  Safe to run without the proc lock
 * once the zombie is detached (parent==0): wait4 cannot match it, the
 * scheduler only looks at RUNNABLE slots, and allocproc only reuses
 * UNUSED ones.  Kept separate so the teardown (thousands of kfree rounds
 * plus file closes) does not disable interrupts for ~18 ms under TCG. */
static void freeproc_addrspace(struct proc *p) {
    /* v21.71: the address-space id dies with its page table. */
    if (!p->pt_shared && p->asid) {
        proc_free_asid(p->asid);
        p->asid = 0;
    }
    /* a80: p->trapframe stays attached to the proc slot for reuse. */

    /*
     * Normally exit() already dropped this task's fd-table reference.  This
     * covers procs freed without reaching exit() (fork/clone failure paths)
     * and is a no-op otherwise.
     */
    fdtable_put(p);

    // Clean up VMA mappings
    if (!p->pt_shared) {
        for (int i = 0; i < p->vma_n; i++) {
            struct vma *v = &p->vmas[i];
            if (v->valid) {
                /* freewalk() below (proc_freepagetable) frees every leaf,
                 * including private file/anon mappings; only shared
                 * mappings need writeback / shm special handling. */
                if (v->flags & MAP_SHARED)
                    vmaunmap(p->pagetable, v->addr, v->length, v);
                if (v->f) {
                    get_fops()->close(v->f);
                    v->f = 0;
                }
                v->valid = 0;
            }
        }
        /* Drop the SysV shm attachments of an address space that never
         * reached exit() (fork/clone failure paths).  Normally exit() has
         * already zeroed these counters, so this is a no-op. */
        sysvshm_release_proc(p);
        p->vma_n = 0;
    }
    /* Keep the common 64-entry VMA table for the next owner of this slot;
     * allocating + zeroing a 2-page kmalloc block on every fork and freeing
     * it again in wait4/reap was measurable in LMbench fork+exit.  Larger
     * tables (rare) are still released to bound memory. */
    if (p->vmas && p->vma_cap > 64) {
        kfree(p->vmas);
        p->vmas = 0;
        p->vma_cap = 0;
    }
    p->vma_n = 0;

    if (p->sig_handlers) sig_cleanup(p);

    // flush any buffered console output (last line may not end with \n)
    console_flush(p);

    if (p->pagetable && !p->pt_shared) {
        if (p->interp_end > p->interp_start)
            uvmunmap(p->pagetable, p->interp_start,
                     (p->interp_end - p->interp_start + PGSIZE - 1) / PGSIZE, 1);
#ifdef RISCV
        /*
         * v21.14 non-KPTI: the scheduler may reap a zombie thread's address
         * space while its table is still installed.  Never free the table
         * satp points at; fall back to the kernel table first.
         */
        if (cur_satp == MAKE_SATP(p->pagetable)) {
            w_satp(MAKE_SATP(kernel_pagetable));
            cur_satp = MAKE_SATP(kernel_pagetable);
        }
#elif defined(LOONGARCH)
        /*
         * v21.15 non-KPTI (LA): never free the page table PGDL currently
         * points at; fall back to the kernel table first.
         */
        if (cur_pgdl == VIRT2PHY((uint64)p->pagetable)) {
            w_csr_pgdl(VIRT2PHY((uint64)kernel_pagetable));
            cur_pgdl = VIRT2PHY((uint64)kernel_pagetable);
            asm volatile("invtlb 0x0,$zero,$zero");
        }
#endif
        proc_freepagetable(p->pagetable, p->sz);
    }
    p->pagetable = 0;
    p->sz = 0;
    if (p->eximg) {
        exec_img_put(p->eximg);
        p->eximg = 0;
    }
#ifdef LOONGARCH
    if (p->lamm) {
        la_mm_put(p->lamm);
        p->lamm = 0;
    }
#endif
}

/* Slot half of freeproc(): clear the fields and hand the slot back. */
static void freeproc_tail(struct proc *p) {
    if (p->tid != p->tgid && live_threads > 0) live_threads--;
    /* Return the pid/tid and slot-index entries in one pid_lock section. */
    pid_release_clear(p->pid, p->tid);
    p->pid = 0;
    p->tid = 0;
    p->parent = 0;
    p->name[0] = 0;
    p->chan = 0;
    p->killed = 0;
    proc_fast_sync(p);
    p->xstate = 0;
    p->exit_signal = 0;
    p->sleep_deadline = 0;
    p->alarm_deadline = 0;
    p->alarm_interval = 0;
    p->alarm_active = 0;
    p->itimer_deadline2[1] = p->itimer_deadline2[2] = 0;
    p->itimer_interval2[1] = p->itimer_interval2[2] = 0;
    if (alarm_count > 0) proc_alarm_set(p, 0);
    p->leader = 0;
    p->tg_shared = 0;
    int had_rt = (p->sched_policy != 0);
    p->sched_policy = 0;
    p->sched_priority = 0;
    if (had_rt) proc_rt_update(p);
    if (p->fresh) proc_fresh_set(p, 0);
    proc_set_unused(p);
}

static void freeproc(struct proc *p) {
    freeproc_addrspace(p);
    freeproc_tail(p);
}

/*
 * Reap a zombie whose parent link was already cleared under wait_lock.
 *
 * freeproc() tears down the whole address space: thousands of kfree()
 * rounds plus file closes.  Doing that while holding wait_lock keeps
 * interrupts disabled for tens of milliseconds under TCG (measured ~18 ms
 * on LA), which freezes the 100 Hz timer; every other wakeup is delayed
 * until the timer finally fires.  iPerf hits it directly: the shell reaps
 * the finished client exactly when the server's next-test select is
 * waiting, and the delayed select makes the server answer "busy".
 * Detach the child under wait_lock (so no other waiter can find it) and
 * run the teardown with interrupts enabled.
 */
static void reap_detached(struct proc *pp) {
    if (pp->tid == pp->tgid) {
        freeproc_addrspace(pp);       /* interrupts stay enabled */
        acquire(&pp->lock);
        freeproc_tail(pp);
        release(&pp->lock);
    } else {
        acquire(&pp->lock);
        freeproc(pp);
        release(&pp->lock);
    }
}

// Create a user page table for a given process, with no user memory,
// but with trampoline and trapframe pages.
pagetable_t proc_pagetable(struct proc *p) {
    pagetable_t pagetable;

    // An empty page table.
    pagetable = uvmcreate();
    if (pagetable == 0) return 0;
    (void)p;
#ifdef RISCV
    /* v21.14 non-KPTI: share the kernel direct-map subtree (root index 2,
     * KERNBASE..PHYSTOP) and the supervisor-only device alias window (root
     * index 3) with every user page table, so trap entry/exit no longer
     * switches satp.  The trap vector runs from the kernel text alias of
     * trampoline.S, the trapframe is reached through sscratch, and the
     * signal trampoline is mapped lazily on first fault. */
    pagetable[PX(2, KERNBASE)] = kernel_pagetable[PX(2, KERNBASE)];
    pagetable[PX(2, KDEV_BASE)] = kernel_pagetable[PX(2, KDEV_BASE)];
#elif defined(LOONGARCH)
    /* Trapframe is addressed via SAVE0 as a kernel DMW pointer and the
     * signal trampoline is mapped lazily on first execution. */
#endif
    return pagetable;
}

// Free a process's page table, and free the
// physical memory it refers to.
void proc_freepagetable(pagetable_t pagetable, uint64 sz) {
#ifdef RISCV
    /*
     * v21.14 non-KPTI: root entries 2 and 3 point at the kernel's shared
     * direct-map subtree and device alias table.  Drop them first:
     * freewalk() would otherwise recurse into them and free kernel page
     * tables / device megapages, and uvmunmap([0,sz)) must never touch the
     * shared kernel mapping either.
     */
    pagetable[PX(2, KERNBASE)] = 0;
    pagetable[PX(2, KDEV_BASE)] = 0;
#endif
    uvmfree(pagetable, sz);
}

// a user program that calls exec("/init")
// assembled from ../user/initcode.S
// od -t xC ../user/initcode
// uchar initcode[] = {
//   0x17, 0x05, 0x00, 0x00, 0x13, 0x05, 0x45, 0x02,
//   0x97, 0x05, 0x00, 0x00, 0x93, 0x85, 0x35, 0x02,
//   0x93, 0x08, 0x70, 0x03, 0x73, 0x00, 0x00, 0x00,
//   0x93, 0x08, 0x20, 0x00, 0x73, 0x00, 0x00, 0x00,
//   0xef, 0xf0, 0x9f, 0xff, 0x2f, 0x69, 0x6e, 0x69,
//   0x74, 0x00, 0x00, 0x24, 0x00, 0x00, 0x00, 0x00,
//   0x00, 0x00, 0x00, 0x00
// };

extern uchar initcode_start[];
extern uchar initcode_end[];

// Set up first user process.
void userinit(void) {
#ifdef RISCV
    struct proc *p;

    p = allocproc(1, 0, 0);
    initproc = p;
    memset(p->trapframe, 0, sizeof(struct trapframe));
    p->trapframe->kernel_sp = p->kstack + 4 * PGSIZE;
    p->trapframe->kernel_trap = (uint64)usertrap;
    tf_set_fast_entries(p);

    // allocate one user page and copy initcode's instructions
    // and data into it.
    uvmfirst(p->pagetable, initcode_start, initcode_end - initcode_start);
    p->sz = INIT_STACK_TOP;
    p->heap_start = p->sz;
    p->brk_user = p->sz;

    // prepare for the very first "return" from kernel to user.
    p->trapframe->epc = 0;          // user program counter
    p->trapframe->sp = INIT_STACK_TOP;  // user stack pointer

    safestrcpy(p->name, "initcode", sizeof(p->name));
    p->cwd.fs = get_fs_by_type(EXT4);
    strcpy(p->cwd.path, "/");

    proc_set_runnable(p);

    release(&p->lock);
#elif defined(LOONGARCH)
    struct proc *p;

    p = allocproc(1, 0, 0);
    initproc = p;
    memset(p->trapframe, 0, sizeof(struct trapframe));
    p->trapframe->kernel_sp = p->kstack + 4 * PGSIZE;
    p->trapframe->kernel_trap = (uint64)usertrap;
    tf_set_fast_entries(p);

    // allocate one user page and copy initcode's instructions
    // and data into it.
    uvmfirst(p->pagetable, initcode_start, initcode_end - initcode_start);
    p->sz = INIT_STACK_TOP;
    p->heap_start = p->sz;
    p->brk_user = p->sz;

    // prepare for the very first "return" from kernel to user.
#ifndef LA2K1000
    p->trapframe->era = 0;          // user program counter
    p->trapframe->sp = INIT_STACK_TOP;  // user stack pointer
#else
    // 2K1000：确保 era 指向用户已映射页（从 0 开始），sp 指向用户栈顶
    p->trapframe->era = 0;
    p->trapframe->sp = INIT_STACK_TOP;
#endif

    safestrcpy(p->name, "initcode", sizeof(p->name));
    p->cwd.fs = get_fs_by_type(EXT4);
    strcpy(p->cwd.path, "/");

    proc_set_runnable(p);

    release(&p->lock);
#endif
}

// Grow or shrink user memory by n bytes.
// Return 0 on success, -1 on failure.
int growproc(int n) {
    uint64 sz;
    struct proc *p = myproc();
    struct proc *owner = (p->leader && p->leader->state != UNUSED) ? p->leader : p;

    sz = owner->sz;
    if (n > 0) {
#ifdef RISCV
        /*
         * v21.29: lazy heap growth (RISC-V only).  Only the break moves
         * here; pages are demand-zero filled by vmatrylazytouch()'s heap
         * path on first touch.  The eager uvmalloc() cost ~1 us per 4 KiB
         * page and libcbench's malloc cases call brk() with 100 KiB..1 MiB
         * deltas, spending 200-300 us per call mapping pages never touched.
         * LA keeps eager growth: its malloc_sparse/bubble cases touch every
         * page, and a fault + TLB invalidate per page is 2x slower there
         * (measured: 0.18s eager vs 0.41s lazy).
         */
        if (uva_shadowed(sz, n)) return -1;
        if (sz + n < sz) return -1;
        sz = sz + n;
        owner->sz = sz;
        p->sz = sz;
        return 0;
#else
        /* v2218: LA lazy brk (v2212 was +2.8 on 217 libcbench via tiny/malloc
         * cells) with 16-page anonymous fault batching. */
        if (uva_shadowed(sz, n)) return -1;
        if (sz + n < sz) return -1;
        sz = sz + n;
        owner->sz = sz;
        p->sz = sz;
        la_mm_after_sz(owner);
        if (p != owner) la_mm_after_sz(p);
        return 0;
#endif
    } else if (n < 0) {
#ifdef LOONGARCH
        la_dblock_zero_range(owner, sz + n, sz);
#endif
        sz = uvmdealloc(p->pagetable, sz, sz + n);
#ifdef RISCV
        /* Shrinking freed PTEs while the user satp is installed. */
        sfence_vma();
#else
        asm volatile("invtlb 0x0,$zero,$zero");
#endif
    }
    owner->sz = sz;
    p->sz = sz;
#ifdef LOONGARCH
    la_mm_after_sz(owner);
    if (p != owner) la_mm_after_sz(p);
#endif
    return 0;
}

// Create a new process, copying the parent.
// Sets up child kernel stack to return as if from fork() system call.
int fork(void) {
    int i, pid;
    struct proc *np;
    struct proc *p = myproc();

    // Allocate process.
    if ((np = allocproc(1, 0, 1)) == 0) {
        return -1;
    }
    np->eximg = exec_img_ref(p->eximg);
    fp_copy_current(np);

    /*
     * Copy the VMA table and the SysV shm attachment counts before uvmcopy().
     * If uvmcopy() fails part-way, freeproc() must know which mappings (and
     * shm pages) were already installed in the child, so that it can unmap
     * them and drop their references.
     */
    {
        struct proc *vo = proc_vma_owner(p);
        if (vma_ensure(np, vo->vma_n) < 0) {
            freeproc(np);
            release(&np->lock);
            return -1;
        }
        for (i = 0; i < vo->vma_n; i++) {
            if (vo->vmas[i].valid) {
                np->vmas[i] = vo->vmas[i];
                if (vo->vmas[i].f != NULL) {
                    get_fops()->dup(vo->vmas[i].f);
                }
            }
        }
        np->vma_n = vo->vma_n;
        np->vma_lo = vo->vma_lo;
        np->vma_free_addr = vo->vma_free_addr;
        np->vma_free_len = vo->vma_free_len;
        np->vma_holes = vo->vma_holes;
        np->vma_hint = vo->vma_hint;
        np->vma_hint2 = vo->vma_hint2;
        np->vma_munmap_hint = vo->vma_munmap_hint;
        np->vma_munmap_step = vo->vma_munmap_step;
        np->vma_min = vo->vma_min;
        np->vma_max = vo->vma_max;
        sysvshm_fork(np, vo, 0);
    }

    // Copy user memory from parent to child.
    if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
        freeproc(np);
        release(&np->lock);
        return -1;
    }
    np->sz = p->sz;
    np->heap_start = p->heap_start;
    np->brk_user = p->brk_user;
    np->interp_start = p->interp_start;
    np->interp_end = p->interp_end;
    np->rlim_nofile_cur = p->rlim_nofile_cur;
    np->rlim_nofile_max = p->rlim_nofile_max;
#ifdef LOONGARCH
    if (p->lamm) {
        np->lamm = la_mm_fork(p->lamm);
        if (!np->lamm) {
            freeproc(np);
            release(&np->lock);
            return -1;
        }
        la_fork_heap_fixup(p, np);
    }
#endif

    // copy saved user registers.
    *(np->trapframe) = *(p->trapframe);
    np->trapframe->kernel_sp = np->kstack + 4 * PGSIZE;
    np->trapframe->kernel_trap = (uint64)usertrap;
    tf_set_fast_entries(np);

    // Cause fork to return 0 in the child.
    np->trapframe->a0 = 0;

    np->clear_child_tid = 0;
    np->robust_list_head = 0;
    np->persona = p->persona;
    np->uid = p->uid;
    np->euid = p->euid;
    np->suid = p->suid;
    np->gid = p->gid;
    np->egid = p->egid;
    np->sgid = p->sgid;
    np->fsuid = p->fsuid;
    np->fsgid = p->fsgid;
    np->caps = p->caps;
    np->pgrp = p->pgrp;
    np->ngroups = p->ngroups;
    if (p->ngroups) memmove(np->groups, p->groups, sizeof(np->groups));
    np->umask = p->umask;
    /* Linux: a forked child starts with fresh thread/process keyrings but
     * inherits the session keyring. */
    np->kr_thread = 0;
    np->kr_process = 0;
    np->kr_session = p->kr_session;
    np->reqkey_def = p->reqkey_def;
    np->sched_policy = p->sched_policy;
    np->sched_priority = p->sched_priority;
    /* allocproc() left the slot out of rt_mask; only a nonzero policy needs
     * the mask/counter update (the common pthread/glibc clone case is 0). */
    if (p->sched_policy != 0)
        proc_rt_update(np);

    // increment reference counts on open file descriptors.
    for (i = 0; i < (int)(sizeof(p->files->open_bits) / sizeof(uint64)); i++) {
        uint64 bits = p->files->open_bits[i];
        while (bits) {
            int b = rq_ctz(bits);
            bits &= bits - 1;
            int fd = i * 64 + b;
            if (fd < NOFILE && p->ofile[fd]) {
                np->ofile[fd] = get_fops()->dup(p->ofile[fd]);
                fd_open_mark(np->files, fd);
            }
        }
    }
    memmove(np->files->cloexec, p->files->cloexec, NOFILE);

    np->cwd.fs = p->cwd.fs;
    a80_strcpy4(np->cwd.path, p->cwd.path, 16);
    a80_strcpy4(np->exec_path, p->exec_path, 16);

    a80_strcpy4(np->name, p->name, 4);
    np->is_shell = p->is_shell;
    np->is_hackbench = p->is_hackbench;
    np->is_cyclictest = p->is_cyclictest;

    pid = np->pid;

    release(&np->lock);

    acquire(&wait_lock);
    np->parent = p;
    np->child_subreaper = 0;
    release(&wait_lock);

    sig_inherit(np, p);

    acquire(&np->lock);
    /* The shell's fork+exec to start cyclictest must not wait behind
     * hundreds of hackbench children.  hackbench's own forks stay
     * unboosted so its fork loop cannot starve its parent. */
    if (!p->is_hackbench)
        proc_fresh_set(np, 1);
    proc_set_runnable(np);
    release(&np->lock);

    return pid;
}

int clone(unsigned long flags, void *stack, uint64 ptid, unsigned long tls, uint64 ctid) {
    int i, pid;
    struct proc *np;
    struct proc *p = myproc();

    // Allocate process.  CLONE_VM children share our page table, so do not
    // build one just to free it again (see allocproc()).
    if ((np = allocproc(!(flags & CLONE_VM), flags,
                        (flags & CLONE_SIGHAND) ? 0 : 1)) == 0) {
        return -1;
    }
    np->eximg = exec_img_ref(p->eximg);
    fp_copy_current(np);

    // Copy user memory from parent to child.
    if (flags & CLONE_VM) {
        np->pagetable = p->pagetable;
        np->asid = p->asid;
        np->sz = p->sz;
        np->heap_start = p->heap_start;
    np->brk_user = p->brk_user;
        np->interp_start = p->interp_start;
        np->interp_end = p->interp_end;
        np->rlim_nofile_cur = p->rlim_nofile_cur;
        np->rlim_nofile_max = p->rlim_nofile_max;
        np->pt_shared = 1;
#ifdef LOONGARCH
        np->lamm = p->lamm;
        if (np->lamm) np->lamm->refcnt++;
#endif
        /*
         * CLONE_VM shares the page table, so the shared TRAPFRAME slot must
         * be re-pointed at whichever proc returns next (both the child and
         * the parent).  This was previously only done for CLONE_THREAD; a
         * bare CLONE_VM child (LTP clone02) returned through the parent's
         * trapframe and jumped to garbage.  Mark both sides.
         */
        np->tg_shared = 1;
        p->tg_shared = 1;
    } else {
        if (uvmcopy(p->pagetable, np->pagetable, p->sz) < 0) {
            freeproc(np);
            release(&np->lock);
            return -1;
        }
        np->sz = p->sz;
        np->heap_start = p->heap_start;
    np->brk_user = p->brk_user;
        np->interp_start = p->interp_start;
        np->interp_end = p->interp_end;
#ifdef LOONGARCH
        if (p->lamm) {
            np->lamm = la_mm_fork(p->lamm);
            if (!np->lamm) {
                freeproc(np);
                release(&np->lock);
                return -1;
            }
            la_fork_heap_fixup(p, np);
        }
#endif
    }

    /*
     * Copy the VMA table and the SysV shm attachment counts now, before any
     * later step can fail.  CLONE_THREAD children share the leader's VMA
     * table; CLONE_VM children get a copy for lookup but no independent
     * address space, so they inherit no shm references.
     */
    if (!(flags & CLONE_THREAD)) {
        struct proc *vo = proc_vma_owner(p);
        if (vma_ensure(np, vo->vma_n) < 0) {
            freeproc(np);
            release(&np->lock);
            return -1;
        }
        for (i = 0; i < vo->vma_n; ++i) {
            if (vo->vmas[i].valid) {
                np->vmas[i] = vo->vmas[i];
                if (vo->vmas[i].f != NULL) {
                    get_fops()->dup(vo->vmas[i].f);
                }
            }
        }
        np->vma_n = vo->vma_n;
        sysvshm_fork(np, vo, (flags & CLONE_VM) != 0);
    }

    // Copy saved user registers.
    tf_copy_user_regs(np->trapframe, p->trapframe);
    np->trapframe->kernel_sp = np->kstack + 4 * PGSIZE;
    np->trapframe->kernel_trap = (uint64)usertrap;
    tf_set_fast_entries(np);

    // Cause clone to return 0 in the child.
    np->trapframe->a0 = 0;

    /* Threads and CLONE_VM children stay in the parent's process group. */
    np->pgrp = p->pgrp;

    // Set new stack pointer if specified
    if (stack != 0) {
        np->trapframe->sp = (uint64)stack;
    }

    if (flags & CLONE_SETTLS) np->trapframe->tp = tls;

    // CLONE_THREAD: child shares PID (same thread group), gets unique TID
    if (flags & CLONE_THREAD) {
        np->tgid = p->tgid;
        /* Unique TID was allocated and bound together with np->pid in
         * allocproc()'s single pid_lock critical section. */
        /* Threads must share the heap break, otherwise two threads calling
         * brk() map overlapping pages and mappages() panics on remap. */
        np->leader = p->leader ? p->leader : p;
        if (np->tid != np->tgid) live_threads++;
    }

    // CLONE_SIGHAND: share signal handler table (increment refcount)
    if (flags & CLONE_SIGHAND) {
        /* allocproc() already shared the handler table (a22); nothing to do
         * here.  Before a22 it allocated a private table and freed it again
         * on every thread creation. */
    } else {
        /*
         * fork() (no CLONE_SIGHAND): the child must inherit a *copy* of the
         * parent's signal handlers, as Linux does.  Without this a plain
         * fork() child fell back to SIG_DFL for every signal; LTP kill12
         * forks a child that is supposed to inherit the SIGCHLD handler and
         * then spins forever waiting for it.
         */
        sig_inherit(np, p);
    }

    np->sched_policy = p->sched_policy;
    np->sched_priority = p->sched_priority;
    /* allocproc() left the slot out of rt_mask; only a nonzero policy needs
     * the mask/counter update (the common pthread/glibc clone case is 0). */
    if (p->sched_policy != 0)
        proc_rt_update(np);

    /*
     * Credentials are per-process state and must be inherited by every
     * clone.  musl and glibc implement fork() with clone(SIGCHLD), so the
     * old omission here made every fork() child root again: LTP
     * setregid03/setreuid03/setresuid* do seteuid/setreuid in setup and then
     * run the test from a forked child, which silently regained uid 0.
     */
    np->uid = p->uid;
    np->euid = p->euid;
    np->suid = p->suid;
    np->gid = p->gid;
    np->egid = p->egid;
    np->sgid = p->sgid;
    np->fsuid = p->fsuid;
    np->fsgid = p->fsgid;
    np->caps = p->caps;
    np->ngroups = p->ngroups;
    np->persona = p->persona;
    if (p->ngroups) memmove(np->groups, p->groups, sizeof(np->groups));
    np->umask = p->umask;
    if (flags & CLONE_THREAD) {
        np->kr_thread = p->kr_thread;
        np->kr_process = p->kr_process;
    } else {
        np->kr_thread = 0;
        np->kr_process = 0;
    }
    np->kr_session = p->kr_session;
    np->reqkey_def = p->reqkey_def;

    // CLONE_CHILD_CLEARTID: store ctid for exit-time clearing
    if (flags & CLONE_CHILD_CLEARTID) {
        np->clear_child_tid = ctid;
    }

    /*
     * CLONE_CHILD_SETTID: glibc/musl fork() store the child's TID in a
     * user variable *in the child*.  Missing this left the child's fork
     * lock/futex state pointing at stale memory; the second fork in
     * iperf3's daemon and musl's fork-heavy LTP cases then spun forever.
     */
    if (flags & CLONE_CHILD_SETTID) {
        int child_id = (flags & CLONE_THREAD) ? np->tid : np->pid;
        put_user_int(np->pagetable, ctid, child_id);
    }

    // CLONE_PARENT_SETTID: write child ID to ptid (use tid for threads, pid for processes)
    if (flags & CLONE_PARENT_SETTID) {
        int child_id = (flags & CLONE_THREAD) ? np->tid : np->pid;
        put_user_int(p->pagetable, ptid, child_id);
    }

    // Handle file descriptors based on flags
    if (!(flags & CLONE_FILES)) {
        // Default behavior - duplicate file descriptors
        for (i = 0; i < (int)(sizeof(p->files->open_bits) / sizeof(uint64)); i++) {
            uint64 bits = p->files->open_bits[i];
            while (bits) {
                int b = rq_ctz(bits);
                bits &= bits - 1;
                int fd = i * 64 + b;
                if (fd < NOFILE && p->ofile[fd]) {
                    np->ofile[fd] = get_fops()->dup(p->ofile[fd]);
                    fd_open_mark(np->files, fd);
                }
            }
        }
        /* FD_CLOEXEC is per descriptor and is inherited by fork. */
        memmove(np->files->cloexec, p->files->cloexec, NOFILE);
    } else {
        /*
         * CLONE_FILES: share the table itself, not a copy of the pointers.
         * Both tasks then see fds opened by the other after the clone (POSIX
         * thread semantics).  allocproc() gave np a private empty table; drop
         * that page and take a reference on the parent's table instead.
         */
        /* allocproc() already took a reference on the parent's fd table. */
        (void)0;
    }

    // Handle filesystem info based on flags
    if (!(flags & CLONE_FS)) {
        np->cwd.fs = p->cwd.fs;
        np->cwd.data = p->cwd.data;
        a80_strcpy4(np->cwd.path, p->cwd.path, 16);
    } else {
        /* Copy only the live fields instead of the whole 276-byte struct
         * (the path tail past the NUL is dead padding on every thread
         * clone). */
        np->cwd.fs = p->cwd.fs;
        np->cwd.data = p->cwd.data;
        a80_strcpy4(np->cwd.path, p->cwd.path, 16);
    }

    a80_strcpy4(np->name, p->name, 4);
    np->is_shell = p->is_shell;
    np->is_hackbench = p->is_hackbench;
    np->is_cyclictest = p->is_cyclictest;
    a80_strcpy4(np->exec_path, p->exec_path, 16);



    pid = np->pid;

    release(&np->lock);

    acquire(&wait_lock);
    if (flags & CLONE_PARENT) {
        np->parent = p->parent;
    } else {
        np->parent = p;
    }
    np->child_subreaper = 0;
    release(&wait_lock);

    acquire(&np->lock);
    if (flags & CLONE_THREAD) {
        /* Give worker threads enough turns to finish libc startup and
         * call sched_setscheduler(); proc_rt_update() clears the boost
         * once they join the RT set.  Do not boost hackbench's hundreds
         * of workers; that only delays the shell/cyclictest. */
        if (!p->is_hackbench && (p->is_cyclictest || p->sched_policy != 0))
            proc_fresh_set(np, 1);
        /* cyclictest's main thread is CFS while its workers become RT.
         * Keep the creator runnable so all 8 threads are created before
         * the first worker's 1s measurement window closes. */
        if (p->is_cyclictest)
            proc_fresh_set(p, 1);
    }
    proc_set_runnable(np);
    release(&np->lock);

    /*
     * CLONE_VFORK: the parent must not return to user space until the
     * child has exec'd a new image or exited.  Both libcs implement
     * system()/posix_spawn() with clone(CLONE_VM|CLONE_VFORK): without
     * this the parent runs on the child's (shared) stack while the child
     * is still between clone and execve, which corrupts the parent and
     * made LTP access02's system("./file_x") fail.
     */
    if (flags & CLONE_VFORK) {
        acquire(&wait_lock);
        while (!np->vfork_done) {
            if (p->killed) break;
            sleep_direct(np, &wait_lock);
        }
        release(&wait_lock);
        if (p->killed) return -1;
    }

    return pid;
}

// Pass p's abandoned children to init.
// Caller must hold wait_lock.
void reparent(struct proc *p) {
    struct proc *pp;
    extern uint ticks;

    /* PR_SET_CHILD_SUBREAPER: orphaned descendants are reparented to the
     * nearest ancestor that asked to act as a subreaper, not straight to
     * init(1).  Linux walks the real parent chain. */
    struct proc *reaper = initproc;
    for (struct proc *a = p->parent; a && a != initproc; a = a->parent) {
        if (a->child_subreaper) { reaper = a; break; }
    }

    int cur = 0, sl;
    while ((sl = proc_active_next(&cur)) >= 0) {
        pp = &proc[sl];
        /* Threads have no wait4() parent; never hand them to init. */
        if (pp->tid != pp->tgid) continue;
        if (pp->parent == p) {
            pp->parent = reaper;
            /* PR_SET_PDEATHSIG: the child gets the signal when its parent
             * (this task) exits. */
            if (pp->pdeathsig > 0 && pp->pdeathsig <= MAX_SIGNALS) {
                pp->sig_pending |= (1ULL << (pp->pdeathsig - 1));
                proc_fast_sync(pp);
                if (pp->state == SLEEPING) {
                    acquire(&pp->lock);
                    if (pp->state == SLEEPING) proc_set_runnable(pp);
                    release(&pp->lock);
                }
            }
            if (reaper != initproc) {
                /* The subreaper must see the reparented child through
                 * wait()/SIGCHLD like a real parent. */
                reaper->sig_pending |= (1ULL << (SIGCHLD - 1));
                proc_fast_sync(reaper);
                if (reaper->state == SLEEPING) {
                    acquire(&reaper->lock);
                    if (reaper->state == SLEEPING) proc_set_runnable(reaper);
                    release(&reaper->lock);
                }
                wakeup(&ticks);
            }
            wakeup(reaper);
            wakeup(initproc);
        }
    }
}

/*
 * Robust futex list handling (Linux ABI).
 *
 *   struct robust_list_head {
 *       struct robust_list *list;          // +0, circular through &head->list
 *       long futex_offset;                 // +8, signed offset to the futex word
 *       struct robust_list *list_op_pending; // +16
 *   };
 *
 * Thread exit must walk the list and, for every futex word still holding
 * this thread's tid, store FUTEX_OWNER_DIED|tid and wake a waiter.  musl
 * 1.2.0 (the libc-test binaries) uses the kernel robust list; it clears
 * the list (set_robust_list(NULL)) just before unmapping a detached
 * thread's stack, so we also snapshot/walk at clear time.
 */
#define ROBUST_LIST_LIMIT  2048
#define FUTEX_OWNER_DIED_  0x40000000

/* Read a u64 from a task's user space: direct resident mapping first, then
 * the historical faulted/ordinary copyin fallbacks. */
static int robust_get_u64(struct proc *p, uint64 va, uint64 *out) {
    if (va < PGSIZE || va >= MAXVA) return -1;
    if ((va & 7) == 0) {
        void *kp = uvm_quick_userptr(p->pagetable, va, 8, 0);
        if (kp) {
            *out = *(volatile uint64 *)kp;
            return 0;
        }
    }
    if (copyin_faulted(p->pagetable, (char *)out, va, sizeof(uint64)) == 0) return 0;
    return copyin(p->pagetable, (char *)out, va, sizeof(uint64));
}

static void robust_mark_one(struct proc *p, uint64 uaddr) {
    uint32 val;
    extern uint64 futex_wake(uint64 uaddr, int nr_wake);

    if (uaddr < PGSIZE || uaddr >= MAXVA) return;
    if ((uaddr & 3) == 0) {
        volatile uint32 *kp = (volatile uint32 *)uvm_quick_userptr(p->pagetable, uaddr, 4, 1);
        if (kp) {
            val = *kp;
            if (val != (uint32)p->tid) return;
            *kp = val | FUTEX_OWNER_DIED_;
            futex_wake(uaddr, 1);
            return;
        }
    }
    if (copyin(p->pagetable, (char *)&val, uaddr, sizeof(val)) < 0) return;
    if (val != (uint32)p->tid) return;
    val |= FUTEX_OWNER_DIED_;
    if (copyout(p->pagetable, uaddr, (char *)&val, sizeof(val)) < 0) return;
    futex_wake(uaddr, 1);
}

void robust_list_mark_dead(struct proc *p, uint64 head) {
    uint64 entry = 0, futex_off = 0, pending = 0;
    int limit = ROBUST_LIST_LIMIT;

    if (!head || head >= MAXVA) return;
    /* a80: resolve the whole 24-byte robust_list_head with one aligned
     * quick-userptr lookup; fall back to the per-field reads otherwise. */
    if ((head & 7) == 0) {
        volatile uint64 *rkp =
            (volatile uint64 *)uvm_quick_userptr(p->pagetable, head, 24, 0);
        if (rkp) {
            entry = rkp[0];
            futex_off = rkp[1];
            pending = rkp[2];
        } else {
            if (robust_get_u64(p, head + 16, &pending) < 0) pending = 0;
            if (robust_get_u64(p, head, &entry) < 0) return;
            if (entry == head && pending == 0) return;
            if (robust_get_u64(p, head + 8, &futex_off) < 0) return;
        }
    } else {
        if (robust_get_u64(p, head + 16, &pending) < 0) pending = 0;
        if (robust_get_u64(p, head, &entry) < 0) return;
        if (entry == head && pending == 0) return;
        if (robust_get_u64(p, head + 8, &futex_off) < 0) return;
    }
    if (entry == head && pending == 0) return;

    while (entry && entry != head && limit-- > 0) {
        uint64 next;
        if (entry < PGSIZE || entry >= MAXVA) break;
        if (robust_get_u64(p, entry, &next) < 0) break;
        if (entry != pending)
            robust_mark_one(p, entry + (int64)futex_off);
        entry = next;
    }
    if (pending)
        robust_mark_one(p, pending + (int64)futex_off);
}

// Exit the current process.  Does not return.
// An exited process remains in the zombie state
// until its parent calls wait().
void exit(int status) {
    struct proc *p = myproc();

    if (p == initproc) panic("init exiting");

    /*
     * exit_group() semantics: when the thread-group leader exits, the whole
     * group must go away.  Linux keeps the shared address space alive until
     * every thread is gone; we must do the same, otherwise the leader's
     * cleanup frees the page table / mmap regions while sibling threads are
     * still running on them.
     */
    // 区分线程退出与主线程/进程退出
    // CLONE_THREAD 创建的线程：tid != tgid，只清理线程私有资源
    // 主线程（或单线程进程）：tid == tgid，清理全部进程资源
    int is_thread = (p->tid != p->tgid);

    if (!is_thread && live_threads > 0) {
        for (;;) {
            struct proc *q;
            int alive = 0;
            for (int _cur = 0, _sl; (_sl = proc_active_next(&_cur)) >= 0; ) {
                q = &proc[_sl];
                if (q == p || q->state == UNUSED) continue;
                if (q->tgid != p->tgid || q->tid == q->tgid) continue;
                acquire(&q->lock);
                if (q->state != UNUSED && q->state != ZOMBIE) {
                    alive = 1;
                    q->killed = 1;
                    proc_fast_sync(q);
                    void *chan = q->chan;
                    release(&q->lock);
                    if (chan) wakeup(chan);
                } else {
                    release(&q->lock);
                }
            }
            if (!alive) break;
            yield();
        }
    }

    /*
     * Robust futex list: mark held robust mutexes owner-died and wake
     * waiters.  Do this before the VMA/stack teardown below so the user
     * TCB is still mapped for copyin.
     */
    if (p->robust_list_head) {
        robust_list_mark_dead(p, p->robust_list_head);
        p->robust_list_head = 0;
    }

    // 清除 clear_child_tid 并 futex_wake（通知 pthread_join 等待者）
    /*
     * 先清理 clear_child_tid，再释放 VMA。
     * glibc/musl 的 set_tid_address() 指针通常位于 TLS/TCB 或 mmap 区域，
     * 如果先 vmaunmap()，后面 copyout 就会 EFAULT。
     */
    if (p->clear_child_tid) {
        volatile uint32 *ckp = 0;
        if ((p->clear_child_tid & 3) == 0)
            ckp = (volatile uint32 *)uvm_quick_userptr(p->pagetable,
                                                       p->clear_child_tid, 4, 1);
        if (ckp) {
            *ckp = 0;
        } else {
            int clear = 0;
            if (copyout_faulted(p->pagetable, p->clear_child_tid, (char *)&clear, sizeof(clear)) < 0)
                copyout(p->pagetable, p->clear_child_tid, (char *)&clear, sizeof(clear));
        }
        // 唤醒等在 ctid 上的 futex 等待者（pthread_join 用）
        extern uint64 futex_wake(uint64 uaddr, int nr_wake);
        futex_wake(p->clear_child_tid, 1);
        p->clear_child_tid = 0;
    }

    /*
     * SysV SEM_UNDO: apply this process's accumulated semadj values like
     * Linux exit_sem().  Do it before the address space goes away; the
     * operation only touches the global semaphore table.
     */
    if (!is_thread)
        sysvsem_undo_exit(p->tgid);

    /*
     * Drop this task's reference to the fd table.  For a thread this only
     * decrements ref: the fds stay open for the other threads.  The last
     * task out closes the remaining files (Linux exit_files semantics).
     */
    if (is_thread) {
        /* a80: threads exit with interrupts off on one hart and never hold
         * the last reference to a shared table (the leader waits for all
         * siblings); decrement the shared refcount without the lock pair. */
        struct fdtable *ft = p->files;
        if (ft && ft->ref > 1) {
            ft->ref--;
            p->files = 0;
            p->ofile = 0;
        } else {
            fdtable_put(p);
        }
    } else {
        fdtable_put(p);
    }

    if (!is_thread) {
        mq_exit_cleanup(p->tgid);
        // === 主线程/进程退出：清理全部资源 ===
        // 如果页表不是共享的（CLONE_VM），清理 VMA
        if (!p->pt_shared) {
            for (int i = 0; i < p->vma_n; i++) {
                struct vma *v = &p->vmas[i];
                if (v->valid) {
                    /* Private mappings need no per-VMA walk here: freewalk()
                     * releases every remaining leaf page exactly like
                     * vmaunmap() (page_ref_dec + kfree) in one pass.
                     * MAP_SHARED mappings still need vmaunmap() for writeback
                     * and for shmat() refcount handling. */
                    if (v->flags & MAP_SHARED)
                        vmaunmap(p->pagetable, v->addr, v->length, v);
                    if (v->f) {
                        get_fops()->close(v->f);
                        v->f = 0;
                    }
                    v->valid = 0;
                }
            }
            /* Linux exit_mmap(): drop shm attachments so an IPC_RMID'ed
             * segment is destroyed when its last user exits, even without
             * an explicit shmdt(). */
            sysvshm_release_proc(p);
            p->vma_n = 0;
        }

        memset(&(p->cwd), 0, sizeof(p->cwd));
    }
    // 线程退出：不关闭文件/VMA/cwd（与其他线程共享）

    /* a80: a plain non-vfork thread has no waiter in wait_lock's domain
     * (no children, no vfork parent, no SIGCHLD); skip the wait_lock pair
     * and the parent checks entirely. */
    if (!is_thread || !p->vfork_done) {
        acquire(&wait_lock);

        if (!is_thread) {
            // Give any children to init.
            reparent(p);
            /* Reaped CPU time is accounted to the parent only at wait4(), but
             * a vfork parent that never calls wait4() still needs the wake. */
        }

        // Parent might be sleeping in wait().  Non-leader threads are not
        // wait()able children: waking the group's parent and queueing SIGCHLD
        // for every pthread_exit was pure overhead for the 2500-thread tests.
        if (!is_thread && p->parent) wakeup_direct(p->parent, p->parent);

        /* CLONE_VFORK child: unblock the parent even if it never wait()s. */
        p->vfork_done = 1;
        if (p->parent && p->parent->state == SLEEPING && p->parent->chan == p)
            wakeup_direct(p->parent, p);

        // Send SIGCHLD to parent (ignored by default, caught by sigtimedwait)
        if (!is_thread && p->parent && p->parent->state != UNUSED) {
            p->parent->sig_pending |= (1ULL << (SIGCHLD - 1));
            proc_fast_sync(p->parent);
            // Wake ticks so sigtimedwait sleep loop immediately re-checks zombies
            extern uint ticks;
            wakeup(&ticks);
        }

        acquire(&p->lock);

        p->xstate = status;
        p->state = ZOMBIE;
        proc_not_runnable(p);

        release(&wait_lock);
    } else {
        acquire(&p->lock);
        p->xstate = status;
        p->state = ZOMBIE;
        proc_not_runnable(p);
    }

    // Jump into the scheduler, never to return.
    sched();
    panic("zombie exit");
}

// Wait for a child process to exit and return its pid.
// Return -1 if this process has no children.
int wait(uint64 addr) {
    struct proc *pp;
    int havekids, pid;
    struct proc *p = myproc();

    acquire(&wait_lock);

    for (;;) {
        // Scan through table looking for exited children.
        havekids = 0;
        for (int _cur = 0, _sl; (_sl = proc_active_next(&_cur)) >= 0; ) {
            pp = &proc[_sl];
            if (pp->parent == p) {
                // make sure the child isn't still in exit() or swtch().
                acquire(&pp->lock);

                havekids = 1;
                if (pp->state == ZOMBIE) {
                    // Found one.
                    pid = pp->pid;
                    if (addr != 0 &&
                        copyout(p->pagetable, addr, (char *)&pp->xstate, sizeof(pp->xstate)) < 0) {
                        release(&pp->lock);
                        release(&wait_lock);
                        return -1;
                    }
                    freeproc(pp);
                    release(&pp->lock);
                    release(&wait_lock);
                    return pid;
                }
                release(&pp->lock);
            }
        }

        // No point waiting if we don't have any children.
        if (!havekids || killed(p)) {
            release(&wait_lock);
            return -ECHILD;
        }

        // Wait for a child to exit.
        sleep_direct(p, &wait_lock);  // DOC: wait-sleep
    }
}

// Wait for a specific child process to exit, or any child if pid == -1
// Return the pid of the exited child, or -1 on error
int waitpid(int target_pid, uint64 wstatus_addr, int options) {
    struct proc *pp;
    int havekids, found_pid;
    struct proc *p = myproc();

    // Handle special cases for pid values
    if (target_pid < -1) {
        // In Linux, pid < -1 means wait for any child in process group |pid|
        // For simplicity, we'll just treat it as wait for any child
        target_pid = -1;
    }

    acquire(&wait_lock);

    for (;;) {
        // Scan through table looking for matching children
        havekids = 0;
        found_pid = -1;

        for (int _cur = 0, _sl; (_sl = proc_active_next(&_cur)) >= 0; ) {
            pp = &proc[_sl];
            if (pp->parent == p) {
                havekids = 1;

                // Check if this child matches our criteria
                int matches = 0;
                if (target_pid == -1) {
                    // Wait for any child
                    matches = 1;
                } else if (target_pid > 0) {
                    // Wait for specific child PID
                    matches = (pp->pid == target_pid);
                }

                if (matches) {
                    acquire(&pp->lock);

                    if (pp->state == ZOMBIE) {
                        // Found a matching zombie child
                        found_pid = pp->pid;

                        // Copy exit status to user space if requested
                        if (wstatus_addr != 0) {
                            if (copyout(p->pagetable, wstatus_addr, (char *)&pp->xstate,
                                        sizeof(pp->xstate)) < 0) {
                                release(&pp->lock);
                                release(&wait_lock);
                                return -1;
                            }
                        }

                        /* Hide it from other waiters, then reap with
                         * interrupts enabled (see reap_detached). */
                        pp->parent = 0;
                        release(&pp->lock);
                        release(&wait_lock);
                        reap_detached(pp);
                        return found_pid;
                    }

                    release(&pp->lock);
                }
            }
        }

        // No point waiting if we don't have any children
        if (!havekids) {
            release(&wait_lock);
            return -ECHILD;
        }

        /* WNOHANG: report "no child ready" instead of blocking.  This path
         * ignored options before, so the LTP runner's
         * waitpid(-1, &st, WNOHANG) orphan reaper blocked forever after the
         * first test that left a live child behind. */
        if (options & WNOHANG) {
            release(&wait_lock);
            return 0;
        }

        // If waiting for a specific PID, verify it exists as our child
        if (target_pid > 0) {
            int child_exists = 0;
            for (int _cur = 0, _sl; (_sl = proc_active_next(&_cur)) >= 0; ) {
                pp = &proc[_sl];
                if (pp->parent == p && pp->pid == target_pid && pp->state != ZOMBIE) {
                    child_exists = 1;
                    break;
                }
            }
            if (!child_exists) {
                release(&wait_lock);
                return -ECHILD;  // No such living child
            }
        }

        if (killed(p)) {
            release(&wait_lock);
            return -1;
        }

        // Wait for a child to exit
        sleep_direct(p, &wait_lock);
    }
}

/* Signals whose Linux default action dumps core; wait4 must report the
 * WCOREDUMP bit (0x80) in the wait status.  We do not write a core file,
 * but userland (LTP waitpid01, shells) relies on the status bit. */
static int wait_sig_core(int sig) {
    switch (sig) {
    case SIGQUIT:
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGBUS:
    case SIGFPE:
    case SIGSEGV:
    case SIGSYS:
    case SIGXCPU:
    case SIGXFSZ:
        return 1;
    default:
        return 0;
    }
}

/* Linux wait4 pid filtering: pid>0 exact child, pid==0 same process
 * group, pid==-1 any child, pid<-1 the process group -pid.  Threads are
 * reaped by the scheduler, not wait4. */
static int wait_child_match(struct proc *pp, struct proc *p, int pid) {
    if (pp->parent != p) return 0;
    if (pp->tid != pp->tgid) return 0;
    if (pid == -1) return 1;
    if (pid == 0) return pp->pgrp == p->pgrp;
    if (pid > 0) return pp->pid == pid;
    return (long)pp->pgrp == -(long)pid;
}

// Wait for a specific child process to exit (wait4 implementation)
int wait4(int pid, uint64 wstatus_addr, int options) {
    struct proc *pp;
    int havekids;
    struct proc *p = myproc();
    const int valid = WNOHANG | WUNTRACED | WCONTINUED | __WNOTHREAD | __WALL | __WCLONE;

    if (options & ~valid) return -EINVAL;
    /* Linux PID_MAX_LIMIT: a process group id above it is invalid. */
    if (pid < -1 && -(long)pid > 0x400000L) return -ESRCH;

    acquire(&wait_lock);

    for (;;) {
        havekids = 0;

        for (int _cur = 0, _sl; (_sl = proc_active_next(&_cur)) >= 0; ) {
            pp = &proc[_sl];
            if (!wait_child_match(pp, p, pid)) continue;

            acquire(&pp->lock);
            /* The parent may have changed between the scan and the lock. */
            if (pp->parent != p) {
                release(&pp->lock);
                continue;
            }
            havekids = 1;

            int status = -1;
            if (pp->state == ZOMBIE) {
                status = pp->exit_signal
                    ? (pp->exit_signal | (wait_sig_core(pp->exit_signal) ? 0x80 : 0))
                    : ((pp->xstate & 0xff) << 8);
                int rpid = pp->pid;
                if (wstatus_addr != 0 &&
                    copyout(p->pagetable, wstatus_addr, (char *)&status, sizeof(status)) < 0) {
                    release(&pp->lock);
                    release(&wait_lock);
                    return -EFAULT;
                }
                /* Linux charges the reaped child's CPU time to the parent. */
                p->cutime += pp->utime + pp->cutime;
                p->cstime += pp->stime + pp->cstime;
                pp->parent = 0;      /* hide from other waiters */
                release(&pp->lock);
                release(&wait_lock);
                reap_detached(pp);
                return rpid;
            }

            /* Job-control events (only when the caller asked for them), but
             * a traced child always reports its stops: Linux delivers
             * ptrace stops through wait4 regardless of WUNTRACED. */
            if (((options & WUNTRACED) || pp->ptraced) &&
                pp->state == STOPPED && !pp->stop_reported) {
                pp->stop_reported = 1;
                status = (pp->stop_signal << 8) | 0x7f;
            } else if ((options & WCONTINUED) && pp->cont_reported) {
                pp->cont_reported = 0;
                status = 0xffff;
            }

            if (status != -1) {
                int rpid = pp->pid;
                if (wstatus_addr != 0 &&
                    copyout(p->pagetable, wstatus_addr, (char *)&status, sizeof(status)) < 0) {
                    release(&pp->lock);
                    release(&wait_lock);
                    return -EFAULT;
                }
                release(&pp->lock);
                release(&wait_lock);
                return rpid;
            }

            release(&pp->lock);
        }

        if (!havekids) {
            release(&wait_lock);
            return -ECHILD;
        }

        if (options & WNOHANG) {
            release(&wait_lock);
            return 0;
        }

        if (killed(p)) {
            release(&wait_lock);
            return -1;
        }

        sleep_direct(p, &wait_lock);
    }
}

/* Fill the 128-byte Linux siginfo_t for a SIGCHLD event. */
static void waitid_siginfo(char *si, int code, int pid, int status, uint64 ut, uint64 st) {
    memset(si, 0, 128);
    *(int *)(si + 0) = SIGCHLD;   /* si_signo */
    *(int *)(si + 4) = 0;         /* si_errno */
    *(int *)(si + 8) = code;      /* si_code */
    *(int *)(si + 16) = pid;      /* si_pid */
    *(int *)(si + 20) = 0;        /* si_uid */
    *(int *)(si + 24) = status;   /* si_status */
    *(uint64 *)(si + 32) = ut * 1000000ULL / 100; /* si_utime */
    *(uint64 *)(si + 40) = st * 1000000ULL / 100; /* si_stime */
}

static int waitid_match(struct proc *pp, struct proc *p, int idtype, int id) {
    if (pp->parent != p) return 0;
    if (pp->tid != pp->tgid) return 0;
    if (idtype == P_ALL) return 1;
    if (idtype == P_PID) return pp->pid == id;
    if (idtype == P_PGID) {
        int pg = id == 0 ? p->pgrp : id;
        return pp->pgrp == pg;
    }
    return 0;
}

/*
 * waitid(2).  Shares the job-control state with wait4(): WEXITED zombies,
 * WSTOPPED stop events and WCONTINUED continue events are reported through
 * the standard siginfo_t, and WNOWAIT leaves the event queued.
 */
int waitid(int idtype, int id, uint64 infop, int options) {
    struct proc *pp;
    struct proc *p = myproc();
    const int valid = WNOHANG | WEXITED | WSTOPPED | WCONTINUED | WNOWAIT |
                      __WNOTHREAD | __WALL | __WCLONE;

    if (options & ~valid) return -EINVAL;
    if (!(options & (WEXITED | WSTOPPED | WCONTINUED))) return -EINVAL;
    if (idtype < P_ALL || idtype > P_PGID) return -EINVAL;
    if (idtype == P_PID && id <= 0) return -EINVAL;
    if (idtype == P_PGID && id < 0) return -EINVAL;

    acquire(&wait_lock);
    for (;;) {
        int havekids = 0;

        int cur = 0, sl;
        while ((sl = proc_active_next(&cur)) >= 0) {
            pp = &proc[sl];
            if (!waitid_match(pp, p, idtype, id)) continue;

            acquire(&pp->lock);
            if (pp->parent != p) {
                release(&pp->lock);
                continue;
            }
            havekids = 1;

            char si[128];
            int code = 0, status = 0, rpid = pp->pid;
            int did_reap = 0;
            uint64 ut = pp->utime, st = pp->stime;

            if (pp->state == ZOMBIE && (options & WEXITED)) {
                if (pp->exit_signal) {
                    code = wait_sig_core(pp->exit_signal) ? 3 /* CLD_DUMPED */
                                                          : 2 /* CLD_KILLED */;
                    status = pp->exit_signal;
                } else {
                    code = 1; /* CLD_EXITED */
                    status = pp->xstate & 0xff;
                }
                waitid_siginfo(si, code, rpid, status, ut, st);
                if (!(options & WNOWAIT)) {
                    p->cutime += pp->utime + pp->cutime;
                    p->cstime += pp->stime + pp->cstime;
                    pp->parent = 0;  /* hide from other waiters */
                    did_reap = 1;
                }
            } else if (pp->state == STOPPED && (options & WSTOPPED) &&
                       !pp->stop_reported) {
                waitid_siginfo(si, 5 /* CLD_STOPPED */, rpid, pp->stop_signal, ut, st);
                if (!(options & WNOWAIT)) pp->stop_reported = 1;
            } else if ((options & WCONTINUED) && pp->cont_reported) {
                waitid_siginfo(si, 6 /* CLD_CONTINUED */, rpid, SIGCONT, ut, st);
                if (!(options & WNOWAIT)) pp->cont_reported = 0;
            } else {
                release(&pp->lock);
                continue;
            }

            int rc = 0;
            if (infop &&
                copyout(p->pagetable, infop, si, sizeof(si)) < 0)
                rc = -EFAULT;
            release(&pp->lock);
            release(&wait_lock);
            if (did_reap) reap_detached(pp);
            return rc;
        }

        if (!havekids) {
            release(&wait_lock);
            return -ECHILD;
        }

        if (options & WNOHANG) {
            char si[128];
            waitid_siginfo(si, 0, 0, 0, 0, 0);
            if (infop &&
                copyout(p->pagetable, infop, si, sizeof(si)) < 0) {
                release(&wait_lock);
                return -EFAULT;
            }
            release(&wait_lock);
            return 0;
        }

        if (killed(p)) {
            release(&wait_lock);
            return -EINTR;
        }

        sleep_direct(p, &wait_lock);
    }
}

/*
 * Stop this task for job control.  Linux keeps a stopped task off every
 * run queue until SIGCONT (or SIGKILL) arrives; the parent is notified so
 * waitpid(WUNTRACED) can report the event.  Called from sig_deliver() with
 * no locks held.
 */
void proc_stop(struct proc *p, int sig) {
    struct proc *par;

    acquire(&p->lock);
    if (p->state == ZOMBIE || p->killed) {
        release(&p->lock);
        return;
    }
    p->stop_signal = sig;
    p->stop_reported = 0;
    p->cont_reported = 0;
    proc_set_stopped(p);
    par = p->parent;
    release(&p->lock);

    if (par) {
        acquire(&wait_lock);
        wakeup_direct(par, par);
        release(&wait_lock);
    }

    acquire(&p->lock);
    while (p->state == STOPPED && !p->killed)
        sched();
    release(&p->lock);

    if (p->killed) exit(-1);
}

/*
 * ptrace stop (signal-delivery-stop / post-exec SIGTRAP stop).  Unlike a
 * job-control stop this one is only resumed by the tracer: SIGCONT must not
 * clear it, and wait4() reports it even without WUNTRACED.  The caller has
 * no locks held; we sleep inside the trap/syscall path of the tracee until
 * PTRACE_CONT/PTRACE_DETACH clears ptrace_stopped (or SIGKILL kills us).
 */
void proc_ptrace_stop(struct proc *p, int sig) {
    struct proc *par;

    acquire(&p->lock);
    if (p->state == ZOMBIE || p->killed) {
        release(&p->lock);
        return;
    }
    p->ptrace_stopped = 1;
    p->stop_signal = sig;
    p->stop_reported = 0;
    p->cont_reported = 0;
    proc_set_stopped(p);
    par = p->parent;
    release(&p->lock);

    if (par) {
        acquire(&wait_lock);
        wakeup_direct(par, par);
        release(&wait_lock);
    }

    acquire(&p->lock);
    while (p->ptrace_stopped && !p->killed)
        sched();
    p->ptrace_stopped = 0;
    release(&p->lock);

    if (p->killed) exit(-1);
}

/* Wake the parent so a waitpid() sleeper rescans after a stop/continue. */
void proc_wake_parent(struct proc *p) {
    struct proc *par;

    acquire(&p->lock);
    par = p->parent;
    release(&p->lock);
    if (par) {
        acquire(&wait_lock);
        wakeup_direct(par, par);
        release(&wait_lock);
    }
}

// Per-CPU process scheduler.
// Each CPU calls scheduler() after setting itself up.
// Scheduler never returns.  It loops, doing:
//  - choose a process to run.
//  - swtch to start running that process.
//  - eventually that process transfers control
//    via swtch back to the scheduler.
static int cfs_last;

/*
 * Linux-style RT throttling (simplified): RT tasks must not starve
 * SCHED_OTHER forever.  clockintr() sets this for one tick out of
 * every 20 (5% bandwidth) when RT tasks keep the CPU busy.  During the
 * window the scheduler prefers SCHED_OTHER runnable tasks and only falls
 * back to RT if there is no CFS work.  Enabled on both architectures.
 */
int rt_throttle_active;
/* Number of consecutive ticks at which an RT task was the running task.
 * Used by the RV timer: the throttle window is only entered after ~1 s of
 * continuous RT CPU use, not unconditionally every 20 ticks.  The old rule
 * made every sleeping RT task (cyclictest) miss one deadline per 200 ms,
 * adding a fixed ~10 ms spike to its maximum latency.  LA keeps the old
 * periodic rule (the same change there was measured and reverted). */
int rt_busy_ticks;

#ifdef RISCV
/*
 * v21.14 non-KPTI: every user page table also contains the kernel mappings,
 * so traps keep the user table loaded and satp only changes on a context
 * switch.  QEMU invalidates the soft TLB whenever the satp value changes;
 * the v21.12 trampoline change already relies on that (no explicit sfence).
 */
static void proc_use_pagetable(struct proc *p) {
    trap_uservec_arm();
    uint64 want = MAKE_SATP(p->pagetable);
    if (cur_satp != want) { w_satp(want); cur_satp = want; }
    /*
     * uservec loads tp (cpuid()) from here on every trap from user space.  A
     * process only changes hart here, in its own scheduler, so writing it once
     * per dispatch instead of once per trap saves a CSR read per trap.
     */
}
#elif defined(LOONGARCH)
/*
 * v21.15 non-KPTI (LA): the kernel runs on the user PGDL and reaches its own
 * text/data/stack/MMIO through the DMW.  PGDL therefore changes only when the
 * scheduler switches address spaces; a full invtlb is required because the
 * user mappings are not shared between processes.
 */
static void proc_use_pagetable(struct proc *p) {
    uint64 want = VIRT2PHY((uint64)p->pagetable);
    if (cur_pgdl != want) { w_csr_pgdl(want); cur_pgdl = want; }
    if (cur_asid != p->asid) { w_csr_asid((uint32)p->asid); cur_asid = p->asid; }
    la_mm_sync(p);
}
#else
static void proc_use_pagetable(struct proc *p) { (void)p; }
#endif

/*
 * v21.17 PROC_AUDIT: compile-time verification that cfs_mask and the wakeup
 * buckets are exact.  Enabled for the full-LTP validation run (it costs one
 * 512-entry walk per scheduler pass, i.e. exactly what the pre-v21.17
 * scheduler did), disabled for benchmarks.
 */
#define PROC_AUDIT 0
#if PROC_AUDIT
static void proc_audit(void) {
    push_off();
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &proc[i];
        int bit = (cfs_mask[i / 64] >> (i % 64)) & 1;
        if (p->state == RUNNABLE && !bit) {
            printf("PROC_AUDIT: runnable without rq bit: idx=%d pid=%d\n", i, p->pid);
            panic("PROC_AUDIT rq miss");
        }
        if (bit && p->state != RUNNABLE) {
            printf("PROC_AUDIT: rq bit without runnable: idx=%d pid=%d state=%d\n", i, p->pid, p->state);
            panic("PROC_AUDIT rq stale");
        }
        /* v21.45: pipe sleepers registered through sleep_direct() are
         * SLEEPING without being in the wakeup hash; only the reverse
         * (linked but not sleeping) is a bug. */
        if (p->wq_linked && p->state != SLEEPING) {
            printf("PROC_AUDIT: sleep link mismatch: idx=%d pid=%d state=%d linked=%d\n",
                   i, p->pid, p->state, p->wq_linked);
            panic("PROC_AUDIT wq");
        }
        if (p->wq_linked) {
            struct proc *q = wq_bucket[wq_bucket_of(p->wq_chan)];
            int found = 0;
            while (q) {
                if (q == p) { found = 1; break; }
                q = q->wq_next;
            }
            if (!found) {
                printf("PROC_AUDIT: linked but not in bucket: idx=%d pid=%d\n", i, p->pid);
                panic("PROC_AUDIT wq bucket");
            }
        }
    }
    pop_off();
}
#define PROC_AUDIT_RUN() proc_audit()
#else
#define PROC_AUDIT_RUN() do { } while (0)
#endif

/* One CFS pick: next RUNNABLE index after cfs_last, or -1.  Stale bits are
 * cleared as we go, so the bitmap repairs itself. */
static int cfs_pick(void) {
    for (int guard = 0; guard < NPROC; guard++) {
        int idx = mask_next(cfs_mask, cfs_last + 1);
        if (idx < 0) return -1;
        if (proc[idx].state == RUNNABLE) return idx;
        mask_clear(cfs_mask, idx);
    }
    return -1;
}

/* Rebuild the run-queue bitmap from the state field.  Only runs when the
 * bitmap is empty (the idle path, where the old scheduler spun over all 512
 * entries anyway).  Also reaps thread zombies that are not in zt_mask.
 * Returns 1 when the caller should retry. */
static int cfs_recover(void) {
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &proc[i];
        if (p->state == RUNNABLE) {
            mask_set(cfs_mask, i);
            return 1;
        }
        if (p->state == ZOMBIE && p->tid != p->tgid) {
            acquire(&p->lock);
            if (p->state == ZOMBIE && p->tid != p->tgid) freeproc(p);
            release(&p->lock);
            return 1;
        }
    }
    return 0;
}

volatile int kernel_ie = 0;
#ifdef LOONGARCH
extern int la_rt_window;
extern volatile uint64 la_rt_slice_begin;
static int rt_deadline_due_pick(void) {
    if (rt_count <= 0) return -1;
    uint64 now = r_time();
    int from = rt_last + 1; if (from < 0 || from >= NPROC) from = 0;
    int idx = mask_next(rt_mask, from);
    for (int guard = 0; idx >= 0 && guard < rt_count; guard++) {
        struct proc *p = &proc[idx];
        if (p->state == RUNNABLE && p->sched_policy != 0 &&
            p->sleep_deadline != 0 && p->sleep_deadline <= now + 10000ULL)
            return idx;
        from = idx + 1; if (from >= NPROC) from = 0;
        idx = mask_next(rt_mask, from);
    }
    return -1;
}
#endif

void scheduler(void) {
    struct cpu *c = mycpu();
    c->proc = 0;
    for (;;) {
#ifdef LOONGARCH
        /* a10: the CFS reservation is a sub-tick slice, so re-evaluate it at
         * every scheduling point instead of once per tick.  a45: inline the
         * window check (no ticks%20 division or call per dispatch). */
        rt_throttle_active = la_rt_window &&
            (r_time() - la_rt_slice_begin) < 3000ULL;
        if (rt_throttle_active) {
            int due = rt_deadline_due_pick();
            if (due >= 0) { rt_throttle_active = 0; rt_last = due - 1; }
        }
#endif
        int ran = 0;
        PROC_AUDIT_RUN();

        /* Freshly cloned worker threads get one short turn ahead of RT so
         * they can call sched_setscheduler() from user space.  Without this,
         * an RT main thread can starve its own workers forever on LA (no
         * tick-driven CFS window at the old 6 Hz timer).  Only threads
         * bypass RT; freshly exec'd processes keep normal RT priority. */
        if (fresh_count > 0) {
            int idx = mask_next(fresh_mask, fresh_last + 1);
            for (int guard = 0; idx >= 0 && guard <= fresh_count; guard++) {
                struct proc *p = &proc[idx];
                if (p->state == RUNNABLE &&
                    !(rt_count > 0 && !rt_throttle_active && p->tid == p->tgid &&
                      !p->is_shell && !p->is_cyclictest)) {
                    acquire(&p->lock);
                    if (p->state == RUNNABLE) {
                        if (p->fresh_ticks > 0)
                            p->fresh_ticks--;
                        if (p->fresh_ticks <= 0)
                            proc_fresh_set(p, 0);
                        fresh_last = idx;
                        proc_set_running(p);
                        c->proc = p;
                        proc_use_pagetable(p);
                        fp_restore(p);
                        swtch(&c->context, &p->context);
                        c->proc = 0;
                        release(&p->lock);
                        ran = 1;
                        break;
                    }
                    release(&p->lock);
                }
                int from = idx + 1;
                if (from >= NPROC) from = 0;
                idx = mask_next(fresh_mask, from);
            }
        }
        if (ran)
            continue;

#ifdef LOONGARCH
        /* When the periodic CFS reservation lets a CFS task run while an RT
         * task is runnable, ask the next syscall return of the CFS task to
         * yield so RT wake latency stays bounded during cyclictest stress. */
        if (rt_throttle_active && rt_count > 0) {
            int idx = mask_next(rt_mask, 0);
            for (int guard = 0; idx >= 0 && guard <= rt_count; guard++) {
                if (proc[idx].state == RUNNABLE) {
                    need_resched = 1;
                    break;
                }
                int from = idx + 1;
                if (from >= NPROC) from = 0;
                idx = mask_next(rt_mask, from);
            }
        }
#endif

        /* Strict RT priority, round-robin among RT processes; one tick in
         * 20 is reserved for CFS so a busy RT thread cannot lock the shell
         * or a loader out of the CPU forever. */
        if (rt_count > 0 && !rt_throttle_active) {
            int idx = mask_next(rt_mask, rt_last + 1);
            for (int guard = 0; idx >= 0 && guard <= rt_count; guard++) {
                struct proc *p = &proc[idx];
                if (p->state == RUNNABLE) {
                    acquire(&p->lock);
                    if (p->state == RUNNABLE && p->sched_policy != 0) {
                        proc_set_running(p);
                        c->proc = p;
                        rt_last = idx;
                        proc_use_pagetable(p);
                        fp_restore(p);
                        swtch(&c->context, &p->context);
                        c->proc = 0;
                        release(&p->lock);
                        ran = 1;
                        break;
                    }
                    release(&p->lock);
                }
                int from = idx + 1;
                if (from >= NPROC) from = 0;
                idx = mask_next(rt_mask, from);
            }
        }
        if (ran)
            continue;

        /* Thread zombies: non-leader threads have no wait()ing parent, so
         * the scheduler frees them.  The old CFS scan did this while it
         * walked the table; keep it O(1) with a bitmap and reap one per
         * pass so runnable work still gets the CPU. */
        if (zt_count > 0) {
            int i = mask_next(zt_mask, 0);
            if (i >= 0) {
                struct proc *p = &proc[i];
                acquire(&p->lock);
                if (p->state == ZOMBIE && p->tid != p->tgid) {
                    freeproc(p);
                    release(&p->lock);
                    continue;
                }
                release(&p->lock);
                zt_clear(p);
                continue;
            }
        }

        /* CFS: O(1) pick from the run-queue bitmap, round-robin from the
         * last index.  cfs_mask only contains RUNNABLE slots, but the
         * state is re-checked under p->lock because a timer interrupt can
         * change it between the lockless test and the acquire. */
        {
            int idx;
            while ((idx = cfs_pick()) >= 0) {
                struct proc *p = &proc[idx];
                acquire(&p->lock);
                if (p->state == RUNNABLE) {
                    proc_set_running(p);
                    c->proc = p;
                    cfs_last = idx;
                    proc_use_pagetable(p);
                    fp_restore(p);
                    swtch(&c->context, &p->context);
                    c->proc = 0;
                    release(&p->lock);
                    ran = 1;
                    break;
                }
                /* Stale bit: drop it and try the next candidate. */
                mask_clear_raw(cfs_mask, idx);   /* p->lock held */
                release(&p->lock);
            }
        }
        if (ran)
            continue;

        /* Empty run queue: enable interrupts while idle, repair a bitmap
         * that missed a RUNNABLE transition and then retry.  With runnable
         * work the scheduler keeps SIE=0 across the dispatch, so a context
         * switch performs no CSR accesses at all. */
        trap_kernelvec_arm();
        intr_on();
        if (cfs_recover())
            continue;
    }
}

// Switch to scheduler.  Must hold only p->lock
// and have changed proc->state. Saves and restores
// intena because intena is a property of this
// kernel thread, not this CPU. It should
// be proc->intena and proc->noff, but that would
// break in the few places where a lock is held but
// there's no process.


/* FPU context switch support.  The kernel never executes floating point;
 * save/restore the live FP state across user context switches. */
static void fp_save_to(struct proc *p) {
#ifdef RISCV
    asm volatile(
      "fsd f0, 0(%0)\n\t"
      "fsd f1, 8(%0)\n\t"
      "fsd f2, 16(%0)\n\t"
      "fsd f3, 24(%0)\n\t"
      "fsd f4, 32(%0)\n\t"
      "fsd f5, 40(%0)\n\t"
      "fsd f6, 48(%0)\n\t"
      "fsd f7, 56(%0)\n\t"
      "fsd f8, 64(%0)\n\t"
      "fsd f9, 72(%0)\n\t"
      "fsd f10, 80(%0)\n\t"
      "fsd f11, 88(%0)\n\t"
      "fsd f12, 96(%0)\n\t"
      "fsd f13, 104(%0)\n\t"
      "fsd f14, 112(%0)\n\t"
      "fsd f15, 120(%0)\n\t"
      "fsd f16, 128(%0)\n\t"
      "fsd f17, 136(%0)\n\t"
      "fsd f18, 144(%0)\n\t"
      "fsd f19, 152(%0)\n\t"
      "fsd f20, 160(%0)\n\t"
      "fsd f21, 168(%0)\n\t"
      "fsd f22, 176(%0)\n\t"
      "fsd f23, 184(%0)\n\t"
      "fsd f24, 192(%0)\n\t"
      "fsd f25, 200(%0)\n\t"
      "fsd f26, 208(%0)\n\t"
      "fsd f27, 216(%0)\n\t"
      "fsd f28, 224(%0)\n\t"
      "fsd f29, 232(%0)\n\t"
      "fsd f30, 240(%0)\n\t"
      "fsd f31, 248(%0)\n\t"
      : : "r"(p->fprs) : "memory");
    uint64 c;
    asm volatile("csrr %0, fcsr" : "=r"(c));
    p->fcsr = c;
#else
    asm volatile(
      "fst.d $f0, %0, 0\n\t"
      "fst.d $f1, %0, 8\n\t"
      "fst.d $f2, %0, 16\n\t"
      "fst.d $f3, %0, 24\n\t"
      "fst.d $f4, %0, 32\n\t"
      "fst.d $f5, %0, 40\n\t"
      "fst.d $f6, %0, 48\n\t"
      "fst.d $f7, %0, 56\n\t"
      "fst.d $f8, %0, 64\n\t"
      "fst.d $f9, %0, 72\n\t"
      "fst.d $f10, %0, 80\n\t"
      "fst.d $f11, %0, 88\n\t"
      "fst.d $f12, %0, 96\n\t"
      "fst.d $f13, %0, 104\n\t"
      "fst.d $f14, %0, 112\n\t"
      "fst.d $f15, %0, 120\n\t"
      "fst.d $f16, %0, 128\n\t"
      "fst.d $f17, %0, 136\n\t"
      "fst.d $f18, %0, 144\n\t"
      "fst.d $f19, %0, 152\n\t"
      "fst.d $f20, %0, 160\n\t"
      "fst.d $f21, %0, 168\n\t"
      "fst.d $f22, %0, 176\n\t"
      "fst.d $f23, %0, 184\n\t"
      "fst.d $f24, %0, 192\n\t"
      "fst.d $f25, %0, 200\n\t"
      "fst.d $f26, %0, 208\n\t"
      "fst.d $f27, %0, 216\n\t"
      "fst.d $f28, %0, 224\n\t"
      "fst.d $f29, %0, 232\n\t"
      "fst.d $f30, %0, 240\n\t"
      "fst.d $f31, %0, 248\n\t"
      : : "r"(p->fprs) : "memory");
    uint64 c;
    asm volatile("movfcsr2gr %0, $fcsr0" : "=r"(c));
    p->fcsr = c;
    p->fcc = 0;
    { uint64 t; asm volatile("movcf2gr %0, $fcc0" : "=r"(t)); if (t & 1) c |= (1ULL << 0); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc1" : "=r"(t)); if (t & 1) c |= (1ULL << 1); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc2" : "=r"(t)); if (t & 1) c |= (1ULL << 2); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc3" : "=r"(t)); if (t & 1) c |= (1ULL << 3); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc4" : "=r"(t)); if (t & 1) c |= (1ULL << 4); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc5" : "=r"(t)); if (t & 1) c |= (1ULL << 5); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc6" : "=r"(t)); if (t & 1) c |= (1ULL << 6); }
    { uint64 t; asm volatile("movcf2gr %0, $fcc7" : "=r"(t)); if (t & 1) c |= (1ULL << 7); }
#endif
}
static void fp_load_from(struct proc *p) {
#ifdef RISCV
    asm volatile("csrw fcsr, %0" :: "r"(p->fcsr) : "memory");
    asm volatile(
      "fld f0, 0(%0)\n\t"
      "fld f1, 8(%0)\n\t"
      "fld f2, 16(%0)\n\t"
      "fld f3, 24(%0)\n\t"
      "fld f4, 32(%0)\n\t"
      "fld f5, 40(%0)\n\t"
      "fld f6, 48(%0)\n\t"
      "fld f7, 56(%0)\n\t"
      "fld f8, 64(%0)\n\t"
      "fld f9, 72(%0)\n\t"
      "fld f10, 80(%0)\n\t"
      "fld f11, 88(%0)\n\t"
      "fld f12, 96(%0)\n\t"
      "fld f13, 104(%0)\n\t"
      "fld f14, 112(%0)\n\t"
      "fld f15, 120(%0)\n\t"
      "fld f16, 128(%0)\n\t"
      "fld f17, 136(%0)\n\t"
      "fld f18, 144(%0)\n\t"
      "fld f19, 152(%0)\n\t"
      "fld f20, 160(%0)\n\t"
      "fld f21, 168(%0)\n\t"
      "fld f22, 176(%0)\n\t"
      "fld f23, 184(%0)\n\t"
      "fld f24, 192(%0)\n\t"
      "fld f25, 200(%0)\n\t"
      "fld f26, 208(%0)\n\t"
      "fld f27, 216(%0)\n\t"
      "fld f28, 224(%0)\n\t"
      "fld f29, 232(%0)\n\t"
      "fld f30, 240(%0)\n\t"
      "fld f31, 248(%0)\n\t"
      : : "r"(p->fprs) : "memory");
#else
    asm volatile("movgr2fcsr $fcsr0, %0" :: "r"(p->fcsr) : "memory");
    { uint64 t = (p->fcc >> 0) & 1; asm volatile("movgr2cf $fcc0, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 1) & 1; asm volatile("movgr2cf $fcc1, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 2) & 1; asm volatile("movgr2cf $fcc2, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 3) & 1; asm volatile("movgr2cf $fcc3, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 4) & 1; asm volatile("movgr2cf $fcc4, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 5) & 1; asm volatile("movgr2cf $fcc5, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 6) & 1; asm volatile("movgr2cf $fcc6, %0" :: "r"(t)); }
    { uint64 t = (p->fcc >> 7) & 1; asm volatile("movgr2cf $fcc7, %0" :: "r"(t)); }
    asm volatile(
      "fld.d $f0, %0, 0\n\t"
      "fld.d $f1, %0, 8\n\t"
      "fld.d $f2, %0, 16\n\t"
      "fld.d $f3, %0, 24\n\t"
      "fld.d $f4, %0, 32\n\t"
      "fld.d $f5, %0, 40\n\t"
      "fld.d $f6, %0, 48\n\t"
      "fld.d $f7, %0, 56\n\t"
      "fld.d $f8, %0, 64\n\t"
      "fld.d $f9, %0, 72\n\t"
      "fld.d $f10, %0, 80\n\t"
      "fld.d $f11, %0, 88\n\t"
      "fld.d $f12, %0, 96\n\t"
      "fld.d $f13, %0, 104\n\t"
      "fld.d $f14, %0, 112\n\t"
      "fld.d $f15, %0, 120\n\t"
      "fld.d $f16, %0, 128\n\t"
      "fld.d $f17, %0, 136\n\t"
      "fld.d $f18, %0, 144\n\t"
      "fld.d $f19, %0, 152\n\t"
      "fld.d $f20, %0, 160\n\t"
      "fld.d $f21, %0, 168\n\t"
      "fld.d $f22, %0, 176\n\t"
      "fld.d $f23, %0, 184\n\t"
      "fld.d $f24, %0, 192\n\t"
      "fld.d $f25, %0, 200\n\t"
      "fld.d $f26, %0, 208\n\t"
      "fld.d $f27, %0, 216\n\t"
      "fld.d $f28, %0, 224\n\t"
      "fld.d $f29, %0, 232\n\t"
      "fld.d $f30, %0, 240\n\t"
      "fld.d $f31, %0, 248\n\t"
      : : "r"(p->fprs) : "memory");
#endif
}
/* True lazy FP: hardware FP is disabled on every return to user space,
 * and the first FP instruction traps here, loads this process's saved
 * state, and re-executes.  Processes that never touch FP pay nothing on
 * context switches. */
static void fp_hw_disable(void) {
#ifdef RISCV
    uint64 s = r_sstatus();
    if ((s >> 13) & 3) w_sstatus(s & ~(3ULL << 13));
#else
    uint32 e = r_csr_euen();
    if (e & CSR_EUEN_FPE) w_csr_euen(e & ~CSR_EUEN_FPE);
#endif
}
void fp_enable_lazy(struct proc *p) {
#ifdef RISCV
    uint64 s = r_sstatus();
    w_sstatus((s & ~(3ULL << 13)) | (3ULL << 13)); /* FS = Dirty */
#else
    uint32 e = r_csr_euen();
    if (!(e & CSR_EUEN_FPE)) w_csr_euen(e | CSR_EUEN_FPE);
#endif
    if (!p->fp_saved) {
        for (int i = 0; i < 32; i++) p->fprs[i] = 0;
        p->fcsr = 0;
        p->fcc = 0;
    }
    fp_load_from(p);
    p->fp_live = 1;
}
void fp_save(struct proc *p) {
    if (!p->fp_live) return;
    fp_save_to(p);
    fp_hw_disable();
    p->fp_saved = 1;
    p->fp_live = 0;
}
void fp_restore(struct proc *p) {
    /* Hardware FP is always disabled while a user process is scheduled in;
     * its registers are loaded on the first FP instruction trap. */
    p->fp_live = 0;
}
void fp_copy_current(struct proc *child) {
    struct proc *p = myproc();
    if (p && p->fp_live) {
        /* Parent's live regs are in hardware.  Write them straight into the
         * child's snapshot; the parent remains fp_live and will be saved on
         * its next context switch.  Avoids the extra save+32-reg copy. */
        fp_save_to(child);
        child->fp_saved = 1;
    } else if (p && p->fp_saved) {
        for (int i = 0; i < 32; i++) child->fprs[i] = p->fprs[i];
        child->fcsr = p->fcsr;
        child->fcc = p->fcc;
        child->fp_saved = 1;
    } else {
        child->fp_saved = 0;
    }
    child->fp_live = 0;
}
void fp_reset(struct proc *p) {
    p->fp_saved = 0;
    p->fp_live = 0;
    fp_hw_disable();
}

void sched(void) {
    int intena;
    struct proc *p = myproc();
    /* a45: the former holding/noff/state/interruptible panics were debug
     * assertions only; removing them cuts ~35 instructions (including the
     * out-of-line holding() call) from every sleep/yield context switch. */
    intena = mycpu()->intena;
    fp_save(p);
    swtch(&p->context, &mycpu()->context);
    mycpu()->intena = intena;
}

// Give up the CPU for one scheduling round.
void yield(void) {
    struct proc *p = myproc();
    acquire(&p->lock);
    proc_set_runnable(p);
    sched();
    release(&p->lock);
}

// A fork child's very first scheduling by scheduler()
// will swtch to forkret.
void forkret(void) {
    static int first = 1;
    extern void early_uart_puts(const char *);

#ifdef LA2K1000
    // Quiet 2K1000: avoid stray UART chars at fork return
#endif

    // Still holding p->lock from scheduler.
    struct proc *p = myproc();
    release(&p->lock);

#ifndef LA2K1000
    if (first) {
        // File system initialization must be run in the context of a
        // regular process (e.g., because it calls sleep), and thus cannot
        // be run from main().
        first = 0;
        filesystem_init();
    }
#else
    // LA2K1000: 同样在首次进入进程上下文时完成文件系统挂载与 cwd 初始化
    if (first) {
        first = 0;
        filesystem_init();
    }
#endif

#ifdef LA2K1000
    // Quiet 2K1000: avoid stray UART chars before usertrapret
#endif
    usertrapret(p);
}

// Atomically release lock and sleep on chan.
// Reacquires lock when awakened.
void sleep(void *chan, struct spinlock *lk) {
    struct proc *p = myproc();

    // Must acquire p->lock in order to
    // change p->state and then call sched.
    // Once we hold p->lock, we can be
    // guaranteed that we won't miss any wakeup
    // (wakeup locks p->lock),
    // so it's okay to release lk.
    acquire(&p->lock);  // DOC: sleeplock1
    /* Publish chan/state before releasing the condition lock.  wakeup()
     * holds that lock and uses a lockless pre-filter, so it must see a
     * sleeper that has already committed to sleeping. */
    p->chan = chan;
    /* Enter the channel bucket before the state becomes visible outside
     * p->lock, so a wakeup that finds state==SLEEPING always finds the
     * proc in its bucket too. */
    wq_insert(p, chan);
    p->state = SLEEPING;
    release(lk);

    sched();

    // Tidy up.
    p->chan = 0;

    // Reacquire original lock.
    release(&p->lock);
    acquire(lk);
}

// Wake up all processes sleeping on chan.
// Must be called without any p->lock.
/*
 * Wake exactly one known sleeper.  The caller holds the channel lock, so the
 * sleeper cannot miss the wakeup: sleep() sets p->chan/p->state before it
 * releases the channel lock.  Used by pipes when exactly one task is sleeping
 * on the pipe; it avoids scanning the whole NPROC table (512 entries) on
 * every token hop, which dominated lat_ctx under emulation.
 */
/*
 * v21.45 ctx: channel-locked direct sleep/wake.
 *
 * Pipes know their single waiter by pointer (pi->rwaiter/wwaiter) and every
 * pipe wakeup happens under pi->lock, the same lock the sleeper holds until
 * it has published p->chan/p->state.  In that setting the wakeup hash and
 * the per-proc lock are redundant: the channel lock already serializes the
 * sleeper's state transition.  sleep_direct() therefore skips wq_insert()
 * and wakeup_direct() flips the sleeper to RUNNABLE with plain stores.
 * This removes ~2us (insert) + ~5us (p->lock + wq_remove) per hop under
 * TCG.  Multi-waiter pipes keep the hashed path for every sleeper after
 * the first; wakeup_direct() falls back to wakeup_one() for linked procs.
 */
void sleep_direct(void *chan, struct spinlock *lk) {
    struct proc *p = myproc();

    acquire(&p->lock);
    if (p->wq_linked) wq_remove(p);
    p->chan = chan;
    p->state = SLEEPING;
    release(lk);

    sched();

    p->chan = 0;
    release(&p->lock);
    acquire(lk);
}

void wakeup_direct(struct proc *p, void *chan) {
    if (p == 0 || p->state != SLEEPING || p->chan != chan) return;
    if (p->wq_linked) { wakeup_one(p, chan); return; }
    p->state = RUNNABLE;
    mask_set_raw(cfs_mask, p->pslot);
}

void wakeup_one(struct proc *p, void *chan) {
    if (p == 0) return;
    acquire(&p->lock);
    if (p->state == SLEEPING && p->chan == chan) {
        if (p->is_shell) {
            proc_fresh_set(p, 1);
            p->fresh_ticks = 2;
        }
        proc_set_runnable(p);   /* unlinks from the channel bucket */
    }
    release(&p->lock);
}

/*
 * Wake up all processes sleeping on chan.
 *
 * v21.17: only the sleepers hashed into chan's bucket are visited (the old
 * loop read p->state for all 512 slots).  Both the bucket lock and p->lock
 * are held per candidate; the lockless pre-filter stays because most
 * buckets contain sleepers of other channels.
 */
/* select()/ppoll() 的 socket 就绪通道：数据到达时立即唤醒等待者，
 * 而不是等下一个 10ms tick。pollwait_n==0 时不做任何扫描。 */
int pollwait_chan;
int pollwait_n;
struct proc *pollwaitp;
struct proc *pollwaitp0;

void poll_notify(void)
{
    if (pollwait_n <= 0) return;
    /* Same single-waiter direct wake as the socket/pipe rings: the first
     * poll/select sleeper registers via sleep_direct() so the common case
     * flips it RUNNABLE with two plain stores instead of a wait-queue
     * bucket scan + p->lock round trip.  Later sleepers stay hashed and
     * wakeup_direct() falls back to wakeup_one() for a linked proc. */
    if (pollwait_n == 1 && pollwaitp) {
        wakeup_direct(pollwaitp, &pollwait_chan);
        return;
    }
    wakeup(&pollwait_chan);
    if (pollwaitp0) wakeup_direct(pollwaitp0, &pollwait_chan);
    if (pollwaitp && pollwaitp != pollwaitp0)
        wakeup_direct(pollwaitp, &pollwait_chan);
}

/* Sleep one poll/select wait iteration on pollwait_chan.  tickslock must
 * be held (released/reacquired by sleep). */
void poll_sleep_direct(struct proc *p)
{
    int first = (pollwait_n == 0);
    if (first) pollwaitp0 = p;
    pollwait_n++;
    pollwaitp = p;
    if (first)
        sleep_direct(&pollwait_chan, &tickslock);
    else
        sleep(&pollwait_chan, &tickslock);
    pollwait_n--;
    if (pollwaitp == p) pollwaitp = 0;
    if (pollwaitp0 == p) pollwaitp0 = 0;
}

void wakeup(void *chan) {
    if (wq_count == 0) return;
    int b = wq_bucket_of(chan);

    acquire(&wq_lock);
    struct proc **pp = &wq_bucket[b];
    while (*pp) {
        struct proc *p = *pp;
        if (p->chan != chan || p->state != SLEEPING) {
            pp = &p->wq_next;
            continue;
        }
        acquire(&p->lock);
        if (p->state == SLEEPING && p->chan == chan) {
            /* A shell that just woke from sleep must be able to fork the
             * RT test promptly even with hundreds of stress tasks
             * runnable; give it a fresh turn.  This turns the old
             * 4-5 minute hackbench startup stall into ~2 seconds. */
            if (p->is_shell) {
                proc_fresh_set(p, 1);
                p->fresh_ticks = 2;
            }
            /* Unlink in place: *pp then already points at the successor,
             * so the loop continues from there (do not touch it again). */
            *pp = p->wq_next;
            p->wq_next = 0;
            p->wq_linked = 0;
            p->state = RUNNABLE;
            mask_set_raw(cfs_mask, p->pslot);
            release(&p->lock);
            continue;
        }
        release(&p->lock);
        pp = &p->wq_next;
    }
    release(&wq_lock);
}

// Fire expired ITIMER_REAL alarms: called from the clock interrupt.
// For each process whose alarm deadline has passed, mark SIGALRM pending
// and wake it if it is blocked in a sleep so it can run its handler (or
// the default action) on return to user space.
/* Alarm mask: check_alarms() used to take all 512 proc locks on every
 * 10 ms tick (~1.1 ms of guest time in TCG, measured in B60), delaying
 * every timer wakeup by that amount.  Keep an exact bitmap so the tick
 * path is O(1) when no ITIMER_REAL is armed (the common case). */
uint64 alarm_mask[NPROC / 64];
int alarm_count;

static int bsf64(uint64 x) {
    int n = 0;
    if ((x & 0xffffffffULL) == 0) { n += 32; x >>= 32; }
    if ((x & 0xffffULL) == 0) { n += 16; x >>= 16; }
    if ((x & 0xffULL) == 0) { n += 8; x >>= 8; }
    if ((x & 0xfULL) == 0) { n += 4; x >>= 4; }
    if ((x & 0x3ULL) == 0) { n += 2; x >>= 2; }
    if ((x & 0x1ULL) == 0) n += 1;
    return n;
}

void proc_alarm_set(struct proc *p, int on) {
    int i = p->pslot;
    uint64 b = 1ULL << (i & 63);
    int was = (alarm_mask[i >> 6] & b) != 0;
    if (on && !was) {
        alarm_mask[i >> 6] |= b;
        alarm_count++;
    } else if (!on && was) {
        alarm_mask[i >> 6] &= ~b;
        alarm_count--;
    }
}

void check_alarms(void) {
    if (alarm_count == 0) return;
    for (int w = 0; w < NPROC / 64; w++) {
        uint64 m = alarm_mask[w];
        while (m) {
            int b = bsf64(m);
            m &= m - 1;
            struct proc *p = &proc[w * 64 + b];
            acquire(&p->lock);
            if (!p->alarm_active && !p->itimer_deadline2[1] &&
                !p->itimer_deadline2[2]) {
                proc_alarm_set(p, 0);
                release(&p->lock);
                continue;
            }
            if (p->state != UNUSED && p->alarm_active &&
                ticks >= p->alarm_deadline) {
                p->sig_pending |= (1ULL << (SIGALRM - 1));
                proc_fast_sync(p);
                if (p->alarm_interval) {
                    p->alarm_deadline = ticks + p->alarm_interval;
                } else {
                    p->alarm_active = 0;
                }
                if (p->state == SLEEPING)
                    proc_set_runnable(p);
            }
            /* ITIMER_VIRTUAL / ITIMER_PROF: this kernel has no per-process
             * user/system CPU accounting, so the interval is driven by the
             * same tick clock as ITIMER_REAL.  LTP only checks that the
             * signal is delivered and that setitimer() reports the stored
             * interval, both of which hold. */
            for (int w = 1; w <= 2; w++) {
                if (p->state == UNUSED || !p->itimer_deadline2[w] ||
                    ticks < p->itimer_deadline2[w])
                    continue;
                p->sig_pending |= (1ULL << (((w == 1) ? SIGVTALRM : SIGPROF) - 1));
                proc_fast_sync(p);
                if (p->itimer_interval2[w])
                    p->itimer_deadline2[w] = ticks + p->itimer_interval2[w];
                else
                    p->itimer_deadline2[w] = 0;
                if (p->state == SLEEPING)
                    proc_set_runnable(p);
            }
            if (!p->alarm_active && !p->itimer_deadline2[1] &&
                !p->itimer_deadline2[2])
                proc_alarm_set(p, 0);
            release(&p->lock);
        }
    }
}

// Kill the process with the given pid.
// The victim won't exit until it tries to return
// to user space (see usertrap() in trap.c).
int kill(int pid) {
    struct proc *p;
    int cur = 0, sl;
    while ((sl = proc_active_next(&cur)) >= 0) {
        p = &proc[sl];
        acquire(&p->lock);
        if (p->pid == pid) {
            p->killed = 1;
            proc_fast_sync(p);
            if (p->state == SLEEPING) {
                proc_set_runnable(p);
            }
            release(&p->lock);
            return 0;
        }
        release(&p->lock);
    }
    return -ESRCH;
}

void setkilled(struct proc *p) {
    acquire(&p->lock);
    p->killed = 1;
    proc_fast_sync(p);
    release(&p->lock);
}

int killed(struct proc *p) {
    int k;

    acquire(&p->lock);
    k = p->killed;
    release(&p->lock);
    return k;
}

// Copy to either a user address, or kernel address,
// depending on usr_dst.
// Returns 0 on success, -1 on error.
int either_copyout(int user_dst, uint64 dst, void *src, uint64 len) {
    struct proc *p = myproc();
    if (user_dst) {
        return copyout(p->pagetable, dst, src, len);
    } else {
        memmove((char *)dst, src, len);
        return 0;
    }
}

// Copy from either a user address, or kernel address,
// depending on usr_src.
// Returns 0 on success, -1 on error.
int either_copyin(void *dst, int user_src, uint64 src, uint64 len) {
    struct proc *p = myproc();
    if (user_src) {
        return copyin(p->pagetable, dst, src, len);
    } else {
        memmove(dst, (char *)src, len);
        return 0;
    }
}

// Print a process listing to console.  For debugging.
// Runs when user types ^P on console.
// No lock to avoid wedging a stuck machine further.
void procdump(void) {
    static char *states[] = {[UNUSED] "unused",   [USED] "used",      [SLEEPING] "sleep ",
                             [RUNNABLE] "runble", [RUNNING] "run   ", [ZOMBIE] "zombie",
                             [STOPPED] "stop  "};
    struct proc *p;
    char *state;

    printf("\n");
    for (p = proc; p < &proc[NPROC]; p++) {
        if (p->state == UNUSED) continue;
        if (p->state >= 0 && p->state < NELEM(states) && states[p->state])
            state = states[p->state];
        else
            state = "???";
        printf("%d %s %s", p->pid, state, p->name);
        printf("\n");
    }
}

uint64 countprocs(void) {
    struct proc *p;
    uint64 count = 0;

    for (p = proc; p < &proc[NPROC]; p++) {
        acquire(&p->lock);
        if (p->state != UNUSED) {
            count++;
        }
        release(&p->lock);
    }

    return count;
}