/*
 * POSIX message queues (mq_open/mq_unlink/mq_timedsend/mq_timedreceive/
 * mq_notify/mq_getsetattr) for the LTP mqueue group.
 *
 * Linux implements mqueue objects as inodes on an internal mqueue
 * filesystem.  This kernel only needs the syscall ABI seen by glibc/musl,
 * so the namespace is a small static table.  A queue is reference counted
 * by the name plus every open descriptor; mq_unlink() drops the name and
 * the queue (and its messages) is freed with the last close.
 *
 * The queue lock is global: mqueue traffic is rare and this keeps every
 * namespace/attribute update trivially consistent.  Waiters sleep on the
 * scheduler tick channel, exactly like syssem.c; wakeups are therefore at
 * most one tick (10 ms) late, which is far below LTP's tolerances.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "errno.h"
#include "syscall/syscall.h"
#include "fs/vfs/file.h"
#include "fs/fcntl.h"
#include "signal.h"
#include "time.h"
#include "kalloc.h"
#include "poll.h"

#define MQ_MAX_QUEUES 64
#define MQ_NAME_LEN 256 /* including NUL; kernel names are <= 255 chars */
#define MQ_PRIO_MAX 32768

/* Linux defaults (ipc/mqueue.c DFLT_*). */
#define MQ_DFLT_QUEUES_MAX 256
#define MQ_DFLT_MSG_MAX 10
#define MQ_DFLT_MSGSIZE_MAX 8192
/* Root is allowed up to the Linux hard limits. */
#define MQ_HARD_MSG_MAX 65536
#define MQ_HARD_MSGSIZE_MAX (16 * 1024 * 1024)

struct mq_msg {
    struct mq_msg *next;
    uint32 prio;
    uint32 len;
    char data[];
};

struct mq_queue {
    int used;
    int unlinked; /* removed from the name space */
    int refs;     /* 1 for the name + 1 per open file object */
    char name[MQ_NAME_LEN];
    int mode;
    int uid;
    int gid;
    int maxmsg;
    int msgsize;
    int curmsgs;
    struct mq_msg *head;
    struct mq_msg *tail;
    int notify_valid;
    int notify_kind; /* SIGEV_SIGNAL or SIGEV_NONE */
    int notify_signo;
    uint64 notify_value;
    int notify_pid; /* owner tgid */
    int notify_uid;
};

/* Kernel-visible mq_attr: eight 64-bit words, same as the Linux ABI. */
struct mq_attr_k {
    int64 mq_flags;
    int64 mq_maxmsg;
    int64 mq_msgsize;
    int64 mq_curmsgs;
    int64 reserved[4];
};

/* Kernel-visible sigevent (64 bytes, sigval is one pointer-sized word). */
struct sigevent_k {
    uint64 sigev_value;
    int sigev_signo;
    int sigev_notify;
    uint64 pad[6];
};

static struct mq_queue mq_queues[MQ_MAX_QUEUES];
static struct spinlock mq_lock;
static int mq_inited;
static int mq_queues_count; /* live objects (named or still open) */
static volatile int mq_notify_count; /* queues with a pending notification */

static int mq_queues_max = MQ_DFLT_QUEUES_MAX;
static int mq_msg_max = MQ_DFLT_MSG_MAX;
static int mq_msgsize_max = MQ_DFLT_MSGSIZE_MAX;

static void mq_init(void) {
    if (mq_inited) return;
    initlock(&mq_lock, "mqueue");
    mq_inited = 1;
}

static struct mq_queue *mq_find(const char *name) {
    for (int i = 0; i < MQ_MAX_QUEUES; i++)
        if (mq_queues[i].used && !mq_queues[i].unlinked &&
            strcmp(mq_queues[i].name, name) == 0)
            return &mq_queues[i];
    return 0;
}

/* Called with mq_lock held. */
static void mq_notify_clear_locked(struct mq_queue *q) {
    if (!q->notify_valid) return;
    q->notify_valid = 0;
    q->notify_kind = 0;
    q->notify_signo = 0;
    q->notify_value = 0;
    q->notify_pid = 0;
    q->notify_uid = 0;
    if (mq_notify_count > 0) mq_notify_count--;
}

/* Called with mq_lock held. */
static void mq_free_locked(struct mq_queue *q) {
    struct mq_msg *m = q->head;
    while (m) {
        struct mq_msg *next = m->next;
        kfree(m);
        m = next;
    }
    mq_notify_clear_locked(q);
    if (q->used) mq_queues_count--;
    memset(q, 0, sizeof(*q));
}

