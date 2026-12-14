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
    push_off();  // disable interrupts to avoid deadlock.
    if (holding(lk)) {
        printf("acquire: lock '%s' already held by CPU %d\n", lk->name, cpuid());
        panic("acquire");
    }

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
    lk->cpu = mycpu();
}

// Release the lock.
void release(struct spinlock *lk) {
    if (!holding(lk)) panic("release");

    lk->cpu = 0;

    // Release the lock with release semantics (RISC-V emits fence rw,w
    // before the store; LoongArch amswap_db.w is already a full barrier).
    // The extra __sync_synchronize() that used to precede it was a second
    // full fence.
    __sync_lock_release(&lk->locked);

    pop_off();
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
    int old = intr_get();

    intr_off();
    struct cpu *c = mycpu();
    if (c->noff == 0) c->intena = old;
    c->noff += 1;
}

void pop_off(void) {
    struct cpu *c = mycpu();
    if (intr_get()) panic("pop_off - interruptible");
    if (c->noff < 1) panic("pop_off");
    c->noff -= 1;
    if (c->noff == 0 && c->intena) intr_on();
}
