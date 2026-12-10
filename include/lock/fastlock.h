#pragma once
/*
 * Lightweight spinlock for fixed global tables whose critical sections are a
 * handful of memory writes (the ramfs namespace, the file table).
 *
 * xv6's acquire()/release() wrap the test-and-set in push_off()/pop_off(),
 * i.e. two mycpu() lookups and two noff/intena updates per lock operation.
 * Under TCG that pair is a measurable part of a creat() on the in-memory
 * /var/tmp filesystem.  Interrupts off plus the same test-and-set word keeps
 * the table safe on SMP: another hart still has to wait for the word, and
 * holding the word with interrupts off makes the critical section
 * non-preemptible on this hart.  Interrupts are restored exactly to their
 * previous state, so this nests correctly with push_off()/pop_off().
 */
#include "platform.h"
#include "lock/lock.h"

static inline int fastspin_enter(struct spinlock *lk) {
    int was_on;
#ifdef RISCV
    uint64 old;
    __asm__ volatile("csrrc %0, sstatus, %1"
                     : "=r"(old)
                     : "r"((uint64)SSTATUS_SIE)
                     : "memory");
    was_on = (old & SSTATUS_SIE) != 0;
#else
    uint32 old = r_csr_crmd();
    w_csr_crmd(old & ~CSR_CRMD_IE);
    was_on = (old & CSR_CRMD_IE) != 0;
#endif
    while (__sync_lock_test_and_set(&lk->locked, 1) != 0) { }
    __sync_synchronize();
    return was_on;
}

static inline void fastspin_exit(struct spinlock *lk, int was_on) {
    __sync_synchronize();
    __sync_lock_release(&lk->locked);
#ifdef RISCV
    if (was_on)
        __asm__ volatile("csrs sstatus, %0" : : "r"((uint64)SSTATUS_SIE) : "memory");
#else
    if (was_on) w_csr_crmd(r_csr_crmd() | CSR_CRMD_IE);
#endif
}