void mq_release(void *arg) {
    struct mq_queue *q = (struct mq_queue *)arg;
    if (q == 0) return;
    mq_init();
    acquire(&mq_lock);
    if (q->used) {
        if (q->refs > 0) q->refs--;
        if (q->refs == 0) mq_free_locked(q);
    }
    release(&mq_lock);
}

/* Copy a queue name from user space and normalise it.  glibc/musl strip the
 * leading POSIX '/' before the syscall; accept one optional slash so a raw
 * syscall with the POSIX spelling still works.  Returns a negative errno. */
static int mq_getname(uint64 uaddr, char *out) {
    char raw[MQ_NAME_LEN + MAXPATH];
    int n;

    if (uaddr == 0) return -EFAULT;
    n = fetchstr(uaddr, raw, sizeof(raw));
    if (n < 0) return -EFAULT;
    if (n >= (int)sizeof(raw) - 1) return -ENAMETOOLONG;

    char *s = raw;
    if (s[0] == '/') s++;
    int len = (int)strlen(s);
    if (len == 0) return -EINVAL;
    if (len > MQ_NAME_LEN - 1) return -ENAMETOOLONG;
    for (int i = 0; i < len; i++)
        if (s[i] == '/') return -EINVAL;
    safestrcpy(out, s, MQ_NAME_LEN);
    return 0;
}

/* POSIX DAC check against the queue's saved mode/uid/gid. */
static int mq_perm(struct mq_queue *q, int need) {
    struct proc *p = myproc();
    if (p->euid == 0) return 0;
    int perm;
    if (p->euid == q->uid)
        perm = (q->mode >> 6) & 7;
    else if (proc_in_group(p, q->gid, p->egid))
        perm = (q->mode >> 3) & 7;
    else
        perm = q->mode & 7;
    return (need & ~perm) == 0 ? 0 : -EACCES;
}

/* ppoll/pselect6 support: readable with queued messages, writable with
 * free space.  Never reports an error/hangup condition. */
int mq_poll(void *arg, short events) {
    struct mq_queue *q = (struct mq_queue *)arg;
    int revents = 0;
    if (q == 0) return POLLNVAL;
    acquire(&mq_lock);
    if (q->used) {
        if ((events & POLLIN) && q->curmsgs > 0) revents |= POLLIN;
        if ((events & POLLOUT) && q->curmsgs < q->maxmsg) revents |= POLLOUT;
    } else {
        revents |= POLLNVAL;
    }
    release(&mq_lock);
    return revents;
}

static struct file *mq_fdget(int fd) {    struct proc *p = myproc();
    if (fd < 0 || fd >= NOFILE) return 0;
    struct file *f = p->ofile[fd];
    if (f == 0) return 0;
    if (f->f_type != FD_MQ) return 0;
    if (f->private_data == 0) return 0;
    return f;
}

static int mq_valid_attr(struct mq_attr_k *a) {
    if (a->mq_maxmsg <= 0 || a->mq_msgsize <= 0) return -EINVAL;
    if (myproc()->euid == 0) {
        if (a->mq_maxmsg > MQ_HARD_MSG_MAX ||
            a->mq_msgsize > MQ_HARD_MSGSIZE_MAX)
            return -EINVAL;
    } else {
        if (a->mq_maxmsg > mq_msg_max || a->mq_msgsize > mq_msgsize_max)
            return -EINVAL;
    }
    /* Guard against absurd kmalloc requests from a single queue. */
    if (a->mq_maxmsg * a->mq_msgsize > 4 * 1024 * 1024) return -ENOMEM;
    return 0;
}

/* Insert by descending priority; FIFO among equal priorities. */
static void mq_insert_locked(struct mq_queue *q, struct mq_msg *m) {
    m->next = 0;
    struct mq_msg **pp = &q->head;
    while (*pp && (*pp)->prio >= m->prio) pp = &(*pp)->next;
    m->next = *pp;
    *pp = m;
    if (m->next == 0) q->tail = m;
    q->curmsgs++;
}

static void mq_notify_locked(struct mq_queue *q) {
    if (!q->notify_valid) return;
    if (q->notify_kind == SIGEV_SIGNAL && q->notify_signo > 0)
        send_signal_mesgq(q->notify_pid, q->notify_signo, q->notify_value,
                          myproc()->tgid, myproc()->euid);
    /* Registration is one-shot, including SIGEV_NONE (Linux does the same). */
    mq_notify_clear_locked(q);
}

