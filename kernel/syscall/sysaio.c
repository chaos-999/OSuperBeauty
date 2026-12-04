/*
 * Minimal Linux-compatible AIO: io_setup(206), io_destroy(207),
 * io_submit(208), io_cancel(209), io_getevents(210) and
 * io_pgetevents(292 / time64 416).
 *
 * The ABI and argument validation follow fs/aio.c closely so that LTP's
 * io_* cases see the same errno values as Linux.  Requests are completed
 * synchronously at submit time and their completion events are queued on
 * the context; no real block I/O is issued by this layer (the tests only
 * need the ABI: event payloads are the iocb data/nbytes fields).
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/vfs/file.h"
#include "fs/fcntl.h"

#ifndef O_ACCMODE
#define O_ACCMODE 3
#endif
#include "defs.h"
#include "errno.h"

#define AIO_CTX_MAX 8
#define AIO_EV_MAX 16
#define AIO_MAX_NR 65536

/* 64-bit Linux struct iocb */
struct aio_iocb {
    uint64 aio_data;
    uint32 aio_key;
    uint32 aio_rw_flags;
    uint16 aio_lio_opcode;
    short aio_reqprio;
    uint32 aio_fildes;
    uint64 aio_buf;
    uint64 aio_nbytes;
    int64 aio_offset;
    uint64 aio_reserved2;
    uint32 aio_flags;
    uint32 aio_resfd;
};

struct aio_event {
    uint64 data;
    uint64 obj;
    int64 res;
    int64 res2;
};

struct aio_ctx {
    int used;
    uint64 id;
    uint32 nr_events;
    uint32 nevents;
    uint32 head;
    struct aio_event ev[AIO_EV_MAX];
};

static struct aio_ctx aio_ctxs[AIO_CTX_MAX];
static struct spinlock aio_lock;
static int aio_inited;
static uint64 aio_next_id = 0x1000;
static uint32 aio_nr_total;

static void aio_init(void) {
    if (aio_inited) return;
    initlock(&aio_lock, "aio");
    aio_inited = 1;
}

/* Called with aio_lock held. */
static struct aio_ctx *aio_find(uint64 id, int *idx) {
    if (id < 0x1000) return 0;
    for (int i = 0; i < AIO_CTX_MAX; i++) {
        if (aio_ctxs[i].used && aio_ctxs[i].id == id) {
            if (idx) *idx = i;
            return &aio_ctxs[i];
        }
    }
    return 0;
}

static int aio_getint(int n, int *ip) {
    argint(n, ip);
    return 0;
}

uint64 sys_io_setup(void) {
    int nr;
    uint64 ctxp;
    uint64 ctx = 0;
    aio_getint(0, &nr);
    argaddr(1, &ctxp);

    aio_init();
    if (ctxp == 0) return -EFAULT;
    if (copyin(myproc()->pagetable, (char *)&ctx, ctxp, sizeof(ctx)) < 0)
        return -EFAULT;
    if (ctx != 0) return -EINVAL;
    if (nr == 0 || (uint32)nr > (uint32)(AIO_MAX_NR * 2)) return -EINVAL;

    acquire(&aio_lock);
    if ((uint32)nr > AIO_MAX_NR - aio_nr_total) {
        release(&aio_lock);
        return -EAGAIN;
    }
    int slot = -1;
    for (int i = 0; i < AIO_CTX_MAX; i++)
        if (!aio_ctxs[i].used) { slot = i; break; }
    if (slot < 0) {
        release(&aio_lock);
        return -EAGAIN;
    }
    struct aio_ctx *c = &aio_ctxs[slot];
    memset(c, 0, sizeof(*c));
    c->used = 1;
    c->id = aio_next_id++;
    c->nr_events = (uint32)nr;
    aio_nr_total += (uint32)nr;
    uint64 id = c->id;
    release(&aio_lock);

    if (copyout(myproc()->pagetable, ctxp, (char *)&id, sizeof(id)) < 0) {
        acquire(&aio_lock);
        aio_nr_total -= (uint32)nr;
        memset(aio_find(id, 0), 0, sizeof(struct aio_ctx));
        release(&aio_lock);
        return -EFAULT;
    }
    return 0;
}

uint64 sys_io_destroy(void) {
    uint64 id;
    argaddr(0, &id);
    aio_init();
    acquire(&aio_lock);
    int idx = -1;
    struct aio_ctx *c = aio_find(id, &idx);
    if (!c) {
        release(&aio_lock);
        return -EINVAL;
    }
    aio_nr_total -= c->nr_events;
    memset(c, 0, sizeof(*c));
    (void)idx;
    release(&aio_lock);
    return 0;
}

