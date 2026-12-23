/*
 * Minimal Linux-compatible SysV semaphore sets.
 *
 * Enough of semget(2)/semctl(2)/semop(2)/semtimedop(2) for the LTP
 * semget/semctl/semop cases, plus the common operations iozone/other
 * userland expects.  SEM_UNDO adjustments are tracked per process and
 * applied on exit like Linux exit_sem().
 */
#include "types.h"
#include "platform.h"
#include "defs.h"
#include <lock/lock.h>
#include <proc/proc.h>
#include "time.h"
#include "errno.h"
#include "signal.h"

#define SEM_MAX_SETS   256
#define SEM_MAX_NSEMS  64
#define SEM_MNI_DEFAULT 128
#define SEMVMX         32767
#define SEMMSL         32000
#define SEMMNI         32000
#define SEMOPM         128

#define SEM_IPC_CREAT  01000
#define SEM_IPC_EXCL   02000
#define SEM_IPC_NOWAIT 04000
#define SEM_RD         0444
#define SEM_ALT        0222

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
static int sem_mni = SEM_MNI_DEFAULT;   /* /proc/sys/kernel/sem 4th field */
static int sem_next_id = -1;        /* /proc/sys/kernel/sem_next_id */
static struct spinlock semlock;
static int sem_inited;

/* Per-process SEM_UNDO state.  Linux keeps one semadj per (set, semnum) and
 * applies semval += semadj on exit_sem(); we aggregate the same way. */
#define SEM_UNDO_MAX 256
struct semundo {
    int used;
    int pid;
    int semid;
    int semnum;
    int adj;
};
static struct semundo semundos[SEM_UNDO_MAX];
static volatile int semundo_count;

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

/* Linux ipcperms(): requested_mode folds the owner/group/other copies of
 * the requested bits ((flag>>6)|(flag>>3)|flag), granted_mode is shifted
 * into the caller's class, then any requested low bit that is not granted
 * rejects.  This is why semget(..., 0600) as "other" checks rw. */
static int sem_perms(struct semset *s, int flag) {
    struct proc *p = myproc();
    int req = (flag >> 6) | (flag >> 3) | flag;
    int granted;

    if (p->euid == 0 || req == 0) return 0;
    if (p->euid == s->uid)
        granted = (s->mode >> 6) & 7;
    else if (p->egid == s->gid)
        granted = (s->mode >> 3) & 7;
    else
        granted = s->mode & 7;
    return (req & ~granted & 7) ? -EACCES : 0;
}

/* IDs are allocated like Linux idr_alloc(start=0): the lowest free value.
 * LTP's SEM_STAT/SEM_STAT_ANY treat the id as an index into the kernel
 * table, so a monotonic counter would stop matching after the first
 * create/remove cycles. */
static int sem_id_in_use(int id) {
    return sem_by_id(id) != 0;
}

