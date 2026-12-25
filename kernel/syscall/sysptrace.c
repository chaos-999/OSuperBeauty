/*
 * ptrace(2) - the subset of the Linux ptrace ABI needed by the LTP ptrace
 * cases and by a normal PTRACE_TRACEME-style tracer:
 *
 *   TRACEME, PEEKTEXT/PEEKDATA/PEEKUSER, POKETEXT/POKEDATA/POKEUSER,
 *   CONT, KILL, DETACH, GETSIGINFO, SETSIGINFO.
 *
 * Only the single-tracer parent/child model is supported: the tracee must be
 * a live child of the caller and must have called PTRACE_TRACEME.  A traced
 * task:
 *   - stops for every signal that is about to be delivered (Linux
 *     signal-delivery-stop, SIGKILL excepted) - kernel/trap/signal.c,
 *   - stops with SIGTRAP right after a successful execve() - all before the
 *     new image runs - kernel/proc/exec.c,
 *   - has those stops reported by wait4() even without WUNTRACED, and is
 *     resumed only by PTRACE_CONT/PTRACE_DETACH (SIGCONT does not resume a
 *     ptrace stop) - kernel/proc/proc.c.
 *
 * PEEK/POKE use copyin/copyout on the tracee's page table; an unmapped or
 * unaligned address returns EIO as on Linux.  GETREGS/SETREGS are not
 * implemented for riscv/loongarch (Linux needs PTRACE_GETREGSET there) and
 * return EIO, which is what the LTP invalid-address checks expect.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "errno.h"
#include "signal.h"

extern struct proc proc[NPROC];

#define PTRACE_TRACEME    0
#define PTRACE_PEEKTEXT   1
#define PTRACE_PEEKDATA   2
#define PTRACE_PEEKUSER   3
#define PTRACE_POKETEXT   4
#define PTRACE_POKEDATA   5
#define PTRACE_POKEUSER   6
#define PTRACE_CONT       7
#define PTRACE_KILL       8
#define PTRACE_DETACH     17
#define PTRACE_GETSIGINFO 0x4202
#define PTRACE_SETSIGINFO 0x4203

/*
 * Linux exposes the saved user register block through PEEKUSER/POKEUSER.
 * Both riscv64 and loongarch64 have 32 general registers, i.e. a 256-byte
 * user area; offsets past it are EIO (ptrace06 relies on this).
 */
#define PTRACE_USER_REGS  32
#define PTRACE_USER_BYTES (PTRACE_USER_REGS * 8)

/* Find a traced child of the caller.  Returns with no lock held. */
static struct proc *ptrace_child(int pid, struct proc *self) {
    struct proc *pp;
    if (pid <= 0) return 0;
    for (pp = proc; pp < &proc[NPROC]; pp++) {
        int match = 0;
        acquire(&pp->lock);
        if (pp->state != UNUSED && pp->pid == pid && pp->parent == self &&
            pp->ptraced)
            match = 1;
        release(&pp->lock);
        if (match) return pp;
    }
    return 0;
}

#ifdef RISCV
/* Address of the saved register at byte offset off, or 0 if off is not a
 * whole register.  Linux riscv64 user_regs_struct order: pc, ra, sp, gp,
 * tp, t0-t2, s0-s1, a0-a7, s2-s11, t3-t6. */
