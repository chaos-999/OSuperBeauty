/*
 * Minimal Linux-compatible SysV semaphore sets.
 *
 * Enough of semget(2)/semctl(2)/semop(2)/semtimedop(2) for the LTP
 * semget02, semctl01/05/07, semop02/03 cases, plus the common operations
 * iozone/other userland expects.  SEM_UNDO is accepted in sem_flg but not
 * applied on process exit yet.
 */
#include "types.h"
#include "platform.h"
#include "defs.h"
#include <lock/lock.h>
#include <proc/proc.h>
#include "time.h"
#include "errno.h"

#define SEM_MAX_SETS   128
#define SEM_MAX_NSEMS  64
#define SEMVMX         32767
#define SEMMSL         32000
#define SEMMNI         32000
#define SEMOPM         128

#define SEM_IPC_CREAT  01000
#define SEM_IPC_EXCL   02000
#define SEM_IPC_NOWAIT 04000
#define SEM_RD         0400
#define SEM_ALT        0200
#define SEM_UNDO_      0x1000

#define SEM_IPC_RMID   0
#define SEM_IPC_SET    1
#define SEM_IPC_STAT   2
#define SEM_IPC_INFO   3
#define SEM_GETPID     11
#define SEM_GETVAL     12
#define SEM_GETALL     13
#define SEM_GETNCNT    14
#define SEM_GETZCNT    15
#define SEM_SETVAL     16
#define SEM_SETALL     17
#define SEM_STAT       18
#define SEM_INFO       19
#define SEM_STAT_ANY   20

struct semslot {
    unsigned short val;
    unsigned short ncnt;
    unsigned short zcnt;
    int pid;
};

struct semset {
    int used;
    int removed;
    int key;
    int id;
    int nsems;
    unsigned int mode;
    int uid, gid, cuid, cgid;
    uint64 otime, ctime;
    int waiters;
    struct semslot slot[SEM_MAX_NSEMS];
};

static struct semset semsets[SEM_MAX_SETS];
static int next_semid = 1;
static struct spinlock semlock;
static int sem_inited;

void sysvsem_init(void) {
    if (sem_inited) return;
    sem_inited = 1;
    initlock(&semlock, "sysvsem");
}

static struct semset *sem_by_id(int id) {
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (semsets[i].used && !semsets[i].removed && semsets[i].id == id)
            return &semsets[i];
    return 0;
}

static struct semset *sem_by_key(int key) {
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (semsets[i].used && !semsets[i].removed && semsets[i].key == key)
            return &semsets[i];
    return 0;
}

/* Linux ipcperms(): SEM_RD -> read bit, SEM_ALT -> write bit. */
static int sem_perms(struct semset *s, int flag) {
    struct proc *p = myproc();
    int req = (flag >> 6) & 3;
    int granted;

    if (req == 0) return 0;
    if (p->euid == 0) return 0;
    if (p->euid == s->uid)
        granted = (s->mode >> 6) & req;
    else if (p->egid == s->gid)
        granted = (s->mode >> 3) & req;
    else
        granted = s->mode & req;
    return granted == req ? 0 : -EACCES;
}

static void put32(char *b, int off, unsigned int v) {
    memcpy(b + off, &v, 4);
}
static void put64(char *b, int off, uint64 v) {
    memcpy(b + off, &v, 8);
}

/* Linux asm-generic struct semid64_ds layout (88 bytes), matching the
 * riscv64/loongarch64 musl headers used to build LTP. */
#define SEM_DS_SIZE 88
static void sem_fill_ds(struct semset *s, char *b) {
    memset(b, 0, SEM_DS_SIZE);
    put32(b, 0, (unsigned int)s->key);
    put32(b, 4, (unsigned int)s->uid);
    put32(b, 8, (unsigned int)s->gid);
    put32(b, 12, (unsigned int)s->cuid);
    put32(b, 16, (unsigned int)s->cgid);
    put32(b, 20, s->mode);
    put32(b, 24, (unsigned int)s->id);
    put64(b, 48, s->otime);
    put64(b, 56, s->ctime);
    b[64] = (char)(s->nsems & 0xff);
    b[65] = (char)((s->nsems >> 8) & 0xff);
}

static void sem_fill_info(char *b) {
    int n = 0;
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (semsets[i].used && !semsets[i].removed) n++;
    memset(b, 0, 40);
    put32(b, 0, 0);              /* semmap */
    put32(b, 4, SEMMNI);         /* semmni */
    put32(b, 8, SEMMNI * SEMMSL);/* semmns */
    put32(b, 12, 0);             /* semmnu */
    put32(b, 16, SEMMSL);        /* semmsl */
    put32(b, 20, SEMOPM);        /* semopm */
    put32(b, 24, 0);             /* semume */
    put32(b, 28, n);             /* semusz: sets in use */
    put32(b, 32, SEMVMX);        /* semvmx */
    put32(b, 36, SEMVMX);        /* semaem */
}

