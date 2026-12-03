#pragma once

#include "types.h"
#include "lock/lock.h"
#include "lib/list.h"

// Futex operation flags
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define FUTEX_REQUEUE 3
#define FUTEX_CMP_REQUEUE 4
#define FUTEX_WAIT_BITSET 9
#define FUTEX_WAKE_BITSET 10
#define FUTEX_32 2
#define FUTEX_WAITV_MAX 128
#define FUTEX_BITSET_MATCH_ANY 0xffffffffU
#define FUTEX_PRIVATE_FLAG 0x80
#define FUTEX_CLOCK_REALTIME 0x100

// Maximum number of futex hash buckets
#define FUTEX_HASHSIZE 32

// Futex waiter structure
struct futex_waiter {
    struct list_head list;  // List node for hash bucket
    uint64 uaddr;           // User space address
    struct proc *p;         // Waiting process
    uint32 val;             // Expected value
    uint32 bitset;          // WAIT_BITSET bitset
    int woken;              // Whether process has been woken
};

// Futex hash bucket
struct futex_bucket {
    struct spinlock lock;
    struct list_head waiters;
};

// Global futex hash table
extern struct futex_bucket futex_table[FUTEX_HASHSIZE];

// Function prototypes
void futex_init(void);
uint64 futex_wait(uint64 uaddr, uint32 val);
uint64 futex_wake(uint64 uaddr, int nr_wake);
uint64 futex_wait_bitset(uint64 uaddr, uint32 val, uint32 bitset);
uint64 futex_wake_bitset(uint64 uaddr, int nr_wake, uint32 bitset);
uint64 futex_wait_to(uint64 uaddr, uint32 val, uint64 timeout_uaddr);
uint64 futex_wait_bitset_to(uint64 uaddr, uint32 val, uint32 bitset, uint64 timeout_uaddr,
                            int absolute);
uint64 futex_requeue(uint64 uaddr, int nr_wake, int nr_requeue, uint64 uaddr2);
uint64 futex_cmp_requeue(uint64 uaddr, int nr_wake, int nr_requeue, uint64 uaddr2, uint32 cmpval);

/* futex_waitv(2) user ABI (asm-generic 449).  val/uaddr are 64-bit, flags
 * selects FUTEX_32 (the only supported width) and FUTEX_PRIVATE_FLAG. */
struct futex_waitv_user {
    uint64 val;
    uint64 uaddr;
    uint32 flags;
    uint32 reserved;
};
uint64 futex_waitv(uint64 waiters, uint32 nr_futexes, uint32 flags, uint64 timeout_uaddr,
                   int clockid);
