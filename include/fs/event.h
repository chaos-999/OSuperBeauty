#pragma once

/*
 * Shared readiness/wait layer for epoll, timerfd and signalfd.
 *
 * The layer is deliberately small: a file-type poll callback table
 * (event_poll) plus one tick-precision wait helper (event_wait_cycles).
 * Readiness producers (pipe/socket/timer/signal) are polled by the waiter
 * instead of notifying it.  This keeps every benchmark hot path (pipe
 * read/write, socket send/recv) untouched; the cost is that a waiter is
 * re-checked at the 100 Hz tick, with a sub-tick spin in the last 10 ms so
 * LTP's epoll_wait()/epoll_pwait() timeout measurements stay accurate.
 */

#include "types.h"
#include "poll.h"

struct file;

/* Linux epoll event bits (identical to POLL* for the low 5 bits). */
#define EPOLLIN 0x00000001u
#define EPOLLPRI 0x00000002u
#define EPOLLOUT 0x00000004u
#define EPOLLERR 0x00000008u
#define EPOLLHUP 0x00000010u
#define EPOLLRDHUP 0x00002000u
#define EPOLLEXCLUSIVE 0x10000000u
#define EPOLLWAKEUP 0x20000000u
#define EPOLLONESHOT 0x40000000u
#define EPOLLET 0x80000000u

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLL_CLOEXEC 0x00080000

/*
 * User ABI: on asm-generic 64-bit targets (riscv64, loongarch64) Linux's
 * struct epoll_event is naturally aligned, 16 bytes: u32 events, 4 bytes
 * padding, u64 data.  (Only x86_64 packs it into 12 bytes.)
 */
struct epoll_event_user {
    uint32 events;
    uint32 __pad;
    uint64 data;
};

#define EPOLL_MAX_ITEMS 128

/* Readiness callback.  events is an EPOLL* bitmask; returned bits must be
 * restricted to the requested runnable bits plus EPOLLERR/EPOLLHUP. */
int event_poll(struct file *f, uint32 events);
int event_file_supports_epoll(struct file *f);

/* Absolute rdtime() cycle counts.  UINT64_MAX means "no deadline". */
uint64 event_deadline_ms(int ms);
uint64 event_deadline_ts(int64 sec, int64 nsec);
uint64 event_now_ns(void);
uint64 event_user_now_ns(void);

/*
 * Sleep until deadline (rdtime cycles; UINT64_MAX = infinity), or until
 * killed / an interruptible signal arrives.  Returns 0 on timeout, -EINTR
 * on signal/kill.  The caller re-checks its own readiness around this.
 */
int event_wait_cycles(uint64 deadline);

/* timerfd/signalfd read/poll helpers used by file.c and ppoll(). */
int event_timerfd_read(struct file *f, uint64 addr, int n);
int event_signalfd_read(struct file *f, uint64 addr, int n);
void event_fd_close(struct file *f);

/* Syscalls (kernel/fs/event.c). */
uint64 sys_epoll_create1(void);
uint64 sys_epoll_ctl(void);
uint64 sys_epoll_wait(void);
uint64 sys_epoll_pwait(void);
uint64 sys_epoll_pwait2(void);
uint64 sys_timerfd_create(void);
uint64 sys_timerfd_settime(void);
uint64 sys_timerfd_gettime(void);
uint64 sys_signalfd4(void);
uint64 sys_signalfd(void);
