#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "futex.h"
#include "lib/list.h"
#include "errno.h"
#include "time.h"

// Global futex hash table
struct futex_bucket futex_table[FUTEX_HASHSIZE];

// Hash function for futex addresses
static uint32 futex_hash(uint64 uaddr) { return (uaddr >> 2) % FUTEX_HASHSIZE; }

// Initialize futex subsystem
void futex_init(void) {
    for (int i = 0; i < FUTEX_HASHSIZE; i++) {
        initlock(&futex_table[i].lock, "futex");
        list_init(&futex_table[i].waiters);
    }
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
        nticks = timespec_to_ticks(ts.tv_sec, ts.tv_nsec);
        timed = 1;
        deadline = absolute ? nticks : (uint64)ticks + nticks;
    }

    /*
     * Fast path: avoid taking the bucket lock when the value already
     * differs.  The authoritative check is repeated under the bucket lock
     * below; without that re-check a waker that stores the new value and
     * calls FUTEX_WAKE between this copyin and list_add() would be lost.
     */
    if (copyin(p->pagetable, (char *)&current_val, uaddr, sizeof(uint32)) < 0) {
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
    list_init(&waiter.list);

    acquire(&bucket->lock);

    /* Re-check under the hash-bucket lock (closes the lost-wakeup race). */
    if (copyin(p->pagetable, (char *)&current_val, uaddr, sizeof(uint32)) < 0) {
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

    while (!waiter.woken && p->killed == 0 && !signal_pending(p)) {
        if (!timed) {
            sleep(&waiter, &bucket->lock);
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
    if (p->killed || signal_pending(p)) return -EINTR;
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
            wakeup(waiter);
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

    if (nr_wake < 0) nr_wake = 0x7fffffff;
    if (nr_requeue < 0) nr_requeue = 0x7fffffff;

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

    return woken;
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
