#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "futex.h"
#include "lib/list.h"
#include "kalloc.h"
#include "errno.h"
#include "time.h"

/* a80: inline the lock fast path in the futex bucket wait/wake loops. */
#define acquire(lk) fastlock_acquire(lk)
#define release(lk) fastlock_release(lk)

// Global futex hash table
struct futex_bucket futex_table[FUTEX_HASHSIZE];

// Hash function for futex addresses
static uint32 futex_hash(uint64 uaddr) { return (uaddr >> 2) % FUTEX_HASHSIZE; }

/* Inline copy of signal_pending() for the futex wait loops: avoids an
 * out-of-line call on every wait/interrupt check (identical expression). */
static inline int futex_sig_pending(struct proc *p) {
    return (p->sig_pending & ~p->sig_blocked.__val[0]) != 0;
}

/*
 * Absolute futex deadlines are expressed in the caller's clock
 * (CLOCK_MONOTONIC / CLOCK_REALTIME == rdtime()/FREQUENCY), not in the
 * kernel's real-time timebase.  The legacy LA build deliberately runs that
 * clock 10x faster than wall time (FREQUENCY 10 MHz vs TIMEBASE_FREQ
 * 100 MHz); using timespec_to_ticks() there produced a deadline ten times
 * too far away and futex_wait_bitset()/futex_waitv() hung until the test
 * watchdog.  Relative FUTEX_WAIT timeouts stay on timespec_to_ticks():
 * they are durations.  Under -DLA_CLOCK_REAL both scales are equal.
 */
static uint64 futex_abs_ticks(int64 sec, int64 nsec) {
    uint64 cycles;
    if (sec < 0) sec = 0;
    if (nsec < 0) nsec = 0;
    cycles = (uint64)sec * FREQUENCY + (uint64)nsec * FREQUENCY / 1000000000ULL;
    return (cycles + TIMER_TICK_CYCLES - 1) / TIMER_TICK_CYCLES;
}

// Initialize futex subsystem
void futex_init(void) {
    for (int i = 0; i < FUTEX_HASHSIZE; i++) {
        initlock(&futex_table[i].lock, "futex");
        list_init(&futex_table[i].waiters);
    }
}

/*
 * Read the 32-bit futex word.  An aligned word on a resident page is read
 * straight through its kernel mapping; otherwise fall back to copyin() so
 * lazy/COW/error semantics stay identical.  *kp is set to the direct
 * pointer when available so the under-lock re-check skips a second walk.
 */
static int futex_get_u32(pagetable_t pt, uint64 uaddr, uint32 *out,
                         volatile uint32 **kp) {
    if ((uaddr & 3) == 0) {
        volatile uint32 *q = (volatile uint32 *)uvm_quick_userptr(pt, uaddr, 4, 0);
        if (q) {
            *out = *q;
            if (kp) *kp = q;
            return 0;
        }
    }
    if (kp) *kp = 0;
    return copyin(pt, (char *)out, uaddr, sizeof(uint32));
}

/*
 * Common futex wait.  Linux ABI: return 0 on wake, -EAGAIN if *uaddr != val,
 * -EINTR when interrupted, -EFAULT on bad user address, -EINVAL for a zero
 * bitset.  glibc aborts with "The futex facility returned an unexpected
 * error code" if it sees anything else (e.g. the old -1/EPERM).
 */