uint64 sys_semget(void) {
    int key, nsems, flags;
    argint(0, &key);
    argint(1, &nsems);
    argint(2, &flags);

    if (nsems < 0 || nsems > SEMMSL) return -EINVAL;
    if (nsems > SEM_MAX_NSEMS) return -EINVAL;

    sysvsem_init();
    acquire(&semlock);

    if (key != 0) {  /* IPC_PRIVATE == 0 always creates */
        struct semset *s = sem_by_key(key);
        if (s) {
            int ret;
            if (nsems > s->nsems) { release(&semlock); return -EINVAL; }
            if ((flags & SEM_IPC_CREAT) && (flags & SEM_IPC_EXCL)) {
                release(&semlock);
                return -EEXIST;
            }
            ret = sem_perms(s, flags);
            if (ret < 0) { release(&semlock); return ret; }
            ret = s->id;
            release(&semlock);
            return ret;
        }
        if (!(flags & SEM_IPC_CREAT)) {
            release(&semlock);
            return -ENOENT;
        }
    }

    struct semset *s = 0;
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (!semsets[i].used) { s = &semsets[i]; break; }
    if (!s) { release(&semlock); return -ENOSPC; }

    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->key = key;
    s->id = next_semid++;
    s->nsems = nsems;
    s->mode = (unsigned int)(flags & 0777);
    s->uid = s->cuid = myproc()->euid;
    s->gid = s->cgid = myproc()->egid;
    s->ctime = ticks;
    int id = s->id;
    release(&semlock);
    return id;
}

static int sem_bad_semnum(struct semset *s, int num) {
    return num < 0 || num >= s->nsems;
}

/* IPC_SET/IPC_RMID only need ownership (CAP_IPC_OWNER), not mode bits. */
static int sem_owner(struct semset *s) {
    struct proc *p = myproc();
    if (p->euid == 0 || p->euid == s->uid) return 0;
    return -EPERM;
}

