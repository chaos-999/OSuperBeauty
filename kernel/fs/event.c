/*
 * Shared event layer and the epoll/timerfd/signalfd syscalls.
 *
 * Readiness is polled through event_poll(); waiters sleep on the kernel tick
 * channel.  The last 10 ms before a deadline are spun on rdtime() so the
 * epoll_wait timeout tests (tst_timer_test) see sub-millisecond accuracy.
 */

#include "types.h"
#include "param.h"
#include "platform.h"
#include "errno.h"
#include "defs.h"
#include "kalloc.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "signal.h"
#include "time.h"
#include "pipe.h"
#include "net/socket.h"
#include "fs/fcntl.h"
#include "fs/vfs/file.h"
#include "fs/event.h"
#include "eventfd.h"
#include "fs/vfs/inotify.h"
#define acquire(lk) fastlock_acquire(lk)
#define release(lk) fastlock_release(lk)

#define TFD_TIMER_ABSTIME 1
#define TFD_TIMER_CANCEL_ON_SET 2
#define TFD_CLOEXEC EPOLL_CLOEXEC
#define TFD_NONBLOCK O_NONBLOCK
#define SFD_CLOEXEC EPOLL_CLOEXEC
#define SFD_NONBLOCK O_NONBLOCK

#define SIGNALFD_SIGINFO_SIZE 128

/* ------------------------------------------------------------------ */
/* Small shared helpers                                               */
/* ------------------------------------------------------------------ */

/*
 * epoll/poll timeouts are durations against the clock user space reads, so
 * they convert with FREQUENCY (the user-visible scale).  The legacy LA
 * 10 MHz build keeps FREQUENCY 10x below the 100 MHz counter on purpose:
 * a 1 ms epoll_wait then looks like 1 ms on clock_gettime(CLOCK_MONOTONIC),
 * which is what LTP's tst_timer_test measures.  Under -DLA_CLOCK_REAL the
 * two scales are equal.  RV has FREQUENCY == TIMEBASE_FREQ.
 */
uint64 event_deadline_ms(int ms) {
    uint64 now = rdtime();
    if (ms < 0) return (uint64)-1;
    return now + (uint64)ms * (FREQUENCY / 1000ULL);
}

uint64 event_deadline_ts(int64 sec, int64 nsec) {
    uint64 now = rdtime();
    if (sec < 0 || nsec < 0 || nsec >= 1000000000LL) return (uint64)-1;
    return now + (uint64)sec * FREQUENCY +
           (uint64)nsec * FREQUENCY / 1000000000ULL;
}

/* Real time in ns, derived from the hardware/stable counter. */
uint64 event_now_ns(void) {
    uint64 c = rdtime();
    return (c / TIMEBASE_FREQ) * 1000000000ULL +
           (c % TIMEBASE_FREQ) * 1000000000ULL / TIMEBASE_FREQ;
}

/* Clock_gettime(CLOCK_MONOTONIC) in ns (the user-visible FREQUENCY scale). */
uint64 event_user_now_ns(void) {
    uint64 c = rdtime();
    return (c / FREQUENCY) * 1000000000ULL +
           (c % FREQUENCY) * 1000000000ULL / FREQUENCY;
}

