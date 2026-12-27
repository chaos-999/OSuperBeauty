extern int proc_active_next(int *cur);
#include "types.h"
#include "platform.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include <lock/lock.h>
#include <proc/proc.h>
#include "lib/sbi.h"
#include "time.h"
#include "mem.h"
#include "errno.h"
#include "fs/vfs/file.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/fcntl.h"

extern struct proc proc[NPROC];

/* Inline resident single-page user pointer lookup (same semantics as
 * uvm_quick_userptr) so rt_sigaction/rt_sigprocmask constant sizes fold and
 * no out-of-line walk prologue is paid on the signal syscall fast paths. */
static inline __attribute__((always_inline)) void *sig_quick_userptr(pagetable_t pagetable, uint64 va,
                                      uint64 len, int write) {
    if (len == 0 || len > PGSIZE) return 0;
    uint64 end = va + len;
    if (end < va || va >= MAXVA || end > MAXVA) return 0;
#ifdef RISCV
    if ((va < PHYSTOP && end > KERNBASE) ||
        (va < KDEV_TOP && end > KDEV_BASE)) return 0;
#endif
    uint64 va0 = PGROUNDDOWN(va);
    if (PGROUNDDOWN(end - 1) != va0) return 0;
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    struct uvm_pt_cache_entry *e = uvm_pt_cache;
    pte_t *pt;
    if (e[0].pg == pagetable && e[0].base == base)
        pt = e[0].pt;
    else if (e[1].pg == pagetable && e[1].base == base)
        pt = e[1].pt;
    else
        return uvm_quick_userptr(pagetable, va, len, write);
    if (!pt) return 0;
    pte_t pte = pt[PX(0, va)];
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    if (write) {
        if (!(pte & PTE_W) || (pte & PTE_COW) || is_zero_page(PTE2PA(pte)))
            return 0;
    }
    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return (void *)(pa + (va - va0));
}

/*
 * a118: compact always-inlined resolver for the common signal-syscall case:
 * an aligned resident struct/mask inside one page whose 2MB leaf table is
 * already in uvm_pt_cache.  Any miss or unusual layout returns 0 and the
 * caller falls through to the fully general slow path, so permissions and
 * error semantics are unchanged.  Keeping this inline avoids the out-of-line
 * sig_quick_userptr prologue/checks on every lmbench install/procmask call.
 */
static inline __attribute__((always_inline)) void *sig_fast_userptr(
        pagetable_t pagetable, uint64 va, uint64 len, int write) {
    if (va > MAXVA - len) return 0;
#ifdef RISCV
    if ((va < PHYSTOP && va + len > KERNBASE) ||
        (va < KDEV_TOP && va + len > KDEV_BASE)) return 0;
#endif
    if ((va & (PGSIZE - 1)) > PGSIZE - len) return 0;
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    struct uvm_pt_cache_entry *e = uvm_pt_cache;
    pte_t *pt;
    if (e[0].pg == pagetable && e[0].base == base)
        pt = e[0].pt;
    else if (e[1].pg == pagetable && e[1].base == base)
        pt = e[1].pt;
    else
        return 0;
    if (!pt) return 0;
    pte_t pte = pt[PX(0, va)];
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    if (write) {
        if (!(pte & PTE_W) || (pte & PTE_COW) || is_zero_page(PTE2PA(pte)))
            return 0;
    }
    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return (void *)(pa + (va & (PGSIZE - 1)));
}

// rt_sigaction system call - compact fast path for the lmbench install loop,
// general copyin/copyout logic kept in an out-of-line slow helper.
static __attribute__((noinline)) int sig_action_slow(struct proc *p, int signum,
                                                     uint64 act_addr, uint64 oldact_addr) {
    struct sigaction act, oldact;

    // 复制用户空间的sigaction结构
    if (act_addr) {
        if (copyin(p->pagetable, (char *)&act, act_addr, sizeof(act)) < 0) {
            return -EFAULT;
        }
    }

    // 注册信号处理器
    if (sig_register(p, signum, act_addr ? &act : NULL, oldact_addr ? &oldact : NULL) < 0) {
        return -EINVAL;
    }

    // 返回旧的sigaction
    if (oldact_addr) {
        if (copyout(p->pagetable, oldact_addr, (char *)&oldact, sizeof(oldact)) < 0) {
            return -EFAULT;
        }
    }

    return 0;
}

