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

static inline __attribute__((always_inline)) int fastspin_enter(struct spinlock *lk) {
    /* Use the kernel_ie software mirror (intr_get/intr_off): CSR accesses
     * are ~90ns helper calls under TCG, and kernel task context runs with
     * interrupts already off, so the common path is memory-only.  Nested
     * calls restore exactly to the caller's prior interrupt state. */
    int was_on = kernel_ie;   /* mirror is always 0 or 1 */
    if (was_on) {
#ifdef RISCV
        asm volatile("csrci sstatus, 2" ::: "memory");
#else
        w_csr_crmd(r_csr_crmd() & ~CSR_CRMD_IE);
#endif
        kernel_ie = 0;
    }
    while (__sync_lock_test_and_set(&lk->locked, 1) != 0) { }
    return was_on;
}

static inline __attribute__((always_inline)) void fastspin_exit(struct spinlock *lk, int was_on) {
    __sync_lock_release(&lk->locked);
    if (was_on) intr_on();
}