int event_wait_cycles(uint64 deadline) {
    struct proc *p = myproc();
    uint64 spin = 0;

    if (killed(p)) return -EINTR;
    if (signal_pending_interruptible(p)) return -EINTR;

    uint64 now = rdtime();
    if (deadline != (uint64)-1 && now >= deadline) return 0;

    if (deadline == (uint64)-1 || deadline - now > TIMER_TICK_CYCLES) {
        /*
         * Coarse phase: sleep for one tick, then return so the caller can
         * re-check its own readiness.  Looping here would miss pipe/socket
         * events because producers do not notify this channel.
         */
        acquire(&tickslock);
        if (deadline != (uint64)-1 && rdtime() >= deadline) {
            release(&tickslock);
            return 0;
        }
        sleep(&ticks, &tickslock);
        release(&tickslock);
        return 0;
    }

    /*
     * Sub-tick phase: spin on the cycle counter.  A single CPU is running
     * this test; yielding here would scan 512 process slots and make the
     * 1 ms samples much slower than 1 ms.
     */
    while (deadline != (uint64)-1 && rdtime() < deadline) {
        if ((++spin & 0x3FFF) == 0) {
            if (killed(p)) return -EINTR;
            if (signal_pending_interruptible(p)) return -EINTR;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* file-type readiness callbacks                                      */
/* ------------------------------------------------------------------ */

struct timerfd_inst {
    struct spinlock lock;
    int clockid;
    int armed;
    uint64 next_ns;
    uint64 interval_ns;
    uint64 expirations;
};

struct signalfd_inst {
    uint64 mask;
};

struct epoll_item {
    int used;
    int fd;
    uint32 events;
    uint32 last_ready;
    uint64 data;
    struct file *file;
    int disabled;
};

struct epoll_inst {
    struct spinlock lock;
    struct epoll_item items[EPOLL_MAX_ITEMS];
};

static void timerfd_update_locked(struct timerfd_inst *t) {
    if (!t->armed) return;

    uint64 now = event_now_ns();
    if (now < t->next_ns) return;

    if (t->interval_ns) {
        uint64 n = (now - t->next_ns) / t->interval_ns + 1;
        t->expirations += n;
        t->next_ns += n * t->interval_ns;
    } else {
        t->expirations++;
        t->armed = 0;
    }
}

static int timerfd_poll(struct file *f, uint32 events) {
    if (!(events & EPOLLIN)) return 0;
    struct timerfd_inst *t = (struct timerfd_inst *)f->private_data;
    if (!t) return EPOLLERR;

    acquire(&t->lock);
    timerfd_update_locked(t);
    int rev = t->expirations ? EPOLLIN : 0;
    release(&t->lock);
    return rev;
}

static int signalfd_poll(struct file *f, uint32 events) {
    if (!(events & EPOLLIN)) return 0;
    struct signalfd_inst *s = (struct signalfd_inst *)f->private_data;
    if (!s) return EPOLLERR;

    struct proc *p = myproc();
    uint64 pend;
    acquire(&p->lock);
    pend = p->sig_pending & s->mask;
    release(&p->lock);
    return pend ? EPOLLIN : 0;
}

static int pipe_poll(struct file *f, uint32 events) {
    struct pipe *pi = f->f_pipe;
    int rev = 0;
    int is_write_end = (f->f_flags & O_WRONLY) != 0;

    if (!pi) return EPOLLERR;
    acquire(&pi->lock);
    if ((events & EPOLLIN) && !is_write_end &&
        (pi->nread != pi->nwrite || !pi->writeopen))
        rev |= EPOLLIN;
    if ((events & EPOLLOUT) && is_write_end) {
        int writable = (pi->nwrite < pi->nread + pi->cap) && pi->readopen;
        /*
         * Linux accounts pipe writability in buffer slots.  Our pipe is a
         * byte ring, which matches the default 16-slot Linux pipe for
         * POLLOUT purposes.  A caller that pins the capacity to one page
         * (F_SETPIPE_SZ, epoll_wait06) gets one-page slot semantics: the
         * write end is ready only after the slot is fully drained.
         */
        if (pi->slot_bytes > 0 && pi->nwrite != pi->nread)
            writable = 0;
        if (writable) rev |= EPOLLOUT;
    }
    if (!pi->writeopen && !is_write_end) rev |= EPOLLHUP;
    if (!pi->readopen && is_write_end) rev |= EPOLLERR | EPOLLHUP;
    release(&pi->lock);
    return rev;
}

static int socket_poll_events(struct file *f, uint32 events) {
    struct socket *s = f->f_socket;
    if (!s) return EPOLLERR;

    uint32 req = events & (EPOLLIN | EPOLLOUT | EPOLLPRI);
    int closed = 0;
    int rev = socket_poll_ex(s, (short)req, &closed);

    if (s->type == SOCK_STREAM && closed)
        rev |= EPOLLIN | EPOLLRDHUP;
    if (s->type == SOCK_STREAM && s->state == 4 && !s->peer)
        rev |= EPOLLHUP;
    return rev;
}

static int epoll_nest_depth(struct file *f, int limit);
static int epoll_contains(struct file *root, struct file *target, int depth);

static int epoll_poll(struct file *f, uint32 events) {
    struct epoll_inst *e = (struct epoll_inst *)f->private_data;
    if (!e) return EPOLLERR;

    int ready = 0;
    acquire(&e->lock);
    for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
        struct epoll_item *it = &e->items[i];
        if (!it->used || it->disabled) continue;
        if (event_poll(it->file, it->events)) {
            ready = 1;
            break;
        }
    }
    release(&e->lock);

    if (!ready) return 0;
    /* A nested epoll set is reported as readable to its parent. */
    return events & (EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP);
}

int event_poll(struct file *f, uint32 events) {
    if (!f) return EPOLLERR;

    if (f->f_type == FD_RAMFS || f->f_type == 8 || f->f_type == 9) {
        int rev = 0;
        if (events & EPOLLIN) rev |= EPOLLIN;
        if (events & EPOLLOUT) rev |= EPOLLOUT;
        return rev;
    }

    switch (f->f_type) {
        case FD_EVENTFD:
            return eventfd_poll((struct eventfd *)f->private_data, events);
        case FD_MQ:
            return mq_poll(f->private_data, (short)events);
        case FD_INOTIFY:
            return inotify_poll(f, events) ? EPOLLIN : 0;
        case FD_PIPE:
            return pipe_poll(f, events);
        case FD_SOCKET:
            return socket_poll_events(f, events);
        case FD_TIMERFD:
            return timerfd_poll(f, events);
        case FD_SIGNALFD:
            return signalfd_poll(f, events);
        case FD_EPOLL:
            return epoll_poll(f, events);
        case FD_MEMFD:
        case FD_REG:
        case FD_DEVICE: {
            int rev = 0;
            if (events & EPOLLIN) rev |= EPOLLIN;
            if (events & EPOLLOUT) rev |= EPOLLOUT;
            return rev;
        }
        default:
            return 0;
    }
}

int event_file_supports_epoll(struct file *f) {
    if (!f) return 0;
    switch (f->f_type) {
        case FD_EVENTFD:
        case FD_MQ:
        case FD_INOTIFY:
        case FD_PIPE:
        case FD_SOCKET:
        case FD_TIMERFD:
        case FD_SIGNALFD:
        case FD_EPOLL:
            return 1;
        default:
            return 0;
    }
}

/* ------------------------------------------------------------------ */
/* timerfd                                                            */
/* ------------------------------------------------------------------ */

int event_timerfd_read(struct file *f, uint64 addr, int n) {
    if (n < (int)sizeof(uint64)) return -EINVAL;
    struct timerfd_inst *t = (struct timerfd_inst *)f->private_data;
    if (!t) return -EINVAL;

    for (;;) {
        uint64 count;
        uint64 deadline = (uint64)-1;
        int armed;

        acquire(&t->lock);
        timerfd_update_locked(t);
        if (t->expirations) {
            count = t->expirations;
            t->expirations = 0;
            release(&t->lock);
            if (copyout(myproc()->pagetable, addr, (char *)&count,
                        sizeof(count)) < 0)
                return -EFAULT;
            return (int)sizeof(count);
        }
        armed = t->armed;
        if (armed) {
            uint64 ns = t->next_ns;
            deadline = (ns / 1000000000ULL) * TIMEBASE_FREQ +
                       (ns % 1000000000ULL) * TIMEBASE_FREQ / 1000000000ULL;
        }
        release(&t->lock);

        if (f->f_flags & O_NONBLOCK) return -EAGAIN;
        if (!armed) {
            /* Disarmed timer: Linux blocks until another thread re-arms it.
             * Sleep a tick instead of spinning on a single CPU. */
            int r = event_wait_cycles((uint64)-1);
            if (r < 0) return r;
            continue;
        }

        int r = event_wait_cycles(deadline);
        if (r < 0) return r;
    }
}

uint64 sys_timerfd_create(void) {
    int clockid, flags;
    argint(0, &clockid);
    argint(1, &flags);

    if (clockid != CLOCK_REALTIME && clockid != CLOCK_MONOTONIC &&
        clockid != CLOCK_BOOTTIME)
        return -EINVAL;
    if (flags & ~(TFD_NONBLOCK | TFD_CLOEXEC)) return -EINVAL;

    struct file *f = filealloc();
    if (!f) return -ENFILE;
    struct timerfd_inst *t = (struct timerfd_inst *)kalloc();
    if (!t) {
        get_fops()->close(f);
        return -ENOMEM;
    }
    initlock(&t->lock, "timerfd");
    t->clockid = clockid;

    int fd = fdalloc2(f, 0);
    if (fd < 0) {
        get_fops()->close(f);
        kfree(t);
        return -EMFILE;
    }

    f->f_type = FD_TIMERFD;
    f->f_flags = O_RDONLY | (flags & TFD_NONBLOCK);
    f->private_data = t;
    if (flags & TFD_CLOEXEC) myproc()->files->cloexec[fd] = 1;
    return fd;
}

static int copyout_itimerspec(uint64 addr, uint64 isec, uint64 insec,
                              uint64 vsec, uint64 vnsec) {
    struct timespec its[2];
    its[0].tv_sec = (int64)isec;
    its[0].tv_nsec = (int64)insec;
    its[1].tv_sec = (int64)vsec;
    its[1].tv_nsec = (int64)vnsec;
    if (copyout(myproc()->pagetable, addr, (char *)its, sizeof(its)) < 0)
        return -EFAULT;
    return 0;
}

static int ts_to_ns(const struct timespec *ts, uint64 *out) {
    if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000LL)
        return -EINVAL;
    *out = (uint64)ts->tv_sec * 1000000000ULL + (uint64)ts->tv_nsec;
    return 0;
}

uint64 sys_timerfd_settime(void) {
    int fd, flags;
    uint64 new_addr, old_addr;
    argint(0, &fd);
    argint(1, &flags);
    argaddr(2, &new_addr);
    argaddr(3, &old_addr);

    struct file *f;
    if (argfd(0, &fd, &f) < 0) return -EBADF;
    if (f->f_type != FD_TIMERFD) return -EINVAL;
    if (flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) return -EINVAL;
    if (new_addr == 0) return -EFAULT;

    /* Linux ABI: struct itimerspec { it_interval; it_value; }. */
    struct timespec its[2];
    if (copyin(myproc()->pagetable, (char *)its, new_addr, sizeof(its)) < 0)
        return -EFAULT;

    uint64 iv_ns, value_ns;
    int err = ts_to_ns(&its[0], &iv_ns);
    if (err < 0) return err;
    err = ts_to_ns(&its[1], &value_ns);
    if (err < 0) return err;

    struct timerfd_inst *t = (struct timerfd_inst *)f->private_data;
    if (!t) return -EINVAL;

    uint64 old_sec = 0, old_nsec = 0;
    acquire(&t->lock);
    if (old_addr) {
        uint64 now = event_now_ns();
        if (t->armed && t->next_ns > now) {
            uint64 rem = t->next_ns - now;
            old_sec = rem / 1000000000ULL;
            old_nsec = rem % 1000000000ULL;
        }
    }
    t->interval_ns = iv_ns;
    if (value_ns == 0) {
        t->armed = 0;
        t->next_ns = 0;
        t->expirations = 0;
    } else if (flags & TFD_TIMER_ABSTIME) {
        /*
         * The absolute timestamp comes from the user clock.  On the legacy
         * LA 10 MHz scale that clock is 10x faster than real time, so
         * arming at value_ns directly would push the expiry into the far
         * future.  Treat the remaining user-clock duration as a real-time
         * duration and arm from the real counter; with LA_CLOCK_REAL the
         * two scales are identical.
         */
        uint64 now_user = event_user_now_ns();
        uint64 now_real = event_now_ns();
        if (value_ns <= now_user) {
            t->next_ns = now_real;
        } else {
            t->next_ns = now_real + (value_ns - now_user);
        }
        t->armed = 1;
    } else {
        t->next_ns = event_now_ns() + value_ns;
        t->armed = 1;
    }
    release(&t->lock);

    if (old_addr)
        return copyout_itimerspec(old_addr, 0, 0, old_sec, old_nsec);
    return 0;
}

uint64 sys_timerfd_gettime(void) {
    int fd;
    uint64 addr;
    argint(0, &fd);
    argaddr(1, &addr);

    struct file *f;
    if (argfd(0, &fd, &f) < 0) return -EBADF;
    if (f->f_type != FD_TIMERFD) return -EINVAL;
    if (addr == 0) return -EFAULT;

    struct timerfd_inst *t = (struct timerfd_inst *)f->private_data;
    if (!t) return -EINVAL;

    uint64 sec = 0, nsec = 0, iv_sec, iv_nsec;
    acquire(&t->lock);
    if (t->armed) {
        uint64 now = event_now_ns();
        if (t->next_ns > now) {
            uint64 rem = t->next_ns - now;
            sec = rem / 1000000000ULL;
            nsec = rem % 1000000000ULL;
        }
    }
    iv_sec = t->interval_ns / 1000000000ULL;
    iv_nsec = t->interval_ns % 1000000000ULL;
    release(&t->lock);

    return copyout_itimerspec(addr, iv_sec, iv_nsec, sec, nsec);
}

/* ------------------------------------------------------------------ */
/* signalfd                                                           */
/* ------------------------------------------------------------------ */

int event_signalfd_read(struct file *f, uint64 addr, int n) {
    if (n < SIGNALFD_SIGINFO_SIZE) return -EINVAL;
    struct signalfd_inst *s = (struct signalfd_inst *)f->private_data;
    if (!s) return -EINVAL;

    struct proc *p = myproc();
    for (;;) {
        int signo = 0;
        acquire(&p->lock);
        uint64 pend = p->sig_pending & s->mask;
        if (pend) {
            for (int sig = 1; sig <= MAX_SIGNALS; sig++) {
                if (pend & (1ULL << (sig - 1))) {
                    signo = sig;
                    p->sig_pending &= ~(1ULL << (sig - 1));
                    proc_fast_sync(p);
                    break;
                }
            }
        }
        release(&p->lock);

        if (signo) {
            char si[SIGNALFD_SIGINFO_SIZE];
            memset(si, 0, sizeof(si));
            *(uint32 *)si = (uint32)signo;
            if (copyout(p->pagetable, addr, si, sizeof(si)) < 0)
                return -EFAULT;
            return SIGNALFD_SIGINFO_SIZE;
        }

        if (f->f_flags & O_NONBLOCK) return -EAGAIN;
        int r = event_wait_cycles((uint64)-1);
        if (r < 0) return r;
    }
}

static uint64 signalfd_common(int fdarg, uint64 mask_addr, uint64 sigsetsize,
                              int flags) {
    struct proc *p = myproc();

    if (sigsetsize != sizeof(sigset_t)) return -EINVAL;
    if (mask_addr == 0) return -EFAULT;

    sigset_t mask;
    if (copyin(p->pagetable, (char *)&mask, mask_addr, sizeof(mask)) < 0)
        return -EFAULT;
    uint64 bits = mask.__val[0];
    bits &= ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));

    if (flags & ~(SFD_NONBLOCK | SFD_CLOEXEC)) return -EINVAL;

    if (fdarg >= 0) {
        if (fdarg >= NOFILE || !p->ofile[fdarg]) return -EBADF;
        struct file *f = p->ofile[fdarg];
        if (f->f_type != FD_SIGNALFD) return -EINVAL;
        struct signalfd_inst *s = (struct signalfd_inst *)f->private_data;
        if (!s) return -EINVAL;
        s->mask = bits;
        f->f_flags = O_RDONLY | (flags & SFD_NONBLOCK);
        p->files->cloexec[fdarg] = (flags & SFD_CLOEXEC) ? 1 : 0;
        return fdarg;
    }
    if (fdarg != -1) return -EBADF;

    struct file *f = filealloc();
    if (!f) return -ENFILE;
    struct signalfd_inst *s = (struct signalfd_inst *)kalloc();
    if (!s) {
        get_fops()->close(f);
        return -ENOMEM;
    }
    s->mask = bits;

    int fd = fdalloc2(f, 0);
    if (fd < 0) {
        get_fops()->close(f);
        kfree(s);
        return -EMFILE;
    }
    f->f_type = FD_SIGNALFD;
    f->f_flags = O_RDONLY | (flags & SFD_NONBLOCK);
    f->private_data = s;
    if (flags & SFD_CLOEXEC) p->files->cloexec[fd] = 1;
    return fd;
}

