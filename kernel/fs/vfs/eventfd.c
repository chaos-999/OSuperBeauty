#include "types.h"
#include "platform.h"
#include "param.h"
#include "defs.h"
#include "errno.h"
#include "eventfd.h"
#include "poll.h"
#include "proc/proc.h"
#include "signal.h"

/*
 * eventfd(2): an anonymous 64-bit counter with read/write/poll semantics.
 *
 * All state lives in struct eventfd, shared by every descriptor that refers
 * to the same open file (dup/fork share struct file, so they share this).
 * Readers and writers sleep on &ev->count; every state transition wakes the
 * channel so blocked readers see a non-zero counter and blocked writers see
 * room for their increment.
 */

struct eventfd *eventfd_alloc(uint32 initval, int flags) {
    struct eventfd *ev = (struct eventfd *)kalloc();
    if (ev == 0) return 0;
    memset(ev, 0, sizeof(*ev));
    initlock(&ev->lock, "eventfd");
    ev->count = (uint64)initval;
    ev->semaphore = (flags & EFD_SEMAPHORE) != 0;
    return ev;
}

void eventfd_free(struct eventfd *ev) {
    if (ev == 0) return;
    /* Wake anyone still parked on the counter before the memory goes away.
     * The last file reference cannot normally be closed while a reader holds
     * an fd, but fork/dup races make the wakeup cheap insurance. */
    wakeup(&ev->count);
    kfree(ev);
}

static int eventfd_signal(struct proc *p) {
    return killed(p) || signal_pending(p);
}

int eventfd_read(struct eventfd *ev, uint64 addr, int n, int nonblock) {
    struct proc *p = myproc();
    uint64 val;

    if (n < (int)sizeof(uint64)) return -EINVAL;

    acquire(&ev->lock);
    while (ev->count == 0) {
        if (nonblock) {
            release(&ev->lock);
            return -EAGAIN;
        }
        if (eventfd_signal(p)) {
            release(&ev->lock);
            return -EINTR;
        }
        sleep(&ev->count, &ev->lock);
    }

    if (ev->semaphore) {
        val = 1;
        ev->count--;
    } else {
        val = ev->count;
        ev->count = 0;
    }
    release(&ev->lock);

    /* A read may have made room for a blocked writer. */
    wakeup(&ev->count);

    if (copyout(p->pagetable, addr, (char *)&val, sizeof(val)) < 0)
        return -EFAULT;
    return (int)sizeof(uint64);
}

int eventfd_write(struct eventfd *ev, uint64 addr, int n, int nonblock) {
    struct proc *p = myproc();
    uint64 val;

    if (n < (int)sizeof(uint64)) return -EINVAL;
    if (copyin(p->pagetable, (char *)&val, addr, sizeof(val)) < 0)
        return -EFAULT;
    /* Linux rejects attempting to write UINT64_MAX outright (that value is
     * reserved for the overflow state produced by kernel-internal users). */
    if (val == (uint64)-1) return -EINVAL;
    if (val == 0) return (int)sizeof(uint64);

    acquire(&ev->lock);
    while (EVENTFD_COUNTER_MAX - ev->count < val) {
        if (nonblock) {
            release(&ev->lock);
            return -EAGAIN;
        }
        if (eventfd_signal(p)) {
            release(&ev->lock);
            return -EINTR;
        }
        sleep(&ev->count, &ev->lock);
    }
    ev->count += val;
    release(&ev->lock);

    /* Wake blocked readers (and other writers waiting for room). */
    wakeup(&ev->count);
    return (int)sizeof(uint64);
}

int eventfd_poll(struct eventfd *ev, short events) {
    int revents = 0;

    acquire(&ev->lock);
    if (events & POLLIN) {
        if (ev->count > 0) revents |= POLLIN;
        if (ev->count == (uint64)-1) revents |= POLLERR;
    }
    if ((events & POLLOUT) && ev->count < EVENTFD_COUNTER_MAX)
        revents |= POLLOUT;
    release(&ev->lock);

    return revents;
}