uint64 sys_mq_open(void) {
    char name[MQ_NAME_LEN];
    int oflag, mode;
    uint64 attr_addr;
    struct mq_attr_k attr;
    struct mq_attr_k *ap = 0;
    struct proc *p = myproc();
    struct file *f;
    struct mq_queue *q;
    int fd, r;

    argint(1, &oflag);
    argint(2, &mode);
    argaddr(3, &attr_addr);

    uint64 name_addr;
    argaddr(0, &name_addr);
    r = mq_getname(name_addr, name);
    if (r < 0) return r;
    if ((oflag & 3) == 3) return -EINVAL;
    if (attr_addr != 0) {
        if (copyin(p->pagetable, (char *)&attr, attr_addr, sizeof(attr)) < 0)
            return -EFAULT;
        ap = &attr;
    }

    mq_init();

    /* Allocate the descriptor before the namespace work, like Linux's
     * get_unused_fd_flags(); RLIMIT_NOFILE=0 must win with EMFILE. */
    f = filealloc();
    if (f == 0) return -ENFILE;
    fd = fdalloc(f);
    if (fd < 0) {
        fileclose(f);
        return -EMFILE;
    }

    acquire(&mq_lock);
    q = mq_find(name);
    if (q) {
        if ((oflag & O_CREAT) && (oflag & O_EXCL)) {
            r = -EEXIST;
            goto err;
        }
        int need = 0;
        if ((oflag & 3) != O_WRONLY) need |= 4;
        if ((oflag & 3) != O_RDONLY) need |= 2;
        r = mq_perm(q, need);
        if (r < 0) goto err;
    } else {
        if (!(oflag & O_CREAT)) {
            r = -ENOENT;
            goto err;
        }
        struct mq_attr_k def;
        memset(&def, 0, sizeof(def));
        def.mq_maxmsg = mq_msg_max < MQ_DFLT_MSG_MAX ? mq_msg_max : MQ_DFLT_MSG_MAX;
        def.mq_msgsize =
            mq_msgsize_max < MQ_DFLT_MSGSIZE_MAX ? mq_msgsize_max : MQ_DFLT_MSGSIZE_MAX;
        struct mq_attr_k *use = ap ? ap : &def;
        r = mq_valid_attr(use);
        if (r < 0) goto err;
        if (mq_queues_count >= mq_queues_max) {
            r = -ENOSPC;
            goto err;
        }
        for (int i = 0; i < MQ_MAX_QUEUES; i++) {
            if (!mq_queues[i].used) {
                q = &mq_queues[i];
                break;
            }
        }
        if (q == 0 || q->used) {
            r = -ENOSPC;
            goto err;
        }
        memset(q, 0, sizeof(*q));
        q->used = 1;
        q->refs = 1; /* the name */
        q->mode = mode & 0777;
        q->uid = p->euid;
        q->gid = p->egid;
        q->maxmsg = (int)use->mq_maxmsg;
        q->msgsize = (int)use->mq_msgsize;
        safestrcpy(q->name, name, sizeof(q->name));
        mq_queues_count++;
    }
    q->refs++;
    release(&mq_lock);

    f->f_type = FD_MQ;
    f->f_flags = oflag;
    f->f_mode = (uint8)(oflag & 3);
    f->private_data = q;
    snprintf(f->f_path, sizeof(f->f_path), "mqueue/%s", name);
    myproc()->files->cloexec[fd] = (oflag & O_CLOEXEC) ? 1 : 0;
    return fd;

err:
    release(&mq_lock);
    myproc()->ofile[fd] = 0;
    fd_open_unmark(myproc()->files, fd);
    myproc()->files->cloexec[fd] = 0;
    fileclose(f);
    return r;
}

uint64 sys_mq_unlink(void) {
    char name[MQ_NAME_LEN];
    struct mq_queue *q;
    uint64 name_addr;
    argaddr(0, &name_addr);
    int r = mq_getname(name_addr, name);
    if (r < 0) return r;

    mq_init();
    acquire(&mq_lock);
    q = mq_find(name);
    if (q == 0) {
        release(&mq_lock);
        return -ENOENT;
    }
    /* The mqueue root is a sticky world-writable directory: only root or
     * the queue owner may remove an entry.  LTP mq_unlink01 checks EACCES
     * for nobody on a root-owned queue. */
    if (myproc()->euid != 0 && myproc()->euid != q->uid) {
        release(&mq_lock);
        return -EACCES;
    }
    q->unlinked = 1;
    q->name[0] = 0;
    if (q->refs > 0) q->refs--;
    if (q->refs == 0) mq_free_locked(q);
    release(&mq_lock);
    return 0;
}

