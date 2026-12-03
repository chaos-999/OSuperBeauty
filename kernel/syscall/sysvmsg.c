/*
 * Minimal Linux-compatible SysV message queues.
 *
 * Enough of msgget/msgctl/msgsnd/msgrcv for the LTP ipc/msg cases:
 * IPC_CREAT/IPC_EXCL permissions, IPC_STAT/IPC_SET/IPC_RMID, mtype
 * selection including negative types, MSG_EXCEPT, MSG_COPY, MSG_NOERROR,
 * blocking send/receive, and EFAULT/EINVAL/EACCES/EPERM/EAGAIN/ENOMSG.
 *
 * The queue table is protected by one global spinlock.  User copies are
 * done outside the lock wherever possible; message payloads are staged in
 * a kernel buffer so copyin/copyout never run with msg_lock held.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include <lock/lock.h>
#include <proc/proc.h>
#include "defs.h"
#include "errno.h"
#include "signal.h"
#include "time.h"

#define MSG_MAX_QUEUES 64
#define MSGMAX_ 8192
#define MSGMNB_ 16384

#define IPC_CREAT_ 01000
#define IPC_EXCL_ 02000
#define IPC_NOWAIT_ 04000
#define IPC_RMID_ 0
#define IPC_SET_ 1
#define IPC_STAT_ 2

#define MSG_NOERROR_ 010000
#define MSG_EXCEPT_ 020000
#define MSG_COPY_ 040000

struct msg_msg {
    struct msg_msg *next;
    long mtype;
    int size;
    /* payload follows, 8-byte aligned by the struct header */
    char data[];
};

struct msgque {
    int used;
    int key;
    int id;
    uint mode;
    uint uid, gid, cuid, cgid;
    uint64 stime, rtime, ctime;
    uint64 cbytes;
    uint64 qbytes;
    int qnum;
    int lspid, lrpid;
    struct msg_msg *head, *tail;
};

/* Layout of the user-visible struct msqid_ds (asm-generic 64-bit, 120 B). */
struct ipc_perm_k {
    int key;
    uint uid, gid, cuid, cgid;
    uint mode;
    uint seq;
    uint pad;
    uint64 reserved1, reserved2;
};

struct msqid_ds_k {
    struct ipc_perm_k perm;
    uint64 stime, rtime, ctime;
    uint64 cbytes, qnum, qbytes;
    int lspid, lrpid;
    uint64 reserved4, reserved5;
};

static struct msgque msgques[MSG_MAX_QUEUES];
static struct spinlock msg_lock;
static int msg_next_id = 1;
static int msg_inited;

void sysvmsg_init(void) {
    if (!msg_inited) {
        initlock(&msg_lock, "sysvmsg");
        msg_inited = 1;
    }
}

static uint64 msg_now(void) { return rdtime() / FREQUENCY; }

static struct msgque *msg_find_locked(int id) {
    for (int i = 0; i < MSG_MAX_QUEUES; i++)
        if (msgques[i].used && msgques[i].id == id) return &msgques[i];
    return 0;
}

/*
 * Linux ipcperms(): root (and CAP_IPC_OWNER) bypasses the mode check.
 * Otherwise use owner/group/other class bits for the requested access.
 */
static int msg_perm(struct msgque *q, int req) {
    struct proc *p = myproc();
    if (p->euid == 0) return 0;
    int need = 0;
    if (req & 0444) need |= 4;
    if (req & 0222) need |= 2;
    if (req & 0111) need |= 1;
    uint bits;
    if (p->euid == q->uid) bits = (q->mode >> 6) & 7;
    else if (p->egid == q->gid) bits = (q->mode >> 3) & 7;
    else bits = q->mode & 7;
    return (bits & need) == need ? 0 : -EACCES;
}

static void msg_free(struct msg_msg *m) {
    while (m) {
        struct msg_msg *n = m->next;
        kfree(m);
        m = n;
    }
}

uint64 sys_msgget(void) {
    int key, flags;
    argint(0, &key);
    argint(1, &flags);
    sysvmsg_init();

    acquire(&msg_lock);
    if (key != 0) {
        struct msgque *q = 0;
        for (int i = 0; i < MSG_MAX_QUEUES; i++)
            if (msgques[i].used && msgques[i].key == key) { q = &msgques[i]; break; }
        if (q) {
            if (flags & IPC_EXCL_) {
                release(&msg_lock);
                return -EEXIST;
            }
            int r = msg_perm(q, flags & 0777);
            int id = q->id;
            release(&msg_lock);
            return r < 0 ? (uint64)r : (uint64)id;
        }
        if (!(flags & IPC_CREAT_)) {
            release(&msg_lock);
            return -ENOENT;
        }
    }

    struct msgque *q = 0;
    for (int i = 0; i < MSG_MAX_QUEUES; i++)
        if (!msgques[i].used) { q = &msgques[i]; break; }
    if (!q) {
        release(&msg_lock);
        return -ENOSPC;
    }

    struct proc *p = myproc();
    q->used = 1;
    q->key = key;
    q->id = msg_next_id++;
    q->mode = (uint)(flags & 0777);
    q->uid = q->cuid = (uint)p->euid;
    q->gid = q->cgid = (uint)p->egid;
    q->stime = q->rtime = 0;
    q->ctime = msg_now();
    q->cbytes = 0;
    q->qbytes = MSGMNB_;
    q->qnum = 0;
    q->lspid = q->lrpid = 0;
    q->head = q->tail = 0;
    int id = q->id;
    release(&msg_lock);
    return id;
}

