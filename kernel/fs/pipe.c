#include "types.h"
#include "platform.h"
#include "memlayout.h"
#include "defs.h"
#include "param.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/fcntl.h"
#include "fs/vfs/file.h"
#include "errno.h"
#include "signal.h"
#include "pipe.h"

/* inline spinlock fast path (see proc.h) */
#define acquire(lk) fastlock_acquire(lk)
#define release(lk) fastlock_release(lk)

static inline uint64 pipe_zc_kva(const struct zc_seg *sg) {
    uint64 pa = sg->pa;
#ifdef LOONGARCH
    pa |= DMWIN_MASK;
#endif
    return pa + sg->off;
}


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
    pi->ring_r = 0;
    pi->ring_w = 0;
    pi->zc_bytes = 0;
    pi->zq_head = 0;
    pi->zq_tail = 0;
    pi->zq_n = 0;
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

/* Try to append a large aligned user write as COW-pinned zero-copy
 * segments.  Caller holds pi->lock.  Returns bytes appended or 0. */
static int pipe_try_zc_write(struct pipe *pi, struct proc *pr, uint64 addr,
                             int n) {
#ifdef LOONGARCH
    /* LASX ring copies are cheap enough that page pin/remap overhead does
     * not pay off on the LoongArch half (measured regression). */
    (void)pi; (void)pr; (void)addr; (void)n;
    return 0;
#else
    if (addr == 0 || n < PGSIZE || n > (int)pi->cap ||
        (addr & (PGSIZE - 1)) != 0 || (n & (PGSIZE - 1)) != 0 ||
        pi->ring_r != pi->ring_w || !pi->readopen || killed_fast(pr) ||
        (uint)(pi->nread + pi->cap - pi->nwrite) < (uint)n)
        return 0;
    int np = n >> PGSHIFT;
    if (np > PIPE_ZC_Q - pi->zq_n)
        return 0;
    struct zc_seg tsegs[PIPE_ZC_Q];
    int ns = user_pin_range(pr->pagetable, addr, (uint)n, tsegs, PIPE_ZC_Q);
    if (ns != np) {
        if (ns > 0) zc_release_pages(tsegs, ns);
        return 0;
    }
    int tail = pi->zq_tail;
    for (int j = 0; j < ns; j++) {
        pi->zq[tail] = tsegs[j];
        tail++;
        if (tail == PIPE_ZC_Q) tail = 0;
    }
    pi->zq_tail = tail;
    pi->zq_n += ns;
    pi->zc_bytes += (uint)n;
    pi->nwrite += (uint)n;
    return n;
#endif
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
        uint64 zpas[PIPE_ZC_Q];
        int zn = pi->zq_n;
        for (int j = 0; j < zn; j++) {
            int qi = pi->zq_head + j;
            if (qi >= PIPE_ZC_Q) qi -= PIPE_ZC_Q;
            zpas[j] = pi->zq[qi].pa;
        }
        release(&pi->lock);
        if (zn) kfree_phys_many(zpas, zn);
        kfree(pi->data);
        kfree((char *)pi);
    } else
        release(&pi->lock);
}

int pipewrite_small(struct pipe *pi, uint64 addr, int n, int nonblock) {
    (void)nonblock;
    if (n <= 0 || n > 64) return PIPE_SMALL_MISS;
    struct proc *pr = myproc();
    acquire(&pi->lock);
    if (pi->readopen == 0 || killed_fast(pr) ||
        (uint)(pi->nread + pi->cap - pi->nwrite) < (uint)n) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    uint off = pi->ring_w & (PIPESIZE - 1);
    if (off + (uint)n > PIPESIZE) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    if (n == 1) {
        char *kp = (char *)uvm_quick_userptr(pr->pagetable, addr, 1, 0);
        if (!kp) { release(&pi->lock); return PIPE_SMALL_MISS; }
        pi->data[off] = *kp;
    } else if (copyin_resident(pr->pagetable, &pi->data[off], addr, (uint)n) != 0) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    pi->ring_w += (uint)n;
    pi->nwrite += (uint)n;
    if (pi->rwait) pipe_wake_readers(pi);
    release(&pi->lock);
    return n;
}