static uint64 *ptrace_user_reg(struct proc *t, uint64 off) {
    if (off % 8) return 0;
    switch (off / 8) {
        case 0:  return &t->trapframe->epc;
        case 1:  return &t->trapframe->ra;
        case 2:  return &t->trapframe->sp;
        case 3:  return &t->trapframe->gp;
        case 4:  return &t->trapframe->tp;
        case 5:  return &t->trapframe->t0;
        case 6:  return &t->trapframe->t1;
        case 7:  return &t->trapframe->t2;
        case 8:  return &t->trapframe->s0;
        case 9:  return &t->trapframe->s1;
        case 10: return &t->trapframe->a0;
        case 11: return &t->trapframe->a1;
        case 12: return &t->trapframe->a2;
        case 13: return &t->trapframe->a3;
        case 14: return &t->trapframe->a4;
        case 15: return &t->trapframe->a5;
        case 16: return &t->trapframe->a6;
        case 17: return &t->trapframe->a7;
        case 18: return &t->trapframe->s2;
        case 19: return &t->trapframe->s3;
        case 20: return &t->trapframe->s4;
        case 21: return &t->trapframe->s5;
        case 22: return &t->trapframe->s6;
        case 23: return &t->trapframe->s7;
        case 24: return &t->trapframe->s8;
        case 25: return &t->trapframe->s9;
        case 26: return &t->trapframe->s10;
        case 27: return &t->trapframe->s11;
        case 28: return &t->trapframe->t3;
        case 29: return &t->trapframe->t4;
        case 30: return &t->trapframe->t5;
        case 31: return &t->trapframe->t6;
    }
    return 0;
}
#elif defined(LOONGARCH)
/* Linux loongarch64 user_regs_struct order: r0..r31 with r0==0, r1 ra,
 * r2 tp, r3 sp, r4-r11 a0-a7, r12-r20 t0-t8, r21 reserved, r22 fp,
 * r23-r31 s0-s8. */
static uint64 *ptrace_user_reg(struct proc *t, uint64 off) {
    static uint64 zero;
    if (off % 8) return 0;
    switch (off / 8) {
        case 0:  zero = 0; return &zero;
        case 1:  return &t->trapframe->ra;
        case 2:  return &t->trapframe->tp;
        case 3:  return &t->trapframe->sp;
        case 4:  return &t->trapframe->a0;
        case 5:  return &t->trapframe->a1;
        case 6:  return &t->trapframe->a2;
        case 7:  return &t->trapframe->a3;
        case 8:  return &t->trapframe->a4;
        case 9:  return &t->trapframe->a5;
        case 10: return &t->trapframe->a6;
        case 11: return &t->trapframe->a7;
        case 12: return &t->trapframe->t0;
        case 13: return &t->trapframe->t1;
        case 14: return &t->trapframe->t2;
        case 15: return &t->trapframe->t3;
        case 16: return &t->trapframe->t4;
        case 17: return &t->trapframe->t5;
        case 18: return &t->trapframe->t6;
        case 19: return &t->trapframe->t7;
        case 20: return &t->trapframe->t8;
        case 22: return &t->trapframe->fp;
        case 23: return &t->trapframe->s0;
        case 24: return &t->trapframe->s1;
        case 25: return &t->trapframe->s2;
        case 26: return &t->trapframe->s3;
        case 27: return &t->trapframe->s4;
        case 28: return &t->trapframe->s5;
        case 29: return &t->trapframe->s6;
        case 30: return &t->trapframe->s7;
        case 31: return &t->trapframe->s8;
    }
    return 0;
}
#endif

/* Read one word of the tracee's memory.  0 on success, -1 on fault. */
static int ptrace_rword(struct proc *t, uint64 addr, uint64 *out) {
    return copyin(t->pagetable, (char *)out, addr, sizeof(*out));
}

static int ptrace_wword(struct proc *t, uint64 addr, uint64 val) {
    return copyout(t->pagetable, addr, (char *)&val, sizeof(val));
}

/*
 * Resume a stopped tracee.  data is an optional signal to inject (Linux
 * PTRACE_CONT semantics); detach also clears the traced state.  The tracee
 * sleeps in proc_ptrace_stop(); clearing ptrace_stopped and making it
 * RUNNABLE is enough to let it return from the stop.
 */