/* Copy the user msqid_ds into the on-wire 120-byte layout. */
static void msg_fill_ds(struct msqid_ds_k *ds, struct msgque *q) {
    memset(ds, 0, sizeof(*ds));
    ds->perm.key = q->key;
    ds->perm.uid = q->uid;
    ds->perm.gid = q->gid;
    ds->perm.cuid = q->cuid;
    ds->perm.cgid = q->cgid;
    ds->perm.mode = q->mode;
    ds->perm.seq = (uint)q->id;
    ds->stime = q->stime;
    ds->rtime = q->rtime;
    ds->ctime = q->ctime;
    ds->cbytes = q->cbytes;
    ds->qnum = (uint64)q->qnum;
    ds->qbytes = q->qbytes;
    ds->lspid = q->lspid;
    ds->lrpid = q->lrpid;
}

uint64 sys_msgctl(void) {
    int id, cmd;
    uint64 ubuf;
    argint(0, &id);
    argint(1, &cmd);
    argaddr(2, &ubuf);
    sysvmsg_init();

    if (cmd == IPC_SET_) {
        struct msqid_ds_k ds;
        if (ubuf == 0 || copyin(myproc()->pagetable, (char *)&ds, ubuf, sizeof(ds)) < 0)
            return -EFAULT;
        acquire(&msg_lock);
        struct msgque *q = msg_find_locked(id);
        if (!q) { release(&msg_lock); return -EINVAL; }
        int r = msg_perm(q, 0222);
        if (r < 0) { release(&msg_lock); return (uint64)r; }
        if (ds.qbytes > MSGMNB_ && myproc()->euid != 0) {
            release(&msg_lock);
            return -EPERM;
        }
        q->mode = ds.perm.mode & 0777;
        q->uid = ds.perm.uid;
        q->gid = ds.perm.gid;
        q->qbytes = ds.qbytes;
        q->ctime = msg_now();
        release(&msg_lock);
        return 0;
    }

    acquire(&msg_lock);
    struct msgque *q = msg_find_locked(id);
    if (!q) {
        release(&msg_lock);
        return -EINVAL;
    }

    if (cmd == IPC_RMID_) {
        struct proc *p = myproc();
        if (p->euid != 0 && p->euid != q->uid) {
            release(&msg_lock);
            return -EPERM;
        }
        msg_free(q->head);
        q->head = q->tail = 0;
        q->used = 0;
        q->qnum = 0;
        q->cbytes = 0;
        wakeup(q);
        release(&msg_lock);
        return 0;
    }

    if (cmd == IPC_STAT_) {
        int r = msg_perm(q, 0444);
        if (r < 0) { release(&msg_lock); return (uint64)r; }
        struct msqid_ds_k ds;
        msg_fill_ds(&ds, q);
        release(&msg_lock);
        if (ubuf == 0 ||
            copyout(myproc()->pagetable, ubuf, (char *)&ds, sizeof(ds)) < 0)
            return -EFAULT;
        return 0;
    }

    release(&msg_lock);
    return -EINVAL;
}

uint64 sys_msgsnd(void) {
    int id, flags, size;
    uint64 ubuf;
    argint(0, &id);
    argaddr(1, &ubuf);
    argint(2, &size);
    argint(3, &flags);
    sysvmsg_init();

    if (size < 0 || size > MSGMAX_) return -EINVAL;
    if (ubuf == 0) return -EFAULT;

    struct msg_msg *m = (struct msg_msg *)kmalloc(sizeof(struct msg_msg) + (uint64)size);
    if (!m) return -ENOMEM;
    if (copyin(myproc()->pagetable, (char *)&m->mtype, ubuf, sizeof(long)) < 0) {
        kfree(m);
        return -EFAULT;
    }
    if (m->mtype < 1) {
        kfree(m);
        return -EINVAL;
    }
    if (size > 0 && copyin(myproc()->pagetable, m->data, ubuf + sizeof(long), (uint64)size) < 0) {
        kfree(m);
        return -EFAULT;
    }
    m->size = size;
    m->next = 0;

    acquire(&msg_lock);
    struct msgque *q;
    int waited = 0;
    for (;;) {
        q = msg_find_locked(id);
        if (!q) { release(&msg_lock); kfree(m); return waited ? -EIDRM : -EINVAL; }
        int r = msg_perm(q, 0222);
        if (r < 0) { release(&msg_lock); kfree(m); return (uint64)r; }
        if (q->cbytes + (uint64)size <= q->qbytes) break;
        if (flags & IPC_NOWAIT_) {
            release(&msg_lock);
            kfree(m);
            return -EAGAIN;
        }
        sleep(q, &msg_lock);
        waited = 1;
        if (myproc()->killed || signal_pending(myproc())) {
            release(&msg_lock);
            kfree(m);
            return -EINTR;
        }
    }

    if (q->tail) q->tail->next = m;
    else q->head = m;
    q->tail = m;
    q->qnum++;
    q->cbytes += (uint64)size;
    q->stime = msg_now();
    q->lspid = myproc()->pid;
    wakeup(q);
    release(&msg_lock);
    return 0;
}