uint64 sys_rt_sigaction(void) {
    struct proc *p = myproc();
    struct trapframe *tf = p->trapframe;
    int signum = (int)tf->a0;
    uint64 act_addr = tf->a1;
    uint64 oldact_addr = tf->a2;

    if ((int)tf->a3 != 8) {
        return -EINVAL;
    }

    /*
     * a118 fast path: both structs non-NULL, 8-byte aligned, non-overlapping
     * and inside the same 4 KiB page, with a resident writable mapping whose
     * leaf table is cached.  lmbench's signal-handler install loop has this
     * exact layout.  Anything else takes sig_action_slow().
     */
    if (act_addr && oldact_addr) {
        uint64 ad = act_addr > oldact_addr ? act_addr - oldact_addr
                                           : oldact_addr - act_addr;
        if (((act_addr | oldact_addr) & 7) == 0 &&
            ad >= sizeof(struct sigaction) &&
            (act_addr >> PGSHIFT) == (oldact_addr >> PGSHIFT) &&
            (oldact_addr & (PGSIZE - 1)) <= PGSIZE - sizeof(struct sigaction) &&
            (act_addr & (PGSIZE - 1)) <= PGSIZE - sizeof(struct sigaction)) {
            struct sigaction *uold = (struct sigaction *)sig_fast_userptr(
                p->pagetable, oldact_addr, sizeof(struct sigaction), 1);
            if (uold) {
                struct sig_handlers *sh = p->sig_handlers;
                if (sh->refcount == 1) {
                    if (!sig_valid(signum) || signum == SIGKILL || signum == SIGSTOP)
                        return -EINVAL;
                    struct sigaction *uact = (struct sigaction *)(
                        (char *)uold + ((long)act_addr - (long)oldact_addr));
                    struct sigaction *slot = &sh->handlers[signum];
                    *uold = *slot;
                    *slot = *uact;
                    slot->sa_mask.__val[0] &=
                        ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
                    sh->changed_mask |= 1ULL << (signum - 1);
                    return 0;
                }
                if (sig_register(p, signum, (struct sigaction *)(
                        (char *)uold + ((long)act_addr - (long)oldact_addr)),
                        uold) < 0) {
                    return -EINVAL;
                }
                return 0;
            }
        }
    }
    return (uint64)sig_action_slow(p, signum, act_addr, oldact_addr);
}

// rt_sigprocmask system call - compact fast path for aligned same-page masks
// (pthread_create posts this 4x per thread), general code in slow helper.
static __attribute__((noinline)) int sig_procmask_slow(struct proc *p, int how,
                                                       uint64 set_addr, uint64 oldset_addr) {
    sigset_t set, oldset;
    int set_loaded = 0;
    void *oldkp = NULL;

    if (oldset_addr && (oldset_addr & 7) == 0) {
        if (set_addr && (set_addr & 7) == 0 &&
            PGROUNDDOWN(set_addr) == PGROUNDDOWN(oldset_addr)) {
            void *kp = sig_quick_userptr(p->pagetable, oldset_addr,
                                         sizeof(oldset), 1);
            if (kp) {
                oldkp = kp;
                void *skp = (char *)kp + ((long)set_addr - (long)oldset_addr);
                set.__val[0] = *(volatile uint64 *)skp;
                set_loaded = 1;
            }
        } else {
            oldkp = sig_quick_userptr(p->pagetable, oldset_addr,
                                      sizeof(oldset), 1);
        }
    }

    if (set_addr && !set_loaded) {
        if ((set_addr & 7) == 0) {
            void *kp = sig_quick_userptr(p->pagetable, set_addr,
                                         sizeof(set), 0);
            if (kp) {
                set.__val[0] = *(volatile uint64 *)kp;
                set_loaded = 1;
            }
        }
        if (!set_loaded &&
            copyin(p->pagetable, (char *)&set, set_addr, sizeof(set)) < 0) {
            return -EFAULT;
        }
    }

    if (oldset_addr) oldset.__val[0] = p->sig_blocked.__val[0];
    if (set_addr) {
        switch (how) {
            case SIG_BLOCK:
                p->sig_blocked.__val[0] |= set.__val[0];
                break;
            case SIG_UNBLOCK:
                p->sig_blocked.__val[0] &= ~set.__val[0];
                break;
            case SIG_SETMASK:
                p->sig_blocked.__val[0] = set.__val[0];
                break;
            default:
                return -EINVAL;
        }
        p->sig_blocked.__val[0] &=
            ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    }

    if (oldset_addr) {
        if (oldkp) {
            *(volatile uint64 *)oldkp = oldset.__val[0];
            return 0;
        }
        if ((oldset_addr & 7) == 0) {
            void *kp = sig_quick_userptr(p->pagetable, oldset_addr,
                                         sizeof(oldset), 1);
            if (kp) {
                *(volatile uint64 *)kp = oldset.__val[0];
                return 0;
            }
        }
        if (copyout(p->pagetable, oldset_addr, (char *)&oldset,
                    sizeof(oldset)) < 0) {
            return -EFAULT;
        }
    }

    return 0;
}