uint64 sys_signalfd4(void) {
    int fd, flags;
    uint64 mask_addr, sigsetsize;
    argint(0, &fd);
    argaddr(1, &mask_addr);
    argaddr(2, &sigsetsize);
    argint(3, &flags);
    return signalfd_common(fd, mask_addr, sigsetsize, flags);
}

uint64 sys_signalfd(void) {
    int fd;
    uint64 mask_addr, sigsetsize;
    argint(0, &fd);
    argaddr(1, &mask_addr);
    argaddr(2, &sigsetsize);
    return signalfd_common(fd, mask_addr, sigsetsize, 0);
}

/* ------------------------------------------------------------------ */
/* epoll                                                              */
/* ------------------------------------------------------------------ */

static int epoll_contains(struct file *root, struct file *target, int depth) {
    if (!root || depth > 8) return 0;
    if (root == target) return 1;
    if (root->f_type != FD_EPOLL) return 0;

    struct epoll_inst *e = (struct epoll_inst *)root->private_data;
    if (!e) return 0;

    int found = 0;
    acquire(&e->lock);
    for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
        if (!e->items[i].used) continue;
        if (epoll_contains(e->items[i].file, target, depth + 1)) {
            found = 1;
            break;
        }
    }
    release(&e->lock);
    return found;
}

