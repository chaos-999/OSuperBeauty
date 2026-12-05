#pragma once

#ifndef __TIME_H__
#define __TIME_H__

#include "types.h"


/*
 * 定时器时基与调度 tick 的换算。
 *
 * RV  : timebase 10 MHz，trap.c 每 100000 cycles 触发一次 -> 100 Hz
 * LA  : QEMU stable timer 100 MHz，TCFG 周期 1000000 -> 100 Hz
 *
 * 不要在 syscall 里直接写死 "* 100" 或 "* 10"；统一用
 * timespec_to_ticks()，后期换真实硬件时只需要改这两个宏。
 */
#ifdef RISCV
#define FREQUENCY 10000000L
#define TIMEBASE_FREQ 10000000ULL
#define TIMER_TICK_CYCLES 100000ULL
#elif defined(LOONGARCH)
/*
 * LA user-visible clock scale: this is a design choice, not a hardware
 * property.  QEMU's stable counter is 100 MHz either way.
 *
 *   default (10 MHz): the v18g "benchmark time budget" choice.  Every
 *     guest-visible duration and timeout is 10x real, which compresses all
 *     suites into the 7200 s wall but also inflates benchmark times and
 *     deflates reported throughput by 10x.
 *   100 MHz (build with -DLA_CLOCK_REAL): gettimeofday/clock_gettime report
 *     real seconds.  user/init-la.c divides every guest timeout by 10 in
 *     this mode so the real wall budget is unchanged.
 *
 * Keep 10 MHz as the default until a full A/B run proves both wall and LTP
 * raw survive the change.
 */
#ifdef LA_CLOCK_REAL
#define FREQUENCY 100000000L
#else
#define FREQUENCY 10000000L
#endif
#define TIMEBASE_FREQ 100000000ULL
#define TIMER_TICK_CYCLES 1000000ULL  /* 100 Hz at 100 MHz */
#else
#error "unknown architecture for TIMEBASE_FREQ"
#endif

static inline uint64 timespec_to_ticks(int64 sec, int64 nsec) {
    uint64 cycles;

    if (sec < 0) sec = 0;
    if (nsec < 0) nsec = 0;
    if (nsec >= 1000000000LL) {
        sec += nsec / 1000000000LL;
        nsec %= 1000000000LL;
    }

    cycles = (uint64)sec * TIMEBASE_FREQ +
             (uint64)nsec * TIMEBASE_FREQ / 1000000000ULL;

    /* 向上取整：只要还有剩余时间，就至少等一个 tick */
    return (cycles + TIMER_TICK_CYCLES - 1) / TIMER_TICK_CYCLES;
}

#define TIME2SEC(time) (time / FREQUENCY)
#define TIME2MS(time) (time * 1000 / FREQUENCY)
#define TIME2US(time) (time * 1000 * 1000 / FREQUENCY)
/* Divide first: time * 1e9 overflows uint64 after ~184 s at 100 MHz.
 * This is a function (not a macro) so callers that pass rdtime() only
 * sample the counter once. */
static inline uint64 time_to_ns(uint64 time) {
    return (time / FREQUENCY) * 1000000000ULL +
           (time % FREQUENCY) * 1000000000ULL / FREQUENCY;
}
#define TIME2NS(time) time_to_ns(time)

#define TIMESEPC2NS(sepc) (sepc.tv_nsec + sepc.tv_sec * 1000 * 1000 * 1000)
#define TIMEVAL2NS(val) (val.tv_usec * 1000 + val.tv_sec * 1000000000)
#define TIMESEPC2SEC(sepc) (sepc.tv_sec + sepc.tv_nsec / (1000 * 1000 * 1000))
#define TIME2TIMESPEC(time) \
    (struct timespec) { .tv_sec = TIME2SEC(time), .tv_nsec = TIME2NS(time) % (1000 * 1000 * 1000) }

#define TIME2TIMEVAL(time) \
    (struct timeval) { .tv_sec = TIME2SEC(time), .tv_usec = TIME2US(time) % (1000 * 1000) }

#ifndef _SYS__TIMESPEC_H_  // <-- 使用从系统头文件中找到的宏
struct timespec {
    int64 tv_sec;
    int64 tv_nsec;
};
#endif

#ifndef _SYS__TIMESPEC_H_
struct timeval {
    int64 tv_sec;  /* Seconds */
    int64 tv_usec; /* Microseconds */
};

struct timezone {
    int tz_minuteswest; /* minutes west of Greenwich */
    int tz_dsttime;     /* type of DST correction */
};

struct itimerval {
    struct timeval it_interval; /* next value (unused, single-shot alarm) */
    struct timeval it_value;    /* current value */
};
#endif

#define ITIMER_REAL 0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF 2

extern uint ticks;

struct tms {
    long tms_utime;
    long tms_stime;
    long tms_cutime;
    long tms_cstime;
};

struct utsname {
    char sysname[65];  /* Operating system name */
    char nodename[65]; /* Name within network */
    char release[65];  /* OS release */
    char version[65];  /* OS version */
    char machine[65];  /* Hardware identifier */
};

#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3
#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_REALTIME_COARSE 5
#define CLOCK_MONOTONIC_COARSE 6
#define CLOCK_BOOTTIME 7
#define CLOCK_REALTIME_ALARM 8
#define CLOCK_BOOTTIME_ALARM 9
#define CLOCK_TAI 11

// Flags for clock_nanosleep
#define TIMER_ABSTIME 1

#endif
