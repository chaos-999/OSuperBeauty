#pragma once

#include "types.h"
#include "lock/lock.h"

/*
 * eventfd(2) / eventfd2(2), asm-generic numbers 290 and 19.
 *
 * The counter is a 64-bit unsigned value; a write adds to it and a read
 * either consumes the whole value or (EFD_SEMAPHORE) one unit.  The maximum
 * value the counter can reach through write(2) is UINT64_MAX - 1; reaching
 * UINT64_MAX is an overflow, signalled via POLLERR.
 */
#define EFD_SEMAPHORE 0x00000001
#define EFD_NONBLOCK 0x00000800
#define EFD_CLOEXEC 0x00080000
#define EFD_FLAGS_MASK (EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)

#define EVENTFD_COUNTER_MAX 0xfffffffffffffffeULL

struct eventfd {
    struct spinlock lock;
    uint64 count;
    int semaphore; /* EFD_SEMAPHORE: reads consume one unit */
};

struct eventfd *eventfd_alloc(uint32 initval, int flags);
void eventfd_free(struct eventfd *ev);
int eventfd_read(struct eventfd *ev, uint64 addr, int n, int nonblock);
int eventfd_write(struct eventfd *ev, uint64 addr, int n, int nonblock);
int eventfd_poll(struct eventfd *ev, short events);