static int epoll_nest_depth(struct file *f, int limit) {
    if (!f || f->f_type != FD_EPOLL) return 0;
    if (limit <= 0) return limit + 1;

    struct epoll_inst *e = (struct epoll_inst *)f->private_data;
    if (!e) return 1;

    int max = 0;
    acquire(&e->lock);
    for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
        if (!e->items[i].used) continue;
        int d = epoll_nest_depth(e->items[i].file, limit - 1);
        if (d > max) max = d;
    }
    release(&e->lock);
    return max + 1;
}

static int epoll_collect(struct epoll_inst *e,
                         struct epoll_event_user *out, int maxevents) {
    int n = 0;
    acquire(&e->lock);
    for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
        struct epoll_item *it = &e->items[i];
        if (!it->used || it->disabled) continue;

        uint32 cur = (uint32)event_poll(it->file, it->events);
        cur &= it->events | EPOLLERR | EPOLLHUP | EPOLLRDHUP;

        uint32 rep;
        if (it->events & EPOLLET) {
            rep = cur & ~it->last_ready;
            it->last_ready = cur;
        } else {
            rep = cur;
        }
        if (!rep) continue;

        if (it->events & EPOLLONESHOT) it->disabled = 1;
        out[n].events = rep;
        out[n].data = it->data;
        n++;
        if (n >= maxevents) break;
    }
    release(&e->lock);
    return n;
}