/*
 * mq_timedsend/mq_timedreceive take an absolute CLOCK_REALTIME deadline.
 * The user-visible clock is rdtime()/FREQUENCY on both architectures, while
 * scheduler ticks are rdtime()/TIMER_TICK_CYCLES.  On the legacy LA 10 MHz
 * build the user clock runs 10x faster than the 100 MHz tick base, so a
 * plain timespec_to_ticks() would put every absolute deadline 10x too far
 * in the future.  Convert through the user clock explicitly; with
 * -DLA_CLOCK_REAL the two scales are equal.
 */
static uint64 mq_abs_deadline(const struct timespec *ts) {
    /*
     * The timespec is an absolute CLOCK_REALTIME deadline in the
     * user-visible rdtime()/FREQUENCY clock.  Do NOT convert it to an
     * absolute tick number: the tick counter starts at 0 while the
     * architecture's stable counter (rdtime) can start at an arbitrary
     * boot offset, and under load timer interrupts can also be delayed.
     * The offset then shows up as a multi-second (or longer) wait for a
     * 10 ms timeout; on LA the mqueue timed tests hit the 1200 s watchdog
     * this way.  Convert to a *relative* delta from rdtime() now, then
     * add it to the current tick count.
     */
    uint64 cycles = (uint64)ts->tv_sec * FREQUENCY +
                    (uint64)ts->tv_nsec * FREQUENCY / 1000000000ULL;
    uint64 now = rdtime();
    uint64 delta = cycles > now ? cycles - now : 0;
    uint64 dt = (delta + TIMER_TICK_CYCLES - 1) / TIMER_TICK_CYCLES;
    if (dt == 0) dt = 1;   /* past deadline: expire on the next check */
    return (uint64)ticks + dt;
}

static int mq_timeout(uint64 addr, uint64 *deadline, int *have) {
    struct timespec ts;
    *have = 0;
    if (addr == 0) return 0;
    if (copyin(myproc()->pagetable, (char *)&ts, addr, sizeof(ts)) < 0)
        return -EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
        return -EINVAL;
    *deadline = mq_abs_deadline(&ts);
    *have = 1;
    return 0;
}

uint64 sys_mq_timedsend(void) {
    int fd, prio;
    uint64 msg_addr, ts_addr, len64;
    struct mq_msg *m;
    struct mq_queue *q;
    struct proc *p = myproc();
    uint64 deadline = 0;
    int have_timeout = 0, r;

    argint(0, &fd);
    argaddr(1, &msg_addr);
    argaddr(2, &len64);
    argint(3, &prio);
    argaddr(4, &ts_addr);

    if (ts_addr != 0) {
        r = mq_timeout(ts_addr, &deadline, &have_timeout);
        if (r < 0) return r;
    }
    if (prio < 0 || prio >= MQ_PRIO_MAX) return -EINVAL;

    struct file *f = mq_fdget(fd);
    if (f == 0) return -EBADF;
    q = (struct mq_queue *)f->private_data;
    if (!(f->f_mode & O_RDWR) && !(f->f_mode & O_WRONLY)) return -EBADF;
    if (len64 > (uint64)q->msgsize) return -EMSGSIZE;

    int len = (int)len64;
    m = (struct mq_msg *)kmalloc((uint64)sizeof(struct mq_msg) + (uint64)len);
    if (m == 0) return -ENOMEM;
    m->prio = (uint32)prio;
    m->len = (uint32)len;
    m->next = 0;
    if (len > 0 && copyin(p->pagetable, m->data, msg_addr, len) < 0) {
        kfree(m);
        return -EFAULT;
    }

    for (;;) {
        acquire(&mq_lock);
        q = (struct mq_queue *)f->private_data;
        if (!q->used) {
            release(&mq_lock);
            kfree(m);
            return -EIDRM;
        }
        if (q->curmsgs < q->maxmsg) {
            mq_insert_locked(q, m);
            if (q->curmsgs == 1) mq_notify_locked(q);
            release(&mq_lock);
            return 0;
        }
        if (f->f_flags & O_NONBLOCK) {
            release(&mq_lock);
            kfree(m);
            return -EAGAIN;
        }
        if (have_timeout && ticks >= deadline) {
            release(&mq_lock);
            kfree(m);
            return -ETIMEDOUT;
        }
        if (killed(p) || signal_pending_interruptible(p)) {
            release(&mq_lock);
            kfree(m);
            return -EINTR;
        }
        release(&mq_lock);
        acquire(&tickslock);
        sleep(&ticks, &tickslock);
        release(&tickslock);
    }
}

