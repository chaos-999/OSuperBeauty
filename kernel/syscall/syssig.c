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

// rt_sigaction系统调用
uint64 sys_rt_sigaction(void) {
    int signum;
    uint64 act_addr, oldact_addr;

    argint(0, &signum);
    argaddr(1, &act_addr);
    argaddr(2, &oldact_addr);
    int sigsetsize;
    argint(3, &sigsetsize);
    if (sigsetsize != 8) {
        return -EINVAL;
    }

    struct sigaction act, oldact;
    struct proc *p = myproc();

    // 复制用户空间的sigaction结构
    if (act_addr) {
        if (copyin(p->pagetable, (char *)&act, act_addr, sizeof(act)) < 0) {
            return -EFAULT;
        }
    }

    // 注册信号处理器
    if (sig_register(signum, act_addr ? &act : NULL, oldact_addr ? &oldact : NULL) < 0) {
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

// rt_sigprocmask系统调用
uint64 sys_rt_sigprocmask(void) {
    int how;
    uint64 set_addr, oldset_addr;
    uint64 sigsetsize;

    argint(0, &how);
    argaddr(1, &set_addr);
    argaddr(2, &oldset_addr);
    argaddr(3, &sigsetsize);

    // 检查sigset大小
    if (sigsetsize != sizeof(sigset_t)) {
        return -EINVAL;
    }

    sigset_t set, oldset;
    struct proc *p = myproc();

    // 复制用户空间的sigset
    if (set_addr) {
        if (copyin(p->pagetable, (char *)&set, set_addr, sizeof(set)) < 0) {
            return -EFAULT;
        }
    }

    // 修改信号屏蔽字
    if (sig_mask_change(how, set_addr ? &set : NULL, oldset_addr ? &oldset : NULL) < 0) {
        return -EINVAL;
    }

    // 返回旧的sigset
    if (oldset_addr) {
        if (copyout(p->pagetable, oldset_addr, (char *)&oldset, sizeof(oldset)) < 0) {
            return -EFAULT;
        }
    }

    return 0;
}

// rt_sigsuspend(mask, sigsetsize): atomically install mask and sleep until a
// deliverable signal arrives.  Always returns -EINTR; the pending signal is
// delivered on the trap-return path with the temporary mask in effect, and
// sig_deliver() rewrites the saved context so rt_sigreturn restores the
// caller's original mask (POSIX semantics).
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
    return -EINTR;
}

// rt_sigtimedwait系统调用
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
        for (struct proc *cp = proc; cp < &proc[NPROC]; cp++) {
            if (cp->state == ZOMBIE && cp->parent == p
                && sig_ismember(&set, SIGCHLD))
                return SIGCHLD;
        }

        // Check pending signals
        for (int sig = 1; sig <= MAX_SIGNALS; sig++) {
            if ((p->sig_pending & (1ULL << (sig - 1)))
                && sig_ismember(&set, sig)) {
                p->sig_pending &= ~(1ULL << (sig - 1));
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
            for (struct proc *cp = proc; cp < &proc[NPROC]; cp++) {
                if (cp->state == ZOMBIE && cp->parent == p
                    && sig_ismember(&set, SIGCHLD)) {
                    release(&tickslock);
                    return SIGCHLD;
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
    sig_restore_context();
    return 0;
}

// kill系统调用
uint64 sys_kills(void) {
    int pid, sig;

    argint(0, &pid);
    argint(1, &sig);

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

    struct proc *target = 0;
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
        acquire(&p->lock);
        if (p->state != UNUSED && p->tid == tid) {
            if (p->tgid != tgid) {
                release(&p->lock);
                return -ESRCH;
            }
            target = p;
            release(&p->lock);
            break;
        }
        release(&p->lock);
    }
    if (!target) return -ESRCH;
    return send_signal_tid(tid, sig);
}