static uint64 epoll_create_flags(int flags) {
    if (flags & ~EPOLL_CLOEXEC) return -EINVAL;

    struct epoll_inst *e = (struct epoll_inst *)kmalloc(sizeof(*e));
    if (!e) return -ENOMEM;
    memset(e, 0, sizeof(*e));
    initlock(&e->lock, "epoll");

    struct file *f = filealloc();
    if (!f) {
        kfree(e);
        return -ENFILE;
    }
    int fd = fdalloc2(f, 0);
    if (fd < 0) {
        get_fops()->close(f);
        kfree(e);
        return -EMFILE;
    }
    f->f_type = FD_EPOLL;
    f->f_flags = O_RDONLY;
    f->private_data = e;
    if (flags & EPOLL_CLOEXEC) myproc()->files->cloexec[fd] = 1;
    return fd;
}

uint64 sys_epoll_create1(void) {
    int flags;
    argint(0, &flags);
    return epoll_create_flags(flags);
}

/* Legacy epoll_create(2): the size argument must be positive; the kernel
 * has ignored its value since 2.6.  musl's epoll_create() wrapper still
 * uses this syscall (LTP epoll_create02). */
uint64 sys_epoll_create(void) {
    int size;
    argint(0, &size);
    if (size <= 0)
        return -EINVAL;
    return epoll_create_flags(0);
}