uint64 sys_semctl(void) {
    int id, num, cmd, val = 0;
    uint64 arg = 0;

    argint(0, &id);
    argint(1, &num);
    argint(2, &cmd);
    argint(3, &val);
    argaddr(3, &arg);
    cmd &= 0xff;

    sysvsem_init();
    acquire(&semlock);

    /* Linux SEM_STAT/SEM_STAT_ANY take an internal set index in the
     * "semid" argument and return the real id (semnum is unused). */
    if (cmd == SEM_STAT || cmd == SEM_STAT_ANY) {
        char b[SEM_DS_SIZE];
        if (id < 0 || id >= SEM_MAX_SETS || !semsets[id].used ||
            semsets[id].removed) {
            release(&semlock);
            return -EINVAL;
        }
        struct semset *ss = &semsets[id];
        int ret = sem_perms(ss, SEM_RD);
        if (ret < 0) { release(&semlock); return ret; }
        sem_fill_ds(ss, b);
        int rid = ss->id;
        release(&semlock);
        if (copyout(myproc()->pagetable, arg, b, sizeof(b)) < 0) return -EFAULT;
        return rid;
    }

    struct semset *s = sem_by_id(id);
    if (!s) { release(&semlock); return -EINVAL; }

    if (cmd == SEM_IPC_RMID) {
        int ret = sem_owner(s);
        if (ret < 0) { release(&semlock); return ret; }
        s->removed = 1;
        wakeup(s);
        if (s->waiters == 0) s->used = 0;
        release(&semlock);
        return 0;
    }

    switch (cmd) {
    case SEM_IPC_STAT: {
        char b[SEM_DS_SIZE];
        int ret = sem_perms(s, SEM_RD);
        if (ret < 0) { release(&semlock); return ret; }
        sem_fill_ds(s, b);
        release(&semlock);
        if (copyout(myproc()->pagetable, arg, b, sizeof(b)) < 0) return -EFAULT;
        return 0;
    }

    case SEM_IPC_SET: {
        char b[SEM_DS_SIZE];
        int ret = sem_owner(s);
        if (ret < 0) { release(&semlock); return ret; }
        release(&semlock);
        if (copyin(myproc()->pagetable, b, arg, sizeof(b)) < 0) return -EFAULT;
        uint32 mode;
        memcpy(&mode, b + 20, 4);
        acquire(&semlock);
        s = sem_by_id(id);
        if (!s) { release(&semlock); return -EINVAL; }
        s->mode = mode & 0777;
        s->ctime = ticks;
        release(&semlock);
        return 0;
    }

    case SEM_IPC_INFO:
    case SEM_INFO: {
        char b[40];
        int idx = 0;
        sem_fill_info(b);
        for (int i = SEM_MAX_SETS - 1; i >= 0; i--)
            if (semsets[i].used && !semsets[i].removed) { idx = i; break; }
        release(&semlock);
        if (copyout(myproc()->pagetable, arg, b, sizeof(b)) < 0) return -EFAULT;
        return cmd == SEM_IPC_INFO ? idx : 0;
    }

    case SEM_GETVAL:
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        val = s->slot[num].val;
        release(&semlock);
        return val;

    case SEM_SETVAL:
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        if (val < 0 || val > SEMVMX) { release(&semlock); return -ERANGE; }
        s->slot[num].val = (unsigned short)val;
        s->slot[num].pid = myproc()->tgid;
        s->ctime = ticks;
        wakeup(s);
        release(&semlock);
        return 0;

    case SEM_GETALL: {
        unsigned short vals[SEM_MAX_NSEMS];
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        for (int i = 0; i < s->nsems; i++) vals[i] = s->slot[i].val;
        int n = s->nsems;
        release(&semlock);
        if (copyout(myproc()->pagetable, arg, (char *)vals,
                    (uint64)n * sizeof(unsigned short)) < 0) return -EFAULT;
        return 0;
    }

    case SEM_SETALL: {
        unsigned short vals[SEM_MAX_NSEMS];
        int n = s->nsems;
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        release(&semlock);
        if (copyin(myproc()->pagetable, (char *)vals, arg,
                   (uint64)n * sizeof(unsigned short)) < 0) return -EFAULT;
        for (int i = 0; i < n; i++)
            if (vals[i] > SEMVMX) return -ERANGE;
        acquire(&semlock);
        s = sem_by_id(id);
        if (!s) { release(&semlock); return -EINVAL; }
        for (int i = 0; i < n; i++) {
            s->slot[i].val = vals[i];
            s->slot[i].pid = myproc()->tgid;
        }
        s->ctime = ticks;
        wakeup(s);
        release(&semlock);
        return 0;
    }

    case SEM_GETPID:
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        val = s->slot[num].pid;
        release(&semlock);
        return val;

    case SEM_GETNCNT:
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        val = s->slot[num].ncnt;
        release(&semlock);
        return val;

    case SEM_GETZCNT:
        if (sem_bad_semnum(s, num)) { release(&semlock); return -EINVAL; }
        val = s->slot[num].zcnt;
        release(&semlock);
        return val;

    default:
        release(&semlock);
        return -EINVAL;
    }
}

struct sem_sop {
    unsigned short num;
    short op;
    short flg;
};

/* Pids currently blocked inside semop().  The synthetic /proc/<pid>/stat
 * reports 'S' for them even when the scheduler has them RUNNABLE between
 * timer ticks; LTP's TST_PROCESS_STATE_WAIT relies on that to synchronize
 * with the children that block in semop. */
static volatile int sem_wait_pids[64];

void sem_wait_mark(int pid, int on) {
    if (on) {
        for (int i = 0; i < 64; i++)
            if (sem_wait_pids[i] == 0) { sem_wait_pids[i] = pid; return; }
    } else {
        for (int i = 0; i < 64; i++)
            if (sem_wait_pids[i] == pid) sem_wait_pids[i] = 0;
    }
}

int sysvsem_is_waiting(int pid) {
    for (int i = 0; i < 64; i++)
        if (sem_wait_pids[i] == pid) return 1;
    return 0;
}

static int semop_cond(struct semset *s, struct sem_sop *op) {
    struct semslot *sl;
    if (op->num >= s->nsems) return 0;
    sl = &s->slot[op->num];
    if (op->op > 0) return 1;
    if (op->op == 0) return sl->val == 0;
    return sl->val >= (unsigned int)(-op->op);
}

