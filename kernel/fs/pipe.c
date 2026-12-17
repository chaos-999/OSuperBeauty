#include "types.h"
#include "platform.h"
#include "defs.h"
#include "param.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/fcntl.h"
#include "fs/vfs/file.h"
#include "errno.h"
#include "signal.h"
#include "pipe.h"

int pipealloc(struct file **f0, struct file **f1) {
    struct pipe *pi;

    pi = 0;
    *f0 = *f1 = 0;
    if ((*f0 = filealloc()) == 0 || (*f1 = filealloc()) == 0) goto bad;
    if ((pi = (struct pipe *)kalloc()) == 0) goto bad;
    if ((pi->data = kmalloc_nz(PIPESIZE)) == 0) {
        kfree((char *)pi);
        pi = 0;
        goto bad;
    }
    pi->readopen = 1;
    pi->writeopen = 1;
    pi->nwrite = 0;
    pi->nread = 0;
    pi->slot_bytes = 0;
    pi->cap = PIPESIZE;
    pi->rwaiter = 0;
    pi->wwaiter = 0;
    pi->rwaiter0 = 0;
    pi->wwaiter0 = 0;
    initlock(&pi->lock, "pipe");
    (*f0)->f_type = FD_PIPE;
    (*f0)->f_flags = O_RDONLY;
    (*f0)->f_pipe = pi;
    (*f1)->f_type = FD_PIPE;
    (*f1)->f_flags = O_WRONLY;
    (*f1)->f_pipe = pi;
    return 0;

bad:
    if (pi) kfree((char *)pi);
    if (*f0) get_fops()->close(*f0);
    if (*f1) get_fops()->close(*f1);
    return -1;
}

/*
 * v21.45 ctx: wake the reader/writer side of a pipe.  The first sleeper on
 * a side used sleep_direct() and is reached through rwaiter0/wwaiter0; a
 * later multi-waiter wakeup() only sees hashed sleepers, so both paths are
 * needed.  wakeup_direct() itself falls back to wakeup_one() for a linked
 * (hashed) proc, so the rwait==1 case is correct for either kind.
 */
static void pipe_wake_readers(struct pipe *pi) {
    if (pi->rwait == 1 && pi->rwaiter)
        wakeup_direct(pi->rwaiter, &pi->nread);
    else if (pi->rwait > 1) {
        wakeup(&pi->nread);
        if (pi->rwaiter0)
            wakeup_direct(pi->rwaiter0, &pi->nread);
    }
}

static void pipe_wake_writers(struct pipe *pi) {
    if (pi->wwait == 1 && pi->wwaiter)
        wakeup_direct(pi->wwaiter, &pi->nwrite);
    else if (pi->wwait > 1) {
        wakeup(&pi->nwrite);
        if (pi->wwaiter0)
            wakeup_direct(pi->wwaiter0, &pi->nwrite);
    }
}

void pipeclose(struct pipe *pi, int writable) {
    acquire(&pi->lock);
    if (writable) {
        pi->writeopen = 0;
        pipe_wake_readers(pi);
    } else {
        pi->readopen = 0;
        pipe_wake_writers(pi);
    }
    if (pi->readopen == 0 && pi->writeopen == 0) {
        release(&pi->lock);
        kfree(pi->data);
        kfree((char *)pi);
    } else
        release(&pi->lock);
}