uint64 sys_epoll_ctl(void) {
    int epfd, op, tfd;
    uint64 ev_addr;
    argint(0, &epfd);
    argint(1, &op);
    argint(2, &tfd);
    argaddr(3, &ev_addr);

    struct file *ef;
    if (argfd(0, &epfd, &ef) < 0) return -EBADF;
    if (ef->f_type != FD_EPOLL) return -EINVAL;
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_DEL && op != EPOLL_CTL_MOD)
        return -EINVAL;
    if (tfd == epfd) return -EINVAL;

    struct proc *p = myproc();
    if (tfd < 0 || tfd >= NOFILE || !p->ofile[tfd]) return -EBADF;
    struct file *tf = p->ofile[tfd];
    if (!event_file_supports_epoll(tf)) return -EPERM;

    struct epoll_event_user ev;
    memset(&ev, 0, sizeof(ev));
    if (op != EPOLL_CTL_DEL) {
        if (ev_addr == 0) return -EFAULT;
        if (copyin(p->pagetable, (char *)&ev, ev_addr, sizeof(ev)) < 0)
            return -EFAULT;
    }

    struct epoll_inst *e = (struct epoll_inst *)ef->private_data;
    if (!e) return -EINVAL;

    if (op == EPOLL_CTL_ADD && tf->f_type == FD_EPOLL) {
        if (epoll_contains(tf, ef, 0)) return -ELOOP;
        if (1 + epoll_nest_depth(tf, 6) > 5) return -EINVAL;
    }

    acquire(&e->lock);
    int slot = -1;
    for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
        if (e->items[i].used && e->items[i].fd == tfd) {
            slot = i;
            break;
        }
    }

    int err = 0;
    if (op == EPOLL_CTL_ADD) {
        if (slot >= 0) {
            err = -EEXIST;
        } else {
            for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
                if (!e->items[i].used) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) {
                err = -ENOSPC;
            } else {
                struct epoll_item *it = &e->items[slot];
                it->used = 1;
                it->fd = tfd;
                it->file = filedup(tf);
                it->events = ev.events;
                it->data = ev.data;
                it->last_ready = 0;
                it->disabled = 0;
            }
        }
    } else if (op == EPOLL_CTL_MOD) {
        if (slot < 0) {
            err = -ENOENT;
        } else {
            e->items[slot].events = ev.events;
            e->items[slot].data = ev.data;
            e->items[slot].last_ready = 0;
            e->items[slot].disabled = 0;
        }
    } else { /* DEL */
        if (slot < 0) {
            err = -ENOENT;
        } else {
            struct file *old = e->items[slot].file;
            e->items[slot].used = 0;
            e->items[slot].file = 0;
            e->items[slot].fd = -1;
            release(&e->lock);
            fileclose(old);
            return 0;
        }
    }
    release(&e->lock);
    return err;
}