/* Returns 1 if a message of the requested type should be selected. */
static int msg_matches(struct msg_msg *m, long msgtyp, int flags) {
    if (msgtyp == 0) return 1;
    if (msgtyp > 0) {
        if (flags & MSG_EXCEPT_) return m->mtype != msgtyp;
        return m->mtype == msgtyp;
    }
    /* Linux ignores MSG_EXCEPT for negative types: first mtype <= |typ|. */
    if (msgtyp == (-9223372036854775807L - 1)) return 0;
    return m->mtype <= -msgtyp;
}

uint64 sys_msgrcv(void) {
    int id, flags, msgsz;
    uint64 ubuf, typ64;
    argint(0, &id);
    argaddr(1, &ubuf);
    argint(2, &msgsz);
    argaddr(3, &typ64);
    argint(4, &flags);
    sysvmsg_init();

    if (msgsz < 0 || msgsz > MSGMAX_) return -EINVAL;
    if (ubuf == 0) return -EFAULT;
    long msgtyp = (long)typ64;
    if (msgtyp == (-9223372036854775807L - 1)) return -EINVAL;

    acquire(&msg_lock);
    struct msgque *q;
    int waited = 0;
    for (;;) {
        q = msg_find_locked(id);
        if (!q) { release(&msg_lock); return waited ? -EIDRM : -EINVAL; }
        int r = msg_perm(q, 0444);
        if (r < 0) { release(&msg_lock); return (uint64)r; }

        struct msg_msg *m = 0, *prev = 0;
        if (flags & MSG_COPY_) {
            if (flags & MSG_EXCEPT_) { release(&msg_lock); return -EINVAL; }
            if (msgtyp < 0) { release(&msg_lock); return -EINVAL; }
            long idx = 0;
            for (m = q->head; m; prev = m, m = m->next) {
                if (idx == msgtyp) break;
                idx++;
            }
        } else {
            for (m = q->head; m; prev = m, m = m->next)
                if (msg_matches(m, msgtyp, flags)) break;
        }

        if (!m) {
            if ((flags & IPC_NOWAIT_) || (flags & MSG_COPY_)) {
                release(&msg_lock);
                return -ENOMSG;
            }
            sleep(q, &msg_lock);
            waited = 1;
            if (myproc()->killed || signal_pending(myproc())) {
                release(&msg_lock);
                return -EINTR;
            }
            continue;
        }

        if (m->size > msgsz && !(flags & MSG_NOERROR_)) {
            release(&msg_lock);
            return -E2BIG;
        }
        int n = m->size > msgsz ? msgsz : m->size;

        /* Stage the payload while the queue lock still pins the message. */
        struct msg_msg *tmp = (struct msg_msg *)kmalloc(sizeof(struct msg_msg) + (uint64)n);
        if (!tmp) { release(&msg_lock); return -ENOMEM; }
        tmp->mtype = m->mtype;
        tmp->size = n;
        if (n > 0) memmove(tmp->data, m->data, (uint64)n);

        if (!(flags & MSG_COPY_)) {
            if (prev) prev->next = m->next;
            else q->head = m->next;
            if (q->tail == m) q->tail = prev;
            q->qnum--;
            q->cbytes -= (uint64)m->size;
            q->rtime = msg_now();
            q->lrpid = myproc()->pid;
            wakeup(q);
        }
        release(&msg_lock);

        int ok = copyout(myproc()->pagetable, ubuf, (char *)&tmp->mtype, sizeof(long));
        if (ok == 0 && n > 0)
            ok = copyout(myproc()->pagetable, ubuf + sizeof(long), tmp->data, (uint64)n);
        kfree(tmp);
        if (!(flags & MSG_COPY_)) kfree(m);
        if (ok < 0) return -EFAULT;
        return (uint64)n;
    }
}