uint64 sys_rt_sigprocmask(void) {
    struct proc *p = myproc();
    struct trapframe *tf = p->trapframe;
    int how = (int)tf->a0;
    uint64 set_addr = tf->a1;
    uint64 oldset_addr = tf->a2;

    if (tf->a3 != sizeof(sigset_t)) {
        return -EINVAL;
    }

    /*
     * Resident aligned-mask fast path.  Covers set-only (glibc pthread_create
     * mask toggles pass oldset=NULL), query-only, and separate-page set+old.
     * Any unusual layout falls through to the unchanged slow helper.
     */
    if (((set_addr | oldset_addr) & 7) == 0) {
        void *skp = 0, *okp = 0;
        if (set_addr) {
            if ((unsigned)how > SIG_SETMASK)
                return (uint64)sig_procmask_slow(p, how, set_addr, oldset_addr);
            skp = sig_quick_userptr(p->pagetable, set_addr, sizeof(sigset_t), 0);
            if (!skp)
                return (uint64)sig_procmask_slow(p, how, set_addr, oldset_addr);
        }
        if (oldset_addr) {
            okp = sig_quick_userptr(p->pagetable, oldset_addr, sizeof(sigset_t), 1);
            if (!okp)
                return (uint64)sig_procmask_slow(p, how, set_addr, oldset_addr);
        }
        uint64 oldv = p->sig_blocked.__val[0];
        if (set_addr) {
            uint64 setv = *(volatile uint64 *)skp;
            uint64 nv;
            if (how == SIG_BLOCK)
                nv = oldv | setv;
            else if (how == SIG_UNBLOCK)
                nv = oldv & ~setv;
            else
                nv = setv;
            nv &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
            p->sig_blocked.__val[0] = nv;
        }
        if (oldset_addr)
            *(volatile uint64 *)okp = oldv;
        return 0;
    }

    return (uint64)sig_procmask_slow(p, how, set_addr, oldset_addr);
}

uint64 sys_sigaltstack(void) {
    uint64 ss_addr, oss_addr;
    struct proc *p = myproc();
    argaddr(0, &ss_addr);
    argaddr(1, &oss_addr);

    if (ss_addr != 0) {
        /* asm-generic stack_t on riscv64/loongarch64: sp(8) flags(4)
         * pad(4) size(8) = 24 bytes. */
        char st[24];
        if (copyin(p->pagetable, st, ss_addr, sizeof(st)) < 0) return -EFAULT;
        int flags = *(int *)(st + 8);
        uint64 size = *(uint64 *)(st + 16);
        if (flags & ~2 /* ~SS_DISABLE */) return -EINVAL;
        if (!(flags & 2) && size < 2048 /* MINSIGSTKSZ */) return -ENOMEM;
    }
    if (oss_addr != 0) {
        char st[24];
        memset(st, 0, sizeof(st));
        *(int *)(st + 8) = 2; /* SS_DISABLE: nothing was ever installed */
        if (copyout(p->pagetable, oss_addr, st, sizeof(st)) < 0) return -EFAULT;
    }
    return 0;
}

uint64 sys_rt_sigsuspend(void) {
    uint64 set_addr, size;
    sigset_t set, old;
    struct proc *p = myproc();

    argaddr(0, &set_addr);
    argaddr(1, &size);

    if (size != sizeof(sigset_t)) return -EINVAL;
    if (set_addr == 0) return -EFAULT;
    if (copyin(p->pagetable, (char *)&set, set_addr, sizeof(set)) < 0) return -EFAULT;
    set.__val[0] &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    old = p->sig_blocked;
    p->sig_blocked = set;

    while (!p->killed && !signal_pending(p)) {
        acquire(&tickslock);
        if (!p->killed && !signal_pending(p))
            sleep(&ticks, &tickslock);
        release(&tickslock);
    }

    if (p->killed) {
        p->sig_blocked = old;
        return -EINTR;
    }

    /* Leave the temporary mask installed so the trap-return sig_deliver()
     * can run the handler; it will restore `old` on sigreturn. */
    p->sig_suspend_mask = old;
    p->sig_suspend_restore = 1;
    proc_fast_sync(p);
    return -EINTR;
}

// rt_sigtimedwait系统调用
/* Fill the 128-byte generic siginfo_t.  musl's sigwait()/sigtimedwait()
 * obtains the signal number from siginfo_t.si_signo instead of the raw
 * syscall return, so leaving the buffer untouched makes sigwait() report
 * success with signal 0 (LTP sigwait01). */
static void sig_fill_info(struct proc *p, uint64 info_ptr, int sig, int code) {
    if (info_ptr == 0) return;
    char si[128];
    memset(si, 0, sizeof(si));
    *(int *)(si + 0) = sig;    /* si_signo */
    *(int *)(si + 8) = code;   /* si_code */
    copyout(p->pagetable, info_ptr, si, sizeof(si));
}