int pipewrite(struct pipe *pi, uint64 addr, int n, int nonblock) {
    int i = 0;
    struct proc *pr = myproc();

    if (n == 0) return 0;   /* Linux: zero-length write is a no-op */

    /* B82/F2: copyin() below runs with pi->lock held; an unresident user
     * page must be faulted in outside the lock.  v2256: the common resident
     * case is copied in one leaf-table walk before any prefault call, and
     * only the slow fallback releases the lock to run user_prefault(). */
    int prefaulted = 0;
    acquire(&pi->lock);
try_fast_write:
    /*
     * a13: one-shot fast path for the handover loops (lat_pipe / lat_ctx and
     * every shell pipeline).  When the whole write fits in the ring without
     * wrapping we copy once and return: no signal_pending() call, no loop
     * bookkeeping, no redundant page walk inside copyin_faulted(), and no
     * wakeup call when nobody is sleeping on the read side.  A pending
     * signal must not interrupt a write that completed without blocking
     * (POSIX), so skipping the signal check here matches Linux.
     */
    if (n > 0 && pi->readopen && !killed_fast(pr) &&
        (uint)(pi->nread + pi->cap - pi->nwrite) >= (uint)n) {
        uint off = pi->nwrite % PIPESIZE;
        if (off + (uint)n <= PIPESIZE) {
            int cr = prefaulted
                ? copyin_faulted(pr->pagetable, &pi->data[off], addr, (uint64)n)
                : copyin_resident(pr->pagetable, (char *)&pi->data[off], addr, (uint)n);
            if (cr == 0) {
                pi->nwrite += (uint)n;
                if (pi->rwait) pipe_wake_readers(pi);
                release(&pi->lock);
                return n;
            }
            if (!prefaulted) {
                release(&pi->lock);
                if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
                    return -EFAULT;
                prefaulted = 1;
                acquire(&pi->lock);
                goto try_fast_write;
            }
            /* Fall through to the historical path so a bad buffer keeps
             * exactly the old error/partial-write behaviour. */
        }
    }
    if (!prefaulted) {
        release(&pi->lock);
        if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
            return -EFAULT;
        prefaulted = 1;
        acquire(&pi->lock);
        goto try_fast_write;
    }
    while (i < n) {
        if (pi->readopen == 0) {
            /* Linux: writing to a broken pipe returns EPIPE and raises
             * SIGPIPE on the calling thread. */
            pr->sig_pending |= (1ULL << (SIGPIPE - 1));
            release(&pi->lock);
            return -EPIPE;
        }
        if (killed_fast(pr) || signal_pending(pr)) {
            release(&pi->lock);
            return -EINTR;
        }
        if (pi->nwrite == pi->nread + pi->cap) {
            if (nonblock) {
                release(&pi->lock);
                return -EAGAIN;
            }
            pipe_wake_readers(pi);
            {
                int first = (pi->wwait == 0);
                if (first) pi->wwaiter0 = pr;
                pi->wwait++;
                pi->wwaiter = pr;
                if (first)
                    sleep_direct(&pi->nwrite, &pi->lock);
                else
                    sleep(&pi->nwrite, &pi->lock);
                pi->wwait--;
                if (pi->wwaiter == pr) pi->wwaiter = 0;
                if (pi->wwaiter0 == pr) pi->wwaiter0 = 0;
            }
        } else {
            int off = pi->nwrite % PIPESIZE;
            int chunk = n - i;
            int space = PIPESIZE - off;
            int avail = pi->nread + pi->cap - pi->nwrite;
            if (chunk > space) chunk = space;
            if (chunk > avail) chunk = avail;
            if (chunk <= 0) break;
            if (copyin_faulted(pr->pagetable, &pi->data[off], addr + i, chunk) == -1)
                break;
            pi->nwrite += chunk;
            i += chunk;
        }
    }
    pipe_wake_readers(pi);
    release(&pi->lock);

    return i;
}

