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

void pipeclose(struct pipe *pi, int writable) {
    acquire(&pi->lock);
    if (writable) {
        pi->writeopen = 0;
        wakeup(&pi->nread);
    } else {
        pi->readopen = 0;
        wakeup(&pi->nwrite);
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

    /*
     * B82/F2: copyin() below runs with pi->lock held.  A not-present user
     * page (file-backed mmap) would demand-fault through the VFS readat
     * path, which can take the B68 cache spinlock or sleep in ext4/virtio
     * and panic with "sched locks".  Fault the buffer in first, without the
     * lock; a buffer that cannot be faulted is EFAULT (Linux semantics).
     */
    if (n > 0 && user_prefault(pr->pagetable, addr, (uint64)n) != 0)
        return -EFAULT;

    acquire(&pi->lock);
    while (i < n) {
        if (pi->readopen == 0) {
            /* Linux: writing to a broken pipe returns EPIPE and raises
             * SIGPIPE on the calling thread. */
            pr->sig_pending |= (1ULL << (SIGPIPE - 1));
            release(&pi->lock);
            return -EPIPE;
        }
        if (killed(pr) || signal_pending(pr)) {
            release(&pi->lock);
            return -EINTR;
        }
        if (pi->nwrite == pi->nread + pi->cap) {
            if (nonblock) {
                release(&pi->lock);
                return -EAGAIN;
            }
            if (pi->rwait == 1 && pi->rwaiter)
                wakeup_one(pi->rwaiter, &pi->nread);
            else if (pi->rwait)
                wakeup(&pi->nread);
            pi->wwait++;
            pi->wwaiter = pr;
            sleep(&pi->nwrite, &pi->lock);
            pi->wwait--;
            if (pi->wwaiter == pr) pi->wwaiter = 0;
        } else {
            int off = pi->nwrite % PIPESIZE;
            int chunk = n - i;
            int space = PIPESIZE - off;
            int avail = pi->nread + pi->cap - pi->nwrite;
            if (chunk > space) chunk = space;
            if (chunk > avail) chunk = avail;
            if (chunk <= 0) break;
            if (copyin(pr->pagetable, &pi->data[off], addr + i, chunk) == -1)
                break;
            pi->nwrite += chunk;
            i += chunk;
        }
    }
    if (pi->rwait == 1 && pi->rwaiter)
        wakeup_one(pi->rwaiter, &pi->nread);
    else if (pi->rwait)
        wakeup(&pi->nread);
    release(&pi->lock);

    return i;
}

int piperead(struct pipe *pi, uint64 addr, int n, int nonblock) {
    int i;
    struct proc *pr = myproc();
    char ch;

    /* B82/F2: see pipewrite().  copyout() below runs with pi->lock held. */
    if (n > 0 && user_prefault(pr->pagetable, addr, (uint64)n) != 0)
        return -1;

    acquire(&pi->lock);
    while (pi->nread == pi->nwrite && pi->writeopen) {
        if (killed(pr)) {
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
        pi->rwait++;
        pi->rwaiter = pr;
        sleep(&pi->nread, &pi->lock);
        pi->rwait--;
        if (pi->rwaiter == pr) pi->rwaiter = 0;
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
        if (copyout(pr->pagetable, addr + i, &pi->data[off], chunk) == -1)
            break;
        pi->nread += chunk;
        i += chunk;
    }
    if (pi->wwait == 1 && pi->wwaiter)
        wakeup_one(pi->wwaiter, &pi->nwrite);
    else if (pi->wwait)
        wakeup(&pi->nwrite);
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
            if (pi->rwait == 1 && pi->rwaiter)
                wakeup_one(pi->rwaiter, &pi->nread);
            else if (pi->rwait)
                wakeup(&pi->nread);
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
    if (pi->rwait == 1 && pi->rwaiter)
        wakeup_one(pi->rwaiter, &pi->nread);
    else if (pi->rwait)
        wakeup(&pi->nread);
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
    if (pi->wwait == 1 && pi->wwaiter)
        wakeup_one(pi->wwaiter, &pi->nwrite);
    else if (pi->wwait)
        wakeup(&pi->nwrite);
    release(&pi->lock);
    return i;
}