uint64 sys_mq_timedreceive(void) {
    int fd, prio, r;
    uint64 msg_addr, prio_addr, ts_addr, len64;
    struct mq_queue *q;
    struct proc *p = myproc();
    uint64 deadline = 0;
    int have_timeout = 0;

    argint(0, &fd);
    argaddr(1, &msg_addr);
    argaddr(2, &len64);
    argaddr(3, &prio_addr);
    argaddr(4, &ts_addr);

    if (ts_addr != 0) {
        r = mq_timeout(ts_addr, &deadline, &have_timeout);
        if (r < 0) return r;
    }

    struct file *f = mq_fdget(fd);
    if (f == 0) return -EBADF;
    q = (struct mq_queue *)f->private_data;
    if (!(f->f_mode & O_RDWR) && !(f->f_mode & O_RDONLY)) return -EBADF;
    if (len64 < (uint64)q->msgsize) return -EMSGSIZE;

    for (;;) {
        acquire(&mq_lock);
        q = (struct mq_queue *)f->private_data;
        if (!q->used) {
            release(&mq_lock);
            return -EIDRM;
        }
        if (q->curmsgs > 0) {
            struct mq_msg *m = q->head;
            q->head = m->next;
            if (q->head == 0) q->tail = 0;
            q->curmsgs--;
            release(&mq_lock);

            prio = (int)m->prio;
            uint32 mlen = m->len;
            if (msg_addr != 0 && mlen > 0 &&
                copyout(p->pagetable, msg_addr, m->data, (int)mlen) < 0) {
                kfree(m);
                return -EFAULT;
            }
            if (prio_addr != 0 &&
                copyout(p->pagetable, prio_addr, (char *)&prio, sizeof(prio)) < 0) {
                kfree(m);
                return -EFAULT;
            }
            kfree(m);
            return mlen;
        }
        if (f->f_flags & O_NONBLOCK) {
            release(&mq_lock);
            return -EAGAIN;
        }
        if (have_timeout && ticks >= deadline) {
            release(&mq_lock);
            return -ETIMEDOUT;
        }
        if (killed(p) || signal_pending_interruptible(p)) {
            release(&mq_lock);
            return -EINTR;
        }
        release(&mq_lock);
        acquire(&tickslock);
        sleep(&ticks, &tickslock);
        release(&tickslock);
    }
}

uint64 sys_mq_notify(void) {
    int fd;
    uint64 ev_addr;
    struct sigevent_k ev;
    struct mq_queue *q;
    struct proc *p = myproc();
    int r = 0;

    argint(0, &fd);
    argaddr(1, &ev_addr);

    if (ev_addr != 0) {
        if (copyin(p->pagetable, (char *)&ev, ev_addr, sizeof(ev)) < 0)
            return -EFAULT;
        if (ev.sigev_notify != SIGEV_NONE && ev.sigev_notify != SIGEV_SIGNAL &&
            ev.sigev_notify != SIGEV_THREAD)
            return -EINVAL;
        if (ev.sigev_notify == SIGEV_SIGNAL &&
            (ev.sigev_signo <= 0 || ev.sigev_signo > MAX_SIGNALS))
            return -EINVAL;
        /* glibc 2.35+ and current musl both implement SIGEV_THREAD with a
         * netlink cookie socket created in user space.  This kernel has no
         * AF_NETLINK, so those wrappers fail with EAFNOSUPPORT before the
         * syscall; a raw SIGEV_THREAD has no delivery path here either.
         * Reject it instead of accepting a registration that would never
         * fire (LTP mq_notify01 would then block forever). */
        if (ev.sigev_notify == SIGEV_THREAD) return -EFAULT;
    }

    struct file *f = mq_fdget(fd);
    if (f == 0) return -EBADF;
    q = (struct mq_queue *)f->private_data;

    acquire(&mq_lock);
    if (ev_addr == 0) {
        if (q->notify_valid && q->notify_pid == p->tgid)
            mq_notify_clear_locked(q);
    } else if (q->notify_valid) {
        r = -EBUSY;
    } else {
        q->notify_valid = 1;
        q->notify_kind = ev.sigev_notify;
        q->notify_signo = ev.sigev_signo;
        q->notify_value = ev.sigev_value;
        q->notify_pid = p->tgid;
        q->notify_uid = p->euid;
        mq_notify_count++;
    }
    release(&mq_lock);
    return r;
}