static int sem_alloc_id(void) {
    if (sem_next_id >= 0) {
        int id = sem_next_id;
        sem_next_id = -1;
        if (!sem_id_in_use(id)) return id;
    }
    for (int id = 0; id < sem_mni; id++)
        if (!sem_id_in_use(id)) return id;
    return -1;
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

static void sem_fill_info(char *b, int info) {
    int n = 0, nsem = 0;
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (semsets[i].used && !semsets[i].removed) {
            n++;
            nsem += semsets[i].nsems;
        }
    memset(b, 0, 40);
    put32(b, 0, 0);              /* semmap */
    put32(b, 4, sem_mni);        /* semmni */
    put32(b, 8, SEMMNI * SEMMSL);/* semmns */
    put32(b, 12, 0);             /* semmnu */
    put32(b, 16, SEMMSL);        /* semmsl */
    put32(b, 20, SEMOPM);        /* semopm */
    put32(b, 24, 0);             /* semume */
    /* Linux's SEM_INFO reuses semusz/semaem for "sets in use" and "total
     * semaphores in use"; IPC_INFO reports the configured maxima. */
    put32(b, 28, info ? n : 0);     /* semusz */
    put32(b, 32, SEMVMX);           /* semvmx */
    put32(b, 36, info ? nsem : SEMVMX); /* semaem */
}

/* /proc/sys/kernel/sem: semmsl semmns semopm semmni */
int sysvsem_sysctl_text(char *b, int cap) {
    return snprintf(b, cap, "%d %d %d %d\n", SEMMSL, SEMMNI * SEMMSL,
                    SEMOPM, sem_mni);
}

void sysvsem_set_sysctl(int semmsl, int semmns, int semopm, int semmni) {
    (void)semmsl; (void)semmns; (void)semopm;
    if (semmni < 1) semmni = 1;
    if (semmni > SEM_MAX_SETS) semmni = SEM_MAX_SETS;
    sysvsem_init();
    acquire(&semlock);
    sem_mni = semmni;
    release(&semlock);
}

void sysvsem_set_next_id(int id) {
    sysvsem_init();
    acquire(&semlock);
    sem_next_id = id;
    release(&semlock);
}

int sysvsem_get_next_id(void) {
    sysvsem_init();
    acquire(&semlock);
    int id = sem_next_id;
    release(&semlock);
    return id;
}

/* /proc/sysvipc/sem: same columns as Linux ipc/sem.c (widths omitted;
 * scanf in LTP only cares about the field order). */
int sysvsem_proc_text(char *b, int cap) {
    static const char *hdr =
        "semid key perms nsems uid gid cuid cgid otime ctime\n";
    int len = 0;
    while (hdr[len] && len < cap - 1) { b[len] = hdr[len]; len++; }
    b[len] = 0;
    sysvsem_init();
    acquire(&semlock);
    for (int i = 0; i < SEM_MAX_SETS && len < cap - 1; i++) {
        struct semset *s = &semsets[i];
        if (!s->used || s->removed) continue;
        int k = snprintf(b + len, cap - len,
            "%d %d %d %d %d %d %d %d %lu %lu\n",
            s->id, s->key, (int)(s->mode & 0777), s->nsems,
            s->uid, s->gid, s->cuid, s->cgid,
            (unsigned long)s->otime, (unsigned long)s->ctime);
        if (k <= 0) break;
        if (k >= cap - len) { len = cap - 1; break; }
        len += k;
    }
    release(&semlock);
    b[len] = 0;
    return len;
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
    /* Count live sets; Linux enforces SEMMNI at allocation time. */
    int inuse = 0;
    for (int i = 0; i < SEM_MAX_SETS; i++)
        if (semsets[i].used && !semsets[i].removed) inuse++;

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
    if (!s || inuse >= sem_mni) { release(&semlock); return -ENOSPC; }

    memset(s, 0, sizeof(*s));
    s->key = key;
    s->id = sem_alloc_id();
    if (s->id < 0) { s->used = 0; release(&semlock); return -ENOSPC; }
    s->used = 1;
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

    /* Linux SEM_STAT/SEM_STAT_ANY look the object up by the internal id
     * (idr key); LTP passes the id as the index.  SEM_STAT needs read
     * permission, SEM_STAT_ANY explicitly does not. */
    if (cmd == SEM_STAT || cmd == SEM_STAT_ANY) {
        char b[SEM_DS_SIZE];
        struct semset *ss = sem_by_id(id);
        if (!ss) {
            release(&semlock);
            return -EINVAL;
        }
        if (cmd == SEM_STAT) {
            int ret = sem_perms(ss, SEM_RD);
            if (ret < 0) { release(&semlock); return ret; }
        }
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
        int idx = -1;
        sem_fill_info(b, cmd == SEM_INFO);
        for (int i = SEM_MAX_SETS - 1; i >= 0; i--)
            if (semsets[i].used && !semsets[i].removed) { idx = semsets[i].id; break; }
        release(&semlock);
        if (copyout(myproc()->pagetable, arg, b, sizeof(b)) < 0) return -EFAULT;
        return idx;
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

/* Record (-sem_op) for SEM_UNDO, aggregating per (pid, set, semnum). */
static void sem_undo_account(struct semset *s, struct sem_sop *op, int pid) {
    if (!(op->flg & SEM_UNDO_)) return;
    struct semundo *e = 0, *freee = 0;
    for (int i = 0; i < SEM_UNDO_MAX; i++) {
        struct semundo *u = &semundos[i];
        if (!u->used) { if (!freee) freee = u; continue; }
        if (u->pid == pid && u->semid == s->id && u->semnum == op->num) {
            e = u;
            break;
        }
    }
    if (!e) {
        if (!freee) return;  /* table full: drop accounting */
        e = freee;
        e->used = 1;
        e->pid = pid;
        e->semid = s->id;
        e->semnum = op->num;
        e->adj = 0;
        semundo_count++;
    }
    e->adj -= op->op;
}

/* Linux exit_sem(): apply the accumulated undo adjustments for this
 * process and wake up blocked semop() callers. */
void sysvsem_undo_exit(int pid) {
    sysvsem_init();
    if (__atomic_load_n(&semundo_count, __ATOMIC_ACQUIRE) == 0) return;
    acquire(&semlock);
    for (int i = 0; i < SEM_UNDO_MAX; i++) {
        struct semundo *u = &semundos[i];
        if (!u->used || u->pid != pid) continue;
        struct semset *s = sem_by_id(u->semid);
        if (s && u->semnum >= 0 && u->semnum < s->nsems) {
            int v = (int)s->slot[u->semnum].val + u->adj;
            if (v < 0) v = 0;
            if (v > SEMVMX) v = SEMVMX;
            s->slot[u->semnum].val = (unsigned short)v;
            wakeup(s);
        }
        u->used = 0;
        if (semundo_count > 0) semundo_count--;
    }
    release(&semlock);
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
                int intr = killed(p);
                if (!intr && signal_pending(p)) {
                    /* Linux dismisses a pending SIGCHLD whose disposition is
                     * SIG_DFL/SIG_IGN instead of interrupting a blocking
                     * syscall.  semop04 leaves a child's SIGCHLD pending
                     * while the parent is briefly blocked on the semaphore. */
                    uint64 pend = p->sig_pending & ~p->sig_blocked.__val[0];
                    uint64 chld = 1ULL << (SIGCHLD - 1);
                    if (pend == chld) {
                        acquire(&p->sig_handlers->lock);
                        sig_handler_t h = p->sig_handlers->handlers[SIGCHLD].sa_handler;
                        release(&p->sig_handlers->lock);
                        if (h == SIG_DFL || h == SIG_IGN) pend = 0;
                    }
                    if (pend) intr = 1;
                }
                if (intr) { ret = -EINTR; break; }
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
            sem_undo_account(s, op, p->tgid);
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
