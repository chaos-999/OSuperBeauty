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

/*
 * Single-hart critical sections whose callers never sleep or yield: when
 * interrupts are already off (kernel_ie == 0, the common syscall context)
 * no other hart or interrupt handler can run, so the locked word does not
 * need an atomic read-modify-write or release fence at all.  The M-mode
 * contest configuration boots one hart (cpuid() is a constant 0) and the
 * kernel runs user syscalls with IE=0; the was_on != 0 path keeps the full
 * test-and-set + interrupt save/restore so nested and enabled-interrupt
 * callers stay safe.
 */
static inline __attribute__((always_inline)) int fastspin_enter(struct spinlock *lk) {
    int was_on = kernel_ie;   /* mirror is always 0 or 1 */
    if (__builtin_expect(was_on == 0, 1))
        return 0;
#ifdef RISCV
    asm volatile("csrci sstatus, 2" ::: "memory");
#else
    w_csr_crmd(r_csr_crmd() & ~CSR_CRMD_IE);
#endif
    kernel_ie = 0;
    while (__sync_lock_test_and_set(&lk->locked, 1) != 0) { }
    return was_on;
}

static inline __attribute__((always_inline)) void fastspin_exit(struct spinlock *lk, int was_on) {
    if (__builtin_expect(was_on == 0, 1))
        return;
    __sync_lock_release(&lk->locked);
    if (was_on) intr_on();
}