uint64 sys_mq_getsetattr(void) {
    int fd;
    uint64 new_addr, old_addr;
    struct mq_attr_k na, oa;
    struct mq_queue *q;

    argint(0, &fd);
    argaddr(1, &new_addr);
    argaddr(2, &old_addr);

    struct proc *p = myproc();
    memset(&na, 0, sizeof(na));
    if (new_addr != 0) {
        if (copyin(p->pagetable, (char *)&na, new_addr, sizeof(na)) < 0)
            return -EFAULT;
        if (na.mq_flags & ~(int64)O_NONBLOCK) return -EINVAL;
    }

    struct file *f = mq_fdget(fd);
    if (f == 0) return -EBADF;
    q = (struct mq_queue *)f->private_data;

    acquire(&mq_lock);
    memset(&oa, 0, sizeof(oa));
    oa.mq_maxmsg = q->maxmsg;
    oa.mq_msgsize = q->msgsize;
    oa.mq_curmsgs = q->curmsgs;
    oa.mq_flags = (f->f_flags & O_NONBLOCK) ? O_NONBLOCK : 0;
    release(&mq_lock);

    if (new_addr != 0) {
        if (na.mq_flags & O_NONBLOCK)
            f->f_flags |= O_NONBLOCK;
        else
            f->f_flags &= ~O_NONBLOCK;
    }
    if (old_addr != 0) {
        if (copyout(p->pagetable, old_addr, (char *)&oa, sizeof(oa)) < 0)
            return -EFAULT;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* /proc/sys/fs/mqueue sysctls used by mq_open01.                      */
/* ------------------------------------------------------------------ */

static int mq_sysctl_leaf(const char *path, const char **leaf) {
    static const char prefix[] = "/proc/sys/fs/mqueue/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) != 0) return 0;
    *leaf = path + sizeof(prefix) - 1;
    return 1;
}

int mq_sysctl_text(const char *path, char *buf, int cap) {
    const char *leaf;
    if (!mq_sysctl_leaf(path, &leaf)) return -1;
    if (!strcmp(leaf, "queues_max")) return snprintf(buf, cap, "%d\n", mq_queues_max);
    if (!strcmp(leaf, "msg_max")) return snprintf(buf, cap, "%d\n", mq_msg_max);
    if (!strcmp(leaf, "msgsize_max")) return snprintf(buf, cap, "%d\n", mq_msgsize_max);
    if (!strcmp(leaf, "msg_default")) return snprintf(buf, cap, "%d\n", MQ_DFLT_MSG_MAX);
    if (!strcmp(leaf, "msgsize_default"))
        return snprintf(buf, cap, "%d\n", MQ_DFLT_MSGSIZE_MAX);
    return -1;
}

int mq_sysctl_write(const char *path, const char *val) {
    const char *leaf;
    int v = 0;

    if (!mq_sysctl_leaf(path, &leaf)) return 0;
    while (*val == ' ' || *val == '\t' || *val == '\n') val++;
    if (*val < '0' || *val > '9') return 0;
    while (*val >= '0' && *val <= '9') {
        v = v * 10 + (*val - '0');
        val++;
        if (v > 16 * 1024 * 1024) return 0;
    }
    mq_init();
    if (!strcmp(leaf, "queues_max") && v > 0) mq_queues_max = v;
    else if (!strcmp(leaf, "msg_max") && v > 0) mq_msg_max = v;
    else if (!strcmp(leaf, "msgsize_max") && v > 0) mq_msgsize_max = v;
    return 0;
}

/* Drop notification registrations owned by an exiting process (Linux drops
 * the pid reference with the task). */
void mq_exit_cleanup(int tgid) {
    mq_init();
    if (__atomic_load_n(&mq_notify_count, __ATOMIC_ACQUIRE) == 0) return;
    acquire(&mq_lock);
    for (int i = 0; i < MQ_MAX_QUEUES; i++) {
        struct mq_queue *q = &mq_queues[i];
        if (q->used && q->notify_valid && q->notify_pid == tgid)
            mq_notify_clear_locked(q);
    }
    release(&mq_lock);
}
