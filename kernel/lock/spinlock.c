// Mutual exclusion spin locks.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include <lock/lock.h>
#include "platform.h"
#include <proc/proc.h>
#include "defs.h"

void initlock(struct spinlock *lk, char *name) {
    lk->name = name;
    lk->locked = 0;
    lk->cpu = 0;
}

// Acquire the lock.
// Loops (spins) until the lock is acquired.
void acquire(struct spinlock *lk) {
    /* a21: open-coded push_off() with a single cpu lookup.  The holding()
     * diagnostic is dropped from the hot path (sched() still checks
     * holding(&p->lock), which only needs lk->cpu + lk->locked). */
    struct cpu *c = mycpu();
    int old = kernel_ie;   /* mirror is always 0 or 1 */
    if (old) {
#ifdef RISCV
        asm volatile("csrci sstatus, 2" ::: "memory");
#else
        w_csr_crmd(r_csr_crmd() & ~CSR_CRMD_IE);
#endif
        kernel_ie = 0;
    }
    if (c->noff == 0) c->intena = old;
    c->noff += 1;

    // On RISC-V, sync_lock_test_and_set turns into an atomic swap:
    //   a5 = 1
    //   s1 = &lk->locked
    //   amoswap.w.aq a5, a5, (s1)
    while (__sync_lock_test_and_set(&lk->locked, 1) != 0);

    // __sync_lock_test_and_set already carries acquire semantics
    // (RISC-V amoswap.w.aq / LoongArch amswap_db.w); the explicit
    // __sync_synchronize() that used to follow it emitted a second,
    // redundant full fence.
    // Record info about lock acquisition for holding() and debugging.
    lk->cpu = c;
}

// Release the lock.
void release(struct spinlock *lk) {
    /* a21: no need to clear lk->cpu: holding() checks lk->locked first and
     * the next acquire() overwrites it before setting locked. */
    // Release the lock with release semantics (RISC-V emits fence rw,w
    // before the store; LoongArch amswap_db.w is already a full barrier).
    // The extra __sync_synchronize() that used to precede it was a second
    // full fence.
    __sync_lock_release(&lk->locked);

    struct cpu *c = mycpu();
    c->noff -= 1;
    if (c->noff == 0 && c->intena) intr_on();
}

// Check whether this cpu is holding the lock.
// Interrupts must be off.
int holding(struct spinlock *lk) {
    int r;
    r = (lk->locked && lk->cpu == mycpu());
    return r;
}

// push_off/pop_off are like intr_off()/intr_on() except that they are matched:
// it takes two pop_off()s to undo two push_off()s.  Also, if interrupts
// are initially off, then push_off, pop_off leaves them off.

void push_off(void) {
    struct cpu *c = mycpu();
    int old = kernel_ie;   /* mirror is always 0 or 1 */
    if (old) {
#ifdef RISCV
        asm volatile("csrci sstatus, 2" ::: "memory");
#else
        w_csr_crmd(r_csr_crmd() & ~CSR_CRMD_IE);
#endif
        kernel_ie = 0;
    }
    if (c->noff == 0) c->intena = old;
    c->noff += 1;
}

void pop_off(void) {
    struct cpu *c = mycpu();
    c->noff -= 1;
    if (c->noff == 0 && c->intena) intr_on();
}