static uint64 futex_wait_common(uint64 uaddr, uint32 val, uint32 bitset, uint64 timeout_uaddr,
                                int absolute) {
    struct proc *p = myproc();
    uint32 bucket_id = futex_hash(uaddr);
    struct futex_bucket *bucket = &futex_table[bucket_id];
    struct futex_waiter waiter;
    uint32 current_val;
    uint64 deadline = 0;
    int timed = 0, timedout = 0;

    if (bitset == 0) return -EINVAL;

    /*
     * Linux ABI: FUTEX_WAIT's timeout is relative, FUTEX_WAIT_BITSET's is
     * absolute (CLOCK_MONOTONIC, or CLOCK_REALTIME with
     * FUTEX_CLOCK_REALTIME).  This kernel's CLOCK_REALTIME and CLOCK_MONOTONIC
     * are both rdtime()-based and start at boot, so an absolute timespec
     * converts directly onto the boot-relative tick counter.  A zero timeout
     * must expire immediately (musl's sem_timedwait passes {0,0} when the
     * absolute deadline is already in the past).
     */
    if (timeout_uaddr) {
        struct timespec ts;
        uint64 nticks;
        if (copyin(p->pagetable, (char *)&ts, timeout_uaddr, sizeof(ts)) < 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -EINVAL;
        nticks = absolute ? futex_abs_ticks(ts.tv_sec, ts.tv_nsec)
                          : timespec_to_ticks(ts.tv_sec, ts.tv_nsec);
        timed = 1;
        deadline = absolute ? nticks : (uint64)ticks + nticks;
    }

    /*
     * Fast path: avoid taking the bucket lock when the value already
     * differs.  The authoritative check is repeated under the bucket lock
     * below; without that re-check a waker that stores the new value and
     * calls FUTEX_WAKE between this copyin and list_add() would be lost.
     */
    volatile uint32 *ukp = 0;
    if (futex_get_u32(p->pagetable, uaddr, &current_val, &ukp) < 0) {
        return -EFAULT;
    }
    if (current_val != val) {
        return -EAGAIN;
    }

    waiter.uaddr = uaddr;
    waiter.p = p;
    waiter.val = val;
    waiter.bitset = bitset;
    waiter.woken = 0;
    /* list_add() below overwrites both links; list_init() was redundant. */

    acquire(&bucket->lock);

    /* Re-check under the hash-bucket lock (closes the lost-wakeup race). */
    if (ukp) {
        current_val = *ukp;
    } else if (copyin(p->pagetable, (char *)&current_val, uaddr, sizeof(uint32)) < 0) {
        release(&bucket->lock);
        return -EFAULT;
    }
    if (current_val != val) {
        release(&bucket->lock);
        return -EAGAIN;
    }

    /* An already-expired deadline must not sleep (Linux returns ETIMEDOUT). */
    if (timed && (int64)(deadline - (uint64)ticks) <= 0) {
        release(&bucket->lock);
        return -ETIMEDOUT;
    }

    list_add(&waiter.list, &bucket->waiters);

    while (!waiter.woken && p->killed == 0 && !futex_sig_pending(p)) {
        if (!timed) {
            /* v2211: the bucket lock is the channel lock; use the same
             * direct sleep/wake scheme as pipes (no wait-hash insert/remove
             * and no per-waiter p->lock round trip on every futex hop). */
            sleep_direct(&waiter, &bucket->lock);
            continue;
        }
        if ((int64)(deadline - (uint64)ticks) <= 0) {
            timedout = 1;
            break;
        }
        /*
         * Timed wait: clockintr() does wakeup(&ticks) every tick, so sleeping
         * on &ticks gives us a deadline wakeup without touching the timer
         * code.  The waiter stays linked in the futex bucket; a concurrent
         * FUTEX_WAKE marks it woken and the next tick notices it (<=10 ms,
         * only for waits that supplied a timeout).
         */
        release(&bucket->lock);
        acquire(&tickslock);
        if (!waiter.woken && (int64)(deadline - (uint64)ticks) > 0)
            sleep(&ticks, &tickslock);
        release(&tickslock);
        acquire(&bucket->lock);
    }

    list_del(&waiter.list);
    release(&bucket->lock);

    if (timedout) return -ETIMEDOUT;
    /* A waiter that FUTEX_WAKE removed must report success even if an
     * unrelated signal became pending in the same window (Linux checks
     * the wakeup first; clone08's CLONE_CHILD_CLEARTID join saw EINTR). */
    if (waiter.woken) return 0;
    if (p->killed || futex_sig_pending(p)) return -EINTR;
    return 0;
}

uint64 futex_wait(uint64 uaddr, uint32 val) {
    return futex_wait_common(uaddr, val, FUTEX_BITSET_MATCH_ANY, 0, 0);
}

uint64 futex_wait_bitset(uint64 uaddr, uint32 val, uint32 bitset) {
    return futex_wait_common(uaddr, val, bitset, 0, 0);
}

uint64 futex_wait_to(uint64 uaddr, uint32 val, uint64 timeout_uaddr) {
    return futex_wait_common(uaddr, val, FUTEX_BITSET_MATCH_ANY, timeout_uaddr, 0);
}

uint64 futex_wait_bitset_to(uint64 uaddr, uint32 val, uint32 bitset, uint64 timeout_uaddr,
                            int absolute) {
    return futex_wait_common(uaddr, val, bitset, timeout_uaddr, absolute);
}

static uint64 futex_wake_common(uint64 uaddr, int nr_wake, uint32 bitset) {
    uint32 bucket_id = futex_hash(uaddr);
    struct futex_bucket *bucket = &futex_table[bucket_id];
    struct futex_waiter *waiter;
    struct list_head *pos, *next;
    int woken = 0;

    if (bitset == 0) return -EINVAL;
    if (nr_wake <= 0) return 0;
    /* v2215: empty-bucket lockless fast path (safe: a waiter that adds
     * after this check re-reads the futex word under the lock and sees the
     * changed value). */
    if (bucket->waiters.next == &bucket->waiters) return 0;

    acquire(&bucket->lock);

    for (pos = bucket->waiters.next; pos != &bucket->waiters && woken < nr_wake; pos = next) {
        next = pos->next;
        waiter = container_of(pos, struct futex_waiter, list);

        /*
         * Only a still-sleeping waiter may consume one unit of the nr_wake
         * budget.  A woken waiter stays linked until it runs and removes
         * itself (see list_del() in futex_wait_common), so without the
         * !woken test repeated FUTEX_WAKE(1) calls keep selecting the same
         * head entry and silently drop the wakeups of other sleepers.
         */
        if (waiter->uaddr == uaddr && (waiter->bitset & bitset) && !waiter->woken) {
            waiter->woken = 1;
            wakeup_direct(waiter->p, waiter);
            woken++;
        }
    }

    release(&bucket->lock);
    return woken;
}

uint64 futex_wake(uint64 uaddr, int nr_wake) {
    return futex_wake_common(uaddr, nr_wake, FUTEX_BITSET_MATCH_ANY);
}

/*
 * FUTEX_REQUEUE / FUTEX_CMP_REQUEUE.
 *
 * musl's condvar broadcast handoff ("requeue the next cond waiter onto the
 * mutex's futex word") needs this: without it the chain drops wakeups and a
 * 3-waiter pthread_cond broadcast hangs forever.  glibc's condvars use
 * FUTEX_CMP_REQUEUE and FUTEX_WAKE_OP too.
 *
 * Wake up to nr_wake waiters on uaddr, then move up to nr_requeue of the
 * remaining waiters to uaddr2.  Because the hash bucket is derived from the
 * address, a moved waiter must change buckets; both bucket locks are taken
 * in address order to avoid ABBA deadlocks.
 */
static uint64 futex_requeue_common(uint64 uaddr, int nr_wake, int nr_requeue, uint64 uaddr2,
                                   int cmp, uint32 cmpval) {
    struct futex_bucket *b1 = &futex_table[futex_hash(uaddr)];
    struct futex_bucket *b2 = &futex_table[futex_hash(uaddr2)];
    struct futex_waiter *waiter;
    struct list_head *pos, *next;
    uint32 cur;
    int woken = 0, requeued = 0;

    /* Linux rejects negative wake/requeue counts; the old clamp silently
     * accepted FUTEX_CMP_REQUEUE(1, -1) that LTP futex_cmp_requeue02
     * expects to fail with EINVAL. */
    if (nr_wake < 0 || nr_requeue < 0) return -EINVAL;

    if (b1 == b2) {
        acquire(&b1->lock);
    } else if (b1 < b2) {
        acquire(&b1->lock);
        acquire(&b2->lock);
    } else {
        acquire(&b2->lock);
        acquire(&b1->lock);
    }

    /* FUTEX_CMP_REQUEUE: the comparison is part of the atomic operation. */
    if (cmp) {
        if (copyin(myproc()->pagetable, (char *)&cur, uaddr, sizeof(cur)) < 0) {
            if (b1 == b2) {
                release(&b1->lock);
            } else {
                release(&b1->lock);
                release(&b2->lock);
            }
            return -EFAULT;
        }
        if (cur != cmpval) {
            if (b1 == b2) {
                release(&b1->lock);
            } else {
                release(&b1->lock);
                release(&b2->lock);
            }
            return -EAGAIN;
        }
    }

    for (pos = b1->waiters.next; pos != &b1->waiters; pos = next) {
        next = pos->next;
        waiter = container_of(pos, struct futex_waiter, list);
        if (waiter->uaddr != uaddr || waiter->woken) continue;
        if (woken < nr_wake) {
            waiter->woken = 1;
            wakeup(waiter);
            woken++;
        } else if (requeued < nr_requeue) {
            if (b1 != b2) {
                /*
                 * list_del() NULLs the node links; list_add() then relinks
                 * it on the target bucket.  The waiter is asleep, so nobody
                 * else touches its node concurrently.
                 */
                list_del(&waiter->list);
                waiter->uaddr = uaddr2;
                list_add(&waiter->list, &b2->waiters);
            } else {
                waiter->uaddr = uaddr2;
            }
            requeued++;
        } else {
            break;
        }
    }

    if (b1 == b2) {
        release(&b1->lock);
    } else {
        release(&b1->lock);
        release(&b2->lock);
    }

    return woken + requeued;
}

uint64 futex_requeue(uint64 uaddr, int nr_wake, int nr_requeue, uint64 uaddr2) {
    return futex_requeue_common(uaddr, nr_wake, nr_requeue, uaddr2, 0, 0);
}

uint64 futex_cmp_requeue(uint64 uaddr, int nr_wake, int nr_requeue, uint64 uaddr2,
                         uint32 cmpval) {
    return futex_requeue_common(uaddr, nr_wake, nr_requeue, uaddr2, 1, cmpval);
}

uint64 futex_wake_bitset(uint64 uaddr, int nr_wake, uint32 bitset) {
    return futex_wake_common(uaddr, nr_wake, bitset);
}

/*
 * FUTEX_WAITV (asm-generic 449): wait on up to 128 futex words and return
 * the index of the first one that was woken.
 *
 * The generic futex waiter is embedded in a per-call array and linked into
 * the ordinary hash buckets, so FUTEX_WAKE from another thread finds it.
 * The sleeping process parks on the global tick channel and rescans the
 * array every tick; this keeps the multi-address wakeup path independent of
 * any per-waiter sleep channel (a wakeup() aimed at a single waiter cannot
 * lose the multi-futex event, it only costs up to one 10 ms tick of
 * latency).
 */
uint64 futex_waitv(uint64 waiters, uint32 nr_futexes, uint32 flags, uint64 timeout_uaddr,
                   int clockid) {
    struct proc *p = myproc();
    struct futex_waiter *ws;
    uint64 ret = 0;
    uint64 deadline = 0;
    int timed = 0, wake_index = -1;

    (void)flags;
    (void)clockid;

    if (nr_futexes == 0 || nr_futexes > FUTEX_WAITV_MAX) return -EINVAL;

    if (timeout_uaddr) {
        struct timespec ts;
        if (copyin(p->pagetable, (char *)&ts, timeout_uaddr, sizeof(ts)) < 0)
            return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
            return -EINVAL;
        deadline = futex_abs_ticks(ts.tv_sec, ts.tv_nsec);
        timed = 1;
    }

    ws = (struct futex_waiter *)kmalloc(sizeof(*ws) * (uint64)nr_futexes);
    if (ws == 0) return -ENOMEM;
    memset(ws, 0, sizeof(*ws) * (uint64)nr_futexes);

    /* Validate every entry before any waiter becomes visible ABI-wide. */
    for (uint32 i = 0; i < nr_futexes; i++) {
        struct futex_waitv_user wv;
        uint32 cur;

        if (copyin(p->pagetable, (char *)&wv,
                   waiters + (uint64)i * sizeof(wv), sizeof(wv)) < 0) {
            ret = -EFAULT;
            goto out_free;
        }
        if (!(wv.flags & FUTEX_32) ||
            (wv.flags & ~(uint32)(FUTEX_32 | FUTEX_PRIVATE_FLAG))) {
            ret = -EINVAL;
            goto out_free;
        }
        if (wv.uaddr & 3) {
            ret = -EINVAL;
            goto out_free;
        }
        /* Linux cannot have a mapping at address 0 (mmap_min_addr); the
         * LTP futex_waitv01 NULL-address case expects EFAULT.  This kernel's
         * lazy-touch path can make copyin(0) succeed, so reject it here. */
        if (wv.uaddr == 0) {
            ret = -EFAULT;
            goto out_free;
        }
        if (copyin(p->pagetable, (char *)&cur, wv.uaddr, sizeof(cur)) < 0) {
            ret = -EFAULT;
            goto out_free;
        }
        if (cur != (uint32)wv.val) {
            ret = -EAGAIN;
            goto out_free;
        }

        ws[i].uaddr = wv.uaddr;
        ws[i].p = p;
        ws[i].val = (uint32)wv.val;
        ws[i].bitset = FUTEX_BITSET_MATCH_ANY;
        ws[i].woken = 0;
    }

    for (uint32 i = 0; i < nr_futexes; i++) {
        struct futex_bucket *b = &futex_table[futex_hash(ws[i].uaddr)];
        acquire(&b->lock);
        list_add(&ws[i].list, &b->waiters);
        release(&b->lock);
    }

    for (;;) {
        for (uint32 i = 0; i < nr_futexes; i++) {
            if (ws[i].woken) {
                wake_index = (int)i;
                break;
            }
        }
        if (wake_index >= 0) break;

        if (timed && (int64)(deadline - (uint64)ticks) <= 0) {
            ret = -ETIMEDOUT;
            break;
        }
        if (p->killed || futex_sig_pending(p)) {
            ret = -EINTR;
            break;
        }

        acquire(&tickslock);
        if (!timed || (int64)(deadline - (uint64)ticks) > 0)
            sleep(&ticks, &tickslock);
        release(&tickslock);
    }

    /* Unlink every waiter from the bucket that currently owns it.  A
     * concurrent requeue may change uaddr and move the node, so re-check
     * the hash after taking the lock and retry if the target changed. */
    for (uint32 i = 0; i < nr_futexes; i++) {
        for (;;) {
            struct futex_bucket *b = &futex_table[futex_hash(ws[i].uaddr)];
            acquire(&b->lock);
            if (b != &futex_table[futex_hash(ws[i].uaddr)]) {
                release(&b->lock);
                continue;
            }
            ws[i].woken = 1;
            list_del(&ws[i].list);
            release(&b->lock);
            break;
        }
    }

    if (wake_index >= 0) ret = (uint64)wake_index;

out_free:
    kfree(ws);
    return ret;
}