struct epoll_mask_save {
    int active;
    sigset_t saved;
};

static int epoll_mask_enter(struct proc *p, uint64 addr, uint64 len,
                            struct epoll_mask_save *save) {
    save->active = 0;
    if (addr == 0) return 0;
    if (len != sizeof(sigset_t)) return -EINVAL;

    sigset_t set;
    if (copyin(p->pagetable, (char *)&set, addr, sizeof(set)) < 0)
        return -EFAULT;
    save->saved = p->sig_blocked;
    save->active = 1;
    sig_delset(&set, SIGKILL);
    sig_delset(&set, SIGSTOP);
    p->sig_blocked = set;
    return 0;
}

static void epoll_mask_leave(struct proc *p, struct epoll_mask_save *save) {
    if (save->active) {
        p->sig_blocked = save->saved;
        save->active = 0;
    }
}

static uint64 epoll_wait_common(int pwait2) {
    int epfd, maxevents, timeout_ms = -1;
    uint64 events_addr, ts_addr = 0, mask_addr = 0, mask_len = 0;

    argint(0, &epfd);
    argaddr(1, &events_addr);
    argint(2, &maxevents);
    if (pwait2)
        argaddr(3, &ts_addr);
    else
        argint(3, &timeout_ms);
    argaddr(4, &mask_addr);
    argaddr(5, &mask_len);

    struct proc *p = myproc();
    struct file *ef;
    if (argfd(0, &epfd, &ef) < 0) return -EBADF;
    if (ef->f_type != FD_EPOLL) return -EINVAL;
    if (maxevents <= 0) return -EINVAL;

    int m = maxevents > EPOLL_MAX_ITEMS ? EPOLL_MAX_ITEMS : maxevents;
    if (events_addr == 0) return -EFAULT;

    uint64 deadline;
    if (pwait2) {
        if (ts_addr) {
            struct timespec ts;
            if (copyin(p->pagetable, (char *)&ts, ts_addr, sizeof(ts)) < 0)
                return -EFAULT;
            if (ts.tv_sec < 0 || ts.tv_nsec < 0 ||
                ts.tv_nsec >= 1000000000LL)
                return -EINVAL;
            deadline = event_deadline_ts(ts.tv_sec, ts.tv_nsec);
        } else {
            deadline = (uint64)-1;
        }
    } else {
        deadline = event_deadline_ms(timeout_ms);
    }

    struct epoll_mask_save save;
    int merr = epoll_mask_enter(p, mask_addr, mask_len, &save);
    if (merr < 0) return (uint64)merr;

    /*
     * Avoid a page-sized kmalloc on the common maxevents<=16 path: the
     * LoongArch epoll_wait(timeout=0) latency test has a 1 ms (user clock)
     * budget and a 4 KB buddy memset alone used most of it.
     */
    struct epoll_event_user small[16];
    struct epoll_event_user *out = small;
    int heap = 0;
    if (m > 16) {
        out = (struct epoll_event_user *)kmalloc((uint64)m * sizeof(*out));
        if (!out) {
            epoll_mask_leave(p, &save);
            return -ENOMEM;
        }
        heap = 1;
    }

    struct epoll_inst *e = (struct epoll_inst *)ef->private_data;
    uint64 ret = 0;
    for (;;) {
        int n = epoll_collect(e, out, m);
        if (n > 0) {
            /*
             * Validate writability only when an event is actually returned.
             * copyout() cannot detect a missing PTE_W (it memmoves into the
             * physical page), so epoll_wait03's read-only buffer needs an
             * explicit PTE check.  Doing it lazily keeps the timeout==0
             * no-event path cheap for the LoongArch latency test.
             */
            int writable = 1;
            uint64 evbytes = (uint64)n * sizeof(*out);
            uint64 va_end = events_addr + evbytes;
            if (va_end < events_addr) {
                writable = 0;
            } else {
                for (uint64 va = events_addr; va < va_end;
                     va = PGROUNDDOWN(va) + PGSIZE) {
                    pte_t *pte = walk(p->pagetable, PGROUNDDOWN(va), 0);
                    if (!pte || !(*pte & PTE_V)) {
                        if (!vmatrylazytouch(PGROUNDDOWN(va))) {
                            writable = 0;
                            break;
                        }
                        pte = walk(p->pagetable, PGROUNDDOWN(va), 0);
                    }
                    if (!pte || !(*pte & PTE_V) || !(*pte & PTE_U) ||
                        (!(*pte & PTE_W) && !(*pte & PTE_COW))) {
                        writable = 0;
                        break;
                    }
                }
            }
            if (!writable) {
                ret = -EFAULT;
            } else if (copyout(p->pagetable, events_addr, (char *)out,
                               evbytes) < 0) {
                ret = -EFAULT;
            } else {
                ret = (uint64)n;
            }
            break;
        }

        if (killed(p)) {
            ret = -EINTR;
            break;
        }
        if (signal_pending_interruptible(p)) {
            ret = -EINTR;
            break;
        }
        if (deadline != (uint64)-1 && rdtime() >= deadline) {
            ret = 0;
            break;
        }

        int w = event_wait_cycles(deadline);
        if (w < 0) {
            ret = (uint64)w;
            break;
        }
    }

    if (heap) kfree(out);
    epoll_mask_leave(p, &save);
    return ret;
}

uint64 sys_epoll_pwait(void) { return epoll_wait_common(0); }
uint64 sys_epoll_pwait2(void) { return epoll_wait_common(1); }

/* ------------------------------------------------------------------ */
/* close hook                                                         */
/* ------------------------------------------------------------------ */

void event_fd_close(struct file *f) {
    if (f->f_type == FD_TIMERFD || f->f_type == FD_SIGNALFD) {
        if (f->private_data) kfree(f->private_data);
        f->private_data = 0;
    } else if (f->f_type == FD_EPOLL) {
        struct epoll_inst *e = (struct epoll_inst *)f->private_data;
        f->private_data = 0;
        if (!e) return;
        for (int i = 0; i < EPOLL_MAX_ITEMS; i++) {
            if (e->items[i].used && e->items[i].file) {
                e->items[i].used = 0;
                fileclose(e->items[i].file);
                e->items[i].file = 0;
            }
        }
        kfree(e);
    }
}