static int ptrace_resume(struct proc *t, uint64 data, int detach) {
    int sig = (int)data;

    acquire(&t->lock);
    if (t->state != STOPPED || !t->ptrace_stopped) {
        release(&t->lock);
        return -ESRCH;
    }
    if (sig > 0 && sig <= MAX_SIGNALS) {
        t->sig_pending |= (1ULL << (sig - 1));
        proc_fast_sync(t);
        if (sig == SIGKILL) {
            t->killed = 1;
            proc_fast_sync(t);
            t->exit_signal = SIGKILL;
        }
    }
    t->ptrace_stopped = 0;
    t->stop_signal = 0;
    t->stop_reported = 0;
    if (detach) { t->ptraced = 0; proc_fast_sync(t); }
    proc_set_runnable(t);
    release(&t->lock);
    return 0;
}

/* 128-byte Linux siginfo_t for the current stop. */
static void ptrace_fill_siginfo(char *si, struct proc *t) {
    memset(si, 0, 128);
    *(int *)(si + 0) = t->stop_signal ? t->stop_signal : SIGTRAP;
    *(int *)(si + 4) = 0;
    *(int *)(si + 8) = 0;      /* SI_USER */
    *(int *)(si + 16) = t->pid;
    *(int *)(si + 20) = t->uid;
    *(int *)(si + 24) = 0;
}

uint64 sys_ptrace(void) {
    int request, pid;
    uint64 addr, data;
    struct proc *self = myproc();

    argint(0, &request);
    argint(1, &pid);
    argaddr(2, &addr);
    argaddr(3, &data);

    if (request == PTRACE_TRACEME) {
        acquire(&self->lock);
        if (self->ptraced) {
            release(&self->lock);
            return -EPERM;
        }
        self->ptraced = 1;
        proc_fast_sync(self);
        release(&self->lock);
        return 0;
    }

    struct proc *t = ptrace_child(pid, self);
    if (!t) return -ESRCH;

    switch (request) {
        case PTRACE_PEEKTEXT:
        case PTRACE_PEEKDATA: {
            uint64 val;
            if (ptrace_rword(t, addr, &val) < 0) return -EIO;
            return val;
        }
        case PTRACE_PEEKUSER: {
            /* Reject offsets beyond the 256-byte user area, including the
             * negative ones (they become huge unsigned values). */
            if (addr >= PTRACE_USER_BYTES || addr + 8 > PTRACE_USER_BYTES)
                return -EIO;
            uint64 *rp = ptrace_user_reg(t, addr);
            if (!rp) return -EIO;
            return *rp;
        }
        case PTRACE_POKETEXT:
        case PTRACE_POKEDATA:
            if (ptrace_wword(t, addr, data) < 0) return -EIO;
            return 0;
        case PTRACE_POKEUSER: {
            if (addr >= PTRACE_USER_BYTES || addr + 8 > PTRACE_USER_BYTES)
                return -EIO;
            uint64 *rp = ptrace_user_reg(t, addr);
            if (!rp) return -EIO;
            *rp = data;
            return 0;
        }
        case PTRACE_CONT:
            return ptrace_resume(t, data, 0);
        case PTRACE_DETACH:
            return ptrace_resume(t, data, 1);
        case PTRACE_KILL:
            acquire(&t->lock);
            t->killed = 1;
            proc_fast_sync(t);
            t->exit_signal = SIGKILL;
            t->ptrace_stopped = 0;
            if (t->state == STOPPED || t->state == SLEEPING)
                proc_set_runnable(t);
            release(&t->lock);
            return 0;
        case PTRACE_GETSIGINFO: {
            if (!t->ptrace_stopped) return -ESRCH;
            char si[128];
            ptrace_fill_siginfo(si, t);
            if (copyout(self->pagetable, data, si, sizeof(si)) < 0)
                return -EFAULT;
            return 0;
        }
        case PTRACE_SETSIGINFO: {
            if (!t->ptrace_stopped) return -ESRCH;
            char si[128];
            if (copyin(self->pagetable, si, data, sizeof(si)) < 0)
                return -EFAULT;
            return 0;
        }
    }
    /* GETREGS/SETREGS and unimplemented requests: EIO, as Linux does for a
     * request the arch cannot service. */
    return -EIO;
}