static uint64 semop_common(int timed) {
    int id, nsops;
    uint64 sops_addr = 0, to_addr = 0;
    struct proc *p = myproc();

    argint(0, &id);
    argaddr(1, &sops_addr);
    argint(2, &nsops);
    if (timed) argaddr(3, &to_addr);

    if (nsops < 1) return -EINVAL;
    if (nsops > SEMOPM) return -E2BIG;

    struct sem_sop *ops = (struct sem_sop *)kalloc();
    if (!ops) return -ENOMEM;
    if (copyin(p->pagetable, (char *)ops, sops_addr,
               (uint64)nsops * sizeof(struct sem_sop)) < 0) {
        kfree(ops);
        return -EFAULT;
    }

    uint64 deadline = 0;
    int have_timeout = 0;
    if (timed && to_addr != 0) {
        /* glibc implements semop() as semtimedop(..., NULL timeout); a NULL
         * timeout means block indefinitely, not EFAULT. */
        struct timespec ts;
        if (copyin(p->pagetable, (char *)&ts, to_addr, sizeof(ts)) < 0) {
            kfree(ops);
            return -EFAULT;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
            kfree(ops);
            return -EINVAL;
        }
        uint64 n = timespec_to_ticks(ts.tv_sec, ts.tv_nsec);
        if (n == 0 && (ts.tv_sec > 0 || ts.tv_nsec > 0)) n = 1;
        deadline = ticks + n;
        have_timeout = 1;
    }

    sysvsem_init();
    uint64 ret = 0;
    int wait_idx = -1, wait_cnt = 0;  /* blocked op slot, 1=ncnt 2=zcnt */

    for (;;) {
        acquire(&semlock);
        struct semset *s = sem_by_id(id);
        if (!s) { release(&semlock); ret = -EINVAL; break; }
        int perm = sem_perms(s, SEM_ALT);
        if (perm < 0) { release(&semlock); ret = perm; break; }

        int need_wait = 0, nowait = 0, bad = 0;
        wait_idx = -1;
        wait_cnt = 0;
        for (int i = 0; i < nsops; i++) {
            struct sem_sop *op = &ops[i];
            if (op->num >= s->nsems) { bad = -EFBIG; break; }
            if (op->op > 0) {
                if ((int)s->slot[op->num].val + op->op > SEMVMX) {
                    bad = -ERANGE;
                    break;
                }
            } else if (!semop_cond(s, op)) {
                need_wait = 1;
                if (op->flg & SEM_IPC_NOWAIT) nowait = 1;
                if (wait_idx < 0) {
                    wait_idx = op->num;
                    wait_cnt = op->op < 0 ? 1 : 2;
                }
            }
        }
        if (bad) { release(&semlock); ret = bad; break; }
        if (need_wait && nowait) { release(&semlock); ret = -EAGAIN; break; }

        if (need_wait) {
            s->waiters++;
            sem_wait_mark(p->tgid, 1);
            if (wait_idx >= 0 && wait_idx < s->nsems) {
                if (wait_cnt == 1) s->slot[wait_idx].ncnt++;
                else s->slot[wait_idx].zcnt++;
            }
            release(&semlock);

            for (;;) {
                if (killed(p) || signal_pending(p)) { ret = -EINTR; break; }
                if (have_timeout && ticks >= deadline) { ret = -EAGAIN; break; }
                acquire(&tickslock);
                sleep(&ticks, &tickslock);
                release(&tickslock);
                acquire(&semlock);
                s = sem_by_id(id);
                int gone = !s || s->removed;
                release(&semlock);
                if (gone) { ret = -EIDRM; break; }
            }
            sem_wait_mark(p->tgid, 0);
            acquire(&semlock);
            struct semset *ws = 0;
            /* The slot is still linked: it is only freed by its last waiter. */
            for (int i = 0; i < SEM_MAX_SETS; i++)
                if (semsets[i].id == id) { ws = &semsets[i]; break; }
            if (ws) {
                if (ws->waiters > 0) ws->waiters--;
                if (wait_idx >= 0 && wait_idx < ws->nsems) {
                    if (wait_cnt == 1) { if (ws->slot[wait_idx].ncnt) ws->slot[wait_idx].ncnt--; }
                    else { if (ws->slot[wait_idx].zcnt) ws->slot[wait_idx].zcnt--; }
                }
                if (ws->removed && ws->waiters == 0) ws->used = 0;
            }
            release(&semlock);
            if (ret) break;
            continue;  /* retry the whole operation list */
        }

        /* Everything can proceed: apply the ops. */
        for (int i = 0; i < nsops; i++) {
            struct sem_sop *op = &ops[i];
            struct semslot *sl = &s->slot[op->num];
            if (op->op > 0) sl->val += op->op;
            else if (op->op < 0) sl->val += op->op;
            else sl->val = 0;
            sl->pid = p->tgid;
        }
        s->otime = ticks;
        wakeup(s);
        release(&semlock);
        ret = 0;
        break;
    }

    kfree(ops);
    return ret;
}

uint64 sys_semop(void) {
    return semop_common(0);
}

uint64 sys_semtimedop(void) {
    return semop_common(1);
}