int piperead_small(struct pipe *pi, uint64 addr, int n, int nonblock) {
    (void)nonblock;
    if (n <= 0 || n > 64) return PIPE_SMALL_MISS;
    struct proc *pr = myproc();
    acquire(&pi->lock);
    if (pi->nread == pi->nwrite || pi->zq_n > 0) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    uint off = pi->ring_r & (PIPESIZE - 1);
    uint avail = pi->ring_w - pi->ring_r;
    uint chunk = (uint)n < avail ? (uint)n : avail;
    if (chunk == 0 || off + chunk > PIPESIZE) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    if (chunk == 1) {
        char *kp = (char *)uvm_quick_userptr(pr->pagetable, addr, 1, 1);
        if (!kp) { release(&pi->lock); return PIPE_SMALL_MISS; }
        *kp = pi->data[off];
    } else if (copyout_resident(pr->pagetable, addr, &pi->data[off], chunk) != 0) {
        release(&pi->lock);
        return PIPE_SMALL_MISS;
    }
    pi->ring_r += chunk;
    pi->nread += chunk;
    if (pi->wwait) pipe_wake_writers(pi);
    release(&pi->lock);
    return (int)chunk;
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
    /* Zero-copy large aligned write: only while the inline ring is empty
     * (zero-copy segments must stay older than any copied ring bytes). */
    if (!prefaulted && n >= PGSIZE && addr != 0) {
        int zn = pipe_try_zc_write(pi, pr, addr, n);
        if (zn > 0) {
            if (pi->rwait) pipe_wake_readers(pi);
            release(&pi->lock);
            return zn;
        }
    }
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
        uint off = pi->ring_w & (PIPESIZE - 1);
        if (off + (uint)n <= PIPESIZE) {
            if (n == 1) {
                char *kp = (char *)uvm_quick_userptr(pr->pagetable, addr, 1, 0);
                if (kp) {
                    pi->data[off] = *kp;
                    pi->ring_w++;
                    pi->nwrite++;
                    if (pi->rwait) pipe_wake_readers(pi);
                    release(&pi->lock);
                    return 1;
                }
            }
            int cr = prefaulted
                ? copyin_faulted(pr->pagetable, &pi->data[off], addr, (uint64)n)
                : copyin_resident(pr->pagetable, (char *)&pi->data[off], addr, (uint)n);
            if (cr == 0) {
                pi->ring_w += (uint)n;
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
            proc_fast_sync(pr);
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
            /* A write that blocked on a full pipe resumes here after the
             * reader drained space: retry zero-copy before falling back to
             * copying, otherwise blocked large writes starve the zc path. */
            if (pi->ring_r == pi->ring_w) {
                int zn = pipe_try_zc_write(pi, pr, addr + i, n - i);
                if (zn > 0) { i += zn; break; }
            }
            int off = pi->ring_w & (PIPESIZE - 1);
            int chunk = n - i;
            int space = PIPESIZE - off;
            int avail = pi->nread + pi->cap - pi->nwrite;
            if (chunk > space) chunk = space;
            if (chunk > avail) chunk = avail;
            if (chunk <= 0) break;
            if (copyin_faulted(pr->pagetable, &pi->data[off], addr + i, chunk) == -1)
                break;
            pi->ring_w += chunk;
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

    if (n == 0) return 0;

    int prefaulted = 0;
    acquire(&pi->lock);
    for (;;) {
        if (pi->nread != pi->nwrite) {
            int starti = 0;
            if (pi->zq_n > 0) {
                /* Fast zero-copy read: a whole number of page-aligned
                 * segments into page-aligned private pages. */
                if (addr != 0 && (addr & (PGSIZE - 1)) == 0 &&
                    n > 0 && (n & (PGSIZE - 1)) == 0 &&
                    (uint)n <= pi->zc_bytes) {
                    int np = n >> PGSHIFT;
                    if (np <= pi->zq_n) {
                        int idx = pi->zq_head;
                        int ok = 1;
                        for (int j = 0; j < np; j++) {
                            struct zc_seg *sg = &pi->zq[idx];
                            if (sg->off != 0 || sg->len != PGSIZE) {
                                ok = 0;
                                break;
                            }
                            idx++;
                            if (idx == PIPE_ZC_Q) idx = 0;
                        }
                        if (ok && user_zc_check_replace_range(pr->pagetable,
                                                              addr, (uint64)np)) {
                            uint64 pas[32];
                            int rj = 0;
                            while (rj < np) {
                                int take = np - rj;
                                if (take > 32) take = 32;
                                for (int j = 0; j < take; j++) {
                                    int qi = pi->zq_head + rj + j;
                                    if (qi >= PIPE_ZC_Q) qi -= PIPE_ZC_Q;
                                    pas[j] = pi->zq[qi].pa;
                                }
                                user_zc_do_replace_range(pr->pagetable,
                                        addr + ((uint64)rj << PGSHIFT), take, pas);
                                rj += take;
                            }
                            pi->zq_head = idx;
                            pi->zq_n -= np;
                            pi->zc_bytes -= (uint)np * PGSIZE;
                            pi->nread += (uint)np * PGSIZE;
                            if (pi->wwait) pipe_wake_writers(pi);
                            release(&pi->lock);
                            return n;
                        }
                    }
                }
                if (!prefaulted) {
                    release(&pi->lock);
                    if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
                        return -1;
                    prefaulted = 1;
                    acquire(&pi->lock);
                    continue;
                }
                int done = 0;
                uint64 fpas[32];
                int fn = 0;
                #define PIPE_ZC_FLUSH_FREE() do {                     if (fn) { kfree_phys_many(fpas, fn); fn = 0; }                 } while (0)
                while (done < n && pi->zq_n > 0) {
                    int qi = pi->zq_head;
                    struct zc_seg *sg = &pi->zq[qi];
                    if (sg->off == 0 && sg->len == PGSIZE &&
                        (uint32)(n - done) >= PGSIZE) {
                        /* Coalesce physically contiguous following pages so
                         * an unaligned destination buffer is copied with as
                         * few copyout_faulted calls as possible. */
                        uint64 run_kva = pipe_zc_kva(sg);
                        uint32 runlen = PGSIZE;
                        int run_segs = 1;
                        int idx = qi;
                        while (run_segs < pi->zq_n &&
                               runlen + PGSIZE <= (uint32)(n - done)) {
                            int nxt = idx + 1;
                            if (nxt == PIPE_ZC_Q) nxt = 0;
                            struct zc_seg *sg2 = &pi->zq[nxt];
                            if (sg2->off != 0 || sg2->len != PGSIZE) break;
                            if (pipe_zc_kva(sg2) != run_kva + runlen) break;
                            runlen += PGSIZE;
                            run_segs++;
                            idx = nxt;
                        }
                        if (copyout_faulted(pr->pagetable, addr + done,
                                            (char *)run_kva, runlen) == -1)
                            break;
                        pi->nread += runlen;
                        pi->zc_bytes -= runlen;
                        done += (int)runlen;
                        for (int j = 0; j < run_segs; j++) {
                            struct zc_seg *s2 = &pi->zq[pi->zq_head];
                            fpas[fn++] = s2->pa;
                            pi->zq_head++;
                            if (pi->zq_head == PIPE_ZC_Q) pi->zq_head = 0;
                            pi->zq_n--;
                            if (fn == 32) { kfree_phys_many(fpas, fn); fn = 0; }
                        }
                        continue;
                    }
                    uint32 take = sg->len;
                    if (take > (uint32)(n - done)) take = (uint32)(n - done);
                    if (copyout_faulted(pr->pagetable, addr + done,
                                        (char *)pipe_zc_kva(sg), take) == -1)
                        break;
                    pi->nread += take;
                    pi->zc_bytes -= take;
                    done += (int)take;
                    if (take == sg->len) {
                        fpas[fn++] = sg->pa;
                        pi->zq_head++;
                        if (pi->zq_head == PIPE_ZC_Q) pi->zq_head = 0;
                        pi->zq_n--;
                        if (fn == 32) { kfree_phys_many(fpas, fn); fn = 0; }
                    } else {
                        sg->off += take;
                        sg->len -= take;
                    }
                }
                PIPE_ZC_FLUSH_FREE();
                #undef PIPE_ZC_FLUSH_FREE
                if (pi->wwait) pipe_wake_writers(pi);
                if (done >= n || pi->zq_n > 0 || pi->ring_r == pi->ring_w) {
                    release(&pi->lock);
                    return done;
                }
                starti = done;
                /* Ring bytes remain after the drained zc segment(s):
                 * continue below with prefaulted already set. */
            }
            if (!prefaulted) {
                if (pi->ring_r != pi->ring_w) {
                    uint off = pi->ring_r & (PIPESIZE - 1);
                    uint avail = pi->ring_w - pi->ring_r;
                    uint chunk = (uint)n < avail ? (uint)n : avail;
                    if (off + chunk <= PIPESIZE) {
                        if (chunk == 1) {
                            char *kp = (char *)uvm_quick_userptr(pr->pagetable, addr, 1, 1);
                            if (kp) {
                                *kp = pi->data[off];
                                pi->ring_r++;
                                pi->nread++;
                                if (pi->wwait) pipe_wake_writers(pi);
                                release(&pi->lock);
                                return 1;
                            }
                        }
                        int cr = copyout_resident(pr->pagetable, addr,
                                                  (const char *)&pi->data[off], chunk);
                        if (cr == 0) {
                            pi->ring_r += chunk;
                            pi->nread += chunk;
                            if (pi->wwait) pipe_wake_writers(pi);
                            release(&pi->lock);
                            return (int)chunk;
                        }
                    }
                }
                /* Non-resident / wrapped / COW buffer: prefault outside the
                 * lock, then take the historical per-chunk path. */
                release(&pi->lock);
                if (user_prefault(pr->pagetable, addr, (uint64)n) != 0)
                    return -1;
                prefaulted = 1;
                acquire(&pi->lock);
                continue;
            }
            for (i = starti; i < n; ) {
                if (pi->ring_r == pi->ring_w) break;
                int off = pi->ring_r & (PIPESIZE - 1);
                int chunk = n - i;
                int space = PIPESIZE - off;
                int avail = pi->ring_w - pi->ring_r;
                if (chunk > space) chunk = space;
                if (chunk > avail) chunk = avail;
                if (chunk <= 0) break;
                if (copyout_faulted(pr->pagetable, addr + i, &pi->data[off], chunk) == -1)
                    break;
                pi->ring_r += chunk;
                pi->nread += chunk;
                i += chunk;
            }
            if (pi->wwait) pipe_wake_writers(pi);
            release(&pi->lock);
            return i;
        }
        if (pi->writeopen == 0) break;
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
    if (pi->wwait) pipe_wake_writers(pi);
    release(&pi->lock);
    return 0;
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

        int off = pi->ring_w & (PIPESIZE - 1);
        int chunk = n - bytes_written;
        int space = PIPESIZE - off;
        int avail = pi->nread + pi->cap - pi->nwrite;
        if (chunk > space) chunk = space;
        if (chunk > avail) chunk = avail;
        if (chunk <= 0) break;
        memmove(&pi->data[off], (char *)addr + bytes_written, chunk);
        pi->ring_w += chunk;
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
        if (pi->zq_n > 0) {
            struct zc_seg *sg = &pi->zq[pi->zq_head];
            uint32 take = sg->len;
            if (take > (uint32)(n - i)) take = (uint32)(n - i);
            memmove((char *)addr + i, (char *)pipe_zc_kva(sg), take);
            pi->nread += take;
            pi->zc_bytes -= take;
            i += (int)take;
            if (take == sg->len) {
                uint64 pa = sg->pa;
                pi->zq_head++;
                if (pi->zq_head == PIPE_ZC_Q) pi->zq_head = 0;
                pi->zq_n--;
                kfree_phys_many(&pa, 1);
            } else {
                sg->off += take;
                sg->len -= take;
            }
            continue;
        }
        if (pi->ring_r == pi->ring_w) break;
        int off = pi->ring_r & (PIPESIZE - 1);
        int chunk = n - i;
        int space = PIPESIZE - off;
        int avail = pi->ring_w - pi->ring_r;
        if (chunk > space) chunk = space;
        if (chunk > avail) chunk = avail;
        if (chunk <= 0) break;
        memmove((char *)addr + i, &pi->data[off], chunk);
        pi->ring_r += chunk;
        pi->nread += chunk;
        i += chunk;
    }
    pipe_wake_writers(pi);
    release(&pi->lock);

    return i;
}