uint64 sys_rt_sigtimedwait(void) {
    uint64 set_ptr, info_ptr, ts_ptr;
    sigset_t set;
    struct timespec ts;
    struct proc *p = myproc();
    extern struct proc proc[NPROC];

    argaddr(0, &set_ptr);
    argaddr(1, &info_ptr);
    argaddr(2, &ts_ptr);

    if (set_ptr == 0) return -EINVAL;
    if (copyin(p->pagetable, (char *)&set, set_ptr, sizeof(sigset_t)) < 0)
        return -EFAULT;
    if (ts_ptr != 0 && copyin(p->pagetable, (char *)&ts, ts_ptr, sizeof(ts)) < 0)
        return -EFAULT;

    uint64 timeout_ticks = 0;
    if (ts_ptr != 0) {
        /*
         * 不能写死 100 Hz：RV timebase 是 10 MHz/100000 cycles，
         * LA stable timer 是 100 MHz/0x1000000 cycles，两者 tick 频率不同。
         * 统一交给 timespec_to_ticks() 按平台换算。
         */
        timeout_ticks = timespec_to_ticks(ts.tv_sec, ts.tv_nsec);
    }

    for (;;) {
        // Check for zombie children (bypasses SIGCHLD delivery entirely)
        {
            int _cur = 0, _sl;
            while ((_sl = proc_active_next(&_cur)) >= 0) {
                struct proc *cp = &proc[_sl];
                if (cp->state == ZOMBIE && cp->parent == p
                    && sig_ismember(&set, SIGCHLD)) {
                    sig_fill_info(p, info_ptr, SIGCHLD, 1 /* CLD_EXITED */);
                    return SIGCHLD;
                }
            }
        }

        // Check pending signals
        for (int sig = 1; sig <= MAX_SIGNALS; sig++) {
            if ((p->sig_pending & (1ULL << (sig - 1)))
                && sig_ismember(&set, sig)) {
                p->sig_pending &= ~(1ULL << (sig - 1));
                proc_fast_sync(p);
                sig_fill_info(p, info_ptr, sig, 0 /* SI_USER */);
                return sig;
            }
        }

        if (ts_ptr != 0 && timeout_ticks == 0)
            return -EAGAIN;
        if (p->killed)
            return -EINTR;

        // Sleep one tick (~0.1s), re-checking zombies before each sleep
        acquire(&tickslock);
        uint64 start = ticks;
        while (ticks == start && !p->killed) {
            // Re-check zombies before sleeping
            {
                int _cur = 0, _sl;
                while ((_sl = proc_active_next(&_cur)) >= 0) {
                    struct proc *cp = &proc[_sl];
                    if (cp->state == ZOMBIE && cp->parent == p
                        && sig_ismember(&set, SIGCHLD)) {
                        release(&tickslock);
                        sig_fill_info(p, info_ptr, SIGCHLD, 1 /* CLD_EXITED */);
                        return SIGCHLD;
                    }
                }
            }
            if (p->killed) { release(&tickslock); return -EINTR; }
            sleep(&ticks, &tickslock);
        }
        release(&tickslock);
        if (ts_ptr != 0) timeout_ticks--;
    }
}

// rt_sigreturn系统调用
uint64 sys_rt_sigreturn(void) {
    struct proc *p = myproc();
    sig_restore_context(p);
    /* Return the restored user a0 so syscall()'s unconditional store keeps
     * the interrupted context intact (Linux ignores rt_sigreturn's own
     * return value).  When the frame could not be restored the killed task
     * exits before returning to user mode; a0 is then unchanged. */
    return p->trapframe->a0;
}

// kill系统调用
uint64 sys_kills(void) {
    struct proc *p = myproc();
    struct trapframe *tf = p->trapframe;
    int pid = (int)tf->a0;
    int sig = (int)tf->a1;

    return send_signal(pid, sig);
}

// tkill系统调用
uint64 sys_tkill(void) {
    int tid, sig;

    argint(0, &tid);
    argint(1, &sig);

    /* Linux do_tkill(): a negative thread id is an invalid argument. */
    if (tid < 0)
        return -EINVAL;
    return send_signal_thread(tid, sig);
}

// tgkill系统调用
uint64 sys_tgkill(void) {
    int tgid, tid, sig;

    argint(0, &tgid);
    argint(1, &tid);
    argint(2, &sig);

    /* Linux tgkill(): EINVAL for negative tgid or tid (man 2 tgkill). */
    if (tgid < 0 || tid < 0)
        return -EINVAL;

    struct proc *target = proc_lookup_id(tid, 1); /* p->lock held */
    if (!target) return -ESRCH;
    if (target->tgid != tgid) {
        release(&target->lock);
        return -ESRCH;
    }
    release(&target->lock);
    return send_signal_tid(tid, sig);
}