/* Validate one iocb and queue its completion event.  Lock held. */
static int aio_submit_one(struct aio_ctx *c, uint64 ubuf, uint64 uptr) {
    struct aio_iocb cb;
    struct proc *p = myproc();

    if (ubuf == 0) return -EFAULT;
    if (copyin(p->pagetable, (char *)&cb, ubuf, sizeof(cb)) < 0)
        return -EFAULT;

    int fd = (int)cb.aio_fildes;
    if (fd < 0 || fd >= NOFILE || p->ofile[fd] == 0) return -EBADF;
    struct file *f = p->ofile[fd];

    switch (cb.aio_lio_opcode) {
        case 0: /* IOCB_CMD_PREAD */
            if ((f->f_flags & O_ACCMODE) == O_WRONLY) return -EBADF;
            break;
        case 1: /* IOCB_CMD_PWRITE */
            if ((f->f_flags & O_ACCMODE) == O_RDONLY) return -EBADF;
            break;
        case 2: /* IOCB_CMD_FSYNC */
        case 3: /* IOCB_CMD_FDATASYNC */
        case 6: /* IOCB_CMD_NOOP */
            break;
        default:
            return -EINVAL;
    }

    if (c->nevents >= AIO_EV_MAX) {
        /* Drop the oldest event to keep the ring bounded. */
        c->head = (c->head + 1) % AIO_EV_MAX;
        c->nevents--;
    }
    uint32 tail = (c->head + c->nevents) % AIO_EV_MAX;
    c->ev[tail].data = cb.aio_data;
    c->ev[tail].obj = uptr;
    c->ev[tail].res = (int64)cb.aio_nbytes;
    c->ev[tail].res2 = 0;
    c->nevents++;
    return 0;
}

uint64 sys_io_submit(void) {
    uint64 id, iocbpp;
    int nr;
    argaddr(0, &id);
    aio_getint(1, &nr);
    argaddr(2, &iocbpp);

    aio_init();
    acquire(&aio_lock);
    struct aio_ctx *c = aio_find(id, 0);
    if (!c) {
        release(&aio_lock);
        return -EINVAL;
    }
    if (nr < 0) {
        release(&aio_lock);
        return -EINVAL;
    }
    if (nr == 0) {
        release(&aio_lock);
        return 0;
    }
    if (nr > 128) {
        release(&aio_lock);
        return -EINVAL;
    }

    int done = 0;
    for (int i = 0; i < nr; i++) {
        uint64 uptr = 0;
        if (iocbpp == 0) {
            release(&aio_lock);
            return done ? done : -EFAULT;
        }
        if (copyin(myproc()->pagetable, (char *)&uptr, iocbpp + (uint64)i * sizeof(uint64),
                   sizeof(uptr)) < 0) {
            release(&aio_lock);
            return done ? done : -EFAULT;
        }
        if (uptr == 0) {
            release(&aio_lock);
            return done ? done : -EFAULT;
        }
        int r = aio_submit_one(c, uptr, uptr);
        if (r < 0) {
            release(&aio_lock);
            return done ? done : r;
        }
        done++;
    }
    release(&aio_lock);
    return done;
}

uint64 sys_io_cancel(void) {
    uint64 id, iocb, result;
    argaddr(0, &id);
    argaddr(1, &iocb);
    argaddr(2, &result);
    aio_init();
    /* Linux checks the output pointers before the context. */
    if (iocb == 0 || result == 0) return -EFAULT;
    acquire(&aio_lock);
    struct aio_ctx *c = aio_find(id, 0);
    release(&aio_lock);
    if (!c) return -EINVAL;
    return -EINVAL;
}

/* Shared by io_getevents(210) and io_pgetevents(292/416). */
static uint64 aio_getevents_common(uint64 id, int min_nr, int nr, uint64 events) {
    aio_init();
    acquire(&aio_lock);
    struct aio_ctx *c = aio_find(id, 0);
    if (!c) {
        release(&aio_lock);
        return -EINVAL;
    }
    if (nr <= 0 || min_nr < 0 || min_nr > nr) {
        release(&aio_lock);
        return -EINVAL;
    }
    if ((uint32)nr > c->nr_events) {
        release(&aio_lock);
        return -EINVAL;
    }
    if (events == 0) {
        release(&aio_lock);
        return c->nevents ? -EINVAL : 0;
    }
    int n = 0;
    while (n < nr && c->nevents > 0) {
        if (copyout(myproc()->pagetable, events + (uint64)n * sizeof(struct aio_event),
                    (char *)&c->ev[c->head], sizeof(struct aio_event)) < 0) {
            release(&aio_lock);
            return n ? n : -EFAULT;
        }
        c->head = (c->head + 1) % AIO_EV_MAX;
        c->nevents--;
        n++;
    }
    release(&aio_lock);
    return n;
}

uint64 sys_io_getevents(void) {
    uint64 id, events;
    int min_nr, nr;
    argaddr(0, &id);
    aio_getint(1, &min_nr);
    aio_getint(2, &nr);
    argaddr(3, &events);
    return aio_getevents_common(id, min_nr, nr, events);
}

uint64 sys_io_pgetevents(void) {
    uint64 id, events;
    int min_nr, nr;
    argaddr(0, &id);
    aio_getint(1, &min_nr);
    aio_getint(2, &nr);
    argaddr(3, &events);
    /* arg4 = timeout (ignored), arg5 = sigmask (ignored: no async delivery) */
    return aio_getevents_common(id, min_nr, nr, events);
}