int piperead(struct pipe *pi, uint64 addr, int n, int nonblock) {
    int i;
    struct proc *pr = myproc();
    char ch;

    /* Linux: a zero-length read returns 0 immediately; it must not wait for
     * data to arrive (the blocking loop below would otherwise sleep here). */
    if (n == 0) return 0;

    /* B82/F2: see pipewrite().  copyout() below runs with pi->lock held.
     * v2256: try the resident single-walk copy first; only fall back to
     * user_prefault() (outside the lock) when that cannot handle the range. */
    int prefaulted = 0;
    acquire(&pi->lock);
try_fast_read:
    /*
     * a13: one-shot fast path.  Data is available and the whole chunk fits
     * without wrapping: one copyout, no blocking checks, no EOF path, and
     * copyout_faulted() skips the duplicate page walk that copyout() does.
     * Signals only matter when the read would block, which is the slow path.
     */
    if (n > 0 && pi->nread != pi->nwrite) {
        uint off = pi->nread % PIPESIZE;
        uint avail = pi->nwrite - pi->nread;
        uint chunk = (uint)n < avail ? (uint)n : avail;
        if (off + chunk <= PIPESIZE) {
            int cr = prefaulted
                ? copyout_faulted(pr->pagetable, addr, &pi->data[off], (uint64)chunk)
                : copyout_resident(pr->pagetable, addr, (const char *)&pi->data[off], chunk);
            if (cr == 0) {
                pi->nread += chunk;
                if (pi->wwait) pipe_wake_writers(pi);
                release(&pi->lock);
                return (int)chunk;
            }
            if (!prefaulted) {
                release(&pi->lock);
                if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
                    return -1;
                prefaulted = 1;
                acquire(&pi->lock);
                goto try_fast_read;
            }
            /* copyout_faulted() copies nothing when it fails, so the slow
             * path below reproduces the historical result exactly. */
        }
    }
    if (!prefaulted) {
        release(&pi->lock);
        if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
            return -1;
        prefaulted = 1;
        acquire(&pi->lock);
        goto try_fast_read;
    }
    while (pi->nread == pi->nwrite && pi->writeopen) {
        if (killed_fast(pr)) {
            release(&pi->lock);
            return -1;
        }
        if (nonblock) {
            release(&pi->lock);
            return -EAGAIN;
        }
        if (signal_pending(pr)) {
            release(&pi->lock);
            return -EINTR;
        }
        {
            int first = (pi->rwait == 0);
            if (first) pi->rwaiter0 = pr;
            pi->rwait++;
            pi->rwaiter = pr;
            if (first)
                sleep_direct(&pi->nread, &pi->lock);
            else
                sleep(&pi->nread, &pi->lock);
            pi->rwait--;
            if (pi->rwaiter == pr) pi->rwaiter = 0;
            if (pi->rwaiter0 == pr) pi->rwaiter0 = 0;
        }
    }
    for (i = 0; i < n; ) {
        if (pi->nread == pi->nwrite) break;
        int off = pi->nread % PIPESIZE;
        int chunk = n - i;
        int space = PIPESIZE - off;
        int avail = pi->nwrite - pi->nread;
        if (chunk > space) chunk = space;
        if (chunk > avail) chunk = avail;
        if (chunk <= 0) break;
        if (copyout_faulted(pr->pagetable, addr + i, &pi->data[off], chunk) == -1)
            break;
        pi->nread += chunk;
        i += chunk;
    }
    pipe_wake_writers(pi);
    release(&pi->lock);
    return i;
}

int pipewrite_kernel(struct pipe *pi, uint64 addr, int n) {
    int bytes_written = 0;
    struct proc *current_proc = myproc();

    acquire(&pi->lock);

    for (bytes_written = 0; bytes_written < n;) {
        // Check if pipe is still readable or process was killed
        if (pi->readopen == 0) {
            release(&pi->lock);
            return -EPIPE;
        }
        if (killed(current_proc)) {
            release(&pi->lock);
            return -EINTR;
        }

        // Wait if pipe buffer is full
        if (pi->nwrite == pi->nread + pi->cap) {
            pipe_wake_readers(pi);
            pi->wwait++;
            pi->wwaiter = current_proc;
            sleep(&pi->nwrite, &pi->lock);
            pi->wwait--;
            if (pi->wwaiter == current_proc) pi->wwaiter = 0;
            continue;
        }

        int off = pi->nwrite % PIPESIZE;
        int chunk = n - bytes_written;
        int space = PIPESIZE - off;
        int avail = pi->nread + pi->cap - pi->nwrite;
        if (chunk > space) chunk = space;
        if (chunk > avail) chunk = avail;
        if (chunk <= 0) break;
        memmove(&pi->data[off], (char *)addr + bytes_written, chunk);
        pi->nwrite += chunk;
        bytes_written += chunk;
    }

    // Wake up any waiting readers
    pipe_wake_readers(pi);
    release(&pi->lock);

    return bytes_written;
}

int piperead_kernel(struct pipe *pi, uint64 addr, int n) {
    int i = 0;
    struct proc *p = myproc();

    acquire(&pi->lock);
    while (pi->nread == pi->nwrite && pi->writeopen) {
        if (killed(p)) {
            release(&pi->lock);
            return -1;
        }
        pi->rwait++;
        pi->rwaiter = p;
        sleep(&pi->nread, &pi->lock);
        pi->rwait--;
        if (pi->rwaiter == p) pi->rwaiter = 0;
    }
    for (i = 0; i < n; ) {
        if (pi->nread == pi->nwrite) break;
        int off = pi->nread % PIPESIZE;
        int chunk = n - i;
        int space = PIPESIZE - off;
        int avail = pi->nwrite - pi->nread;
        if (chunk > space) chunk = space;
        if (chunk > avail) chunk = avail;
        if (chunk <= 0) break;
        memmove((char *)addr + i, &pi->data[off], chunk);
        pi->nread += chunk;
        i += chunk;
    }
    pipe_wake_writers(pi);
    release(&pi->lock);

    return i;
}