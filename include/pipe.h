#ifndef __FS_PIPE_H__
#define __FS_PIPE_H__

#include "types.h"
#include "param.h"
#include "platform.h"
#include "lock/lock.h"

//
// In xv6, struct file is defined in fs/vfs/file.h.
// We forward-declare it here to avoid circular dependencies,
// as file.h might need to know about struct pipe.
//
struct file;
struct proc;

/* v21.16: 64 KiB ring (Linux's default pipe capacity).  With a 4 KiB ring
 * a 64 KiB write needed 16 fill/drain round trips, which is what kept
 * lmbench bw_pipe at ~14-28 MB/s against a 127 MB/s baseline. */
#define PIPESIZE (256 * 1024)
#define PIPE_ZC_Q 64

struct pipe {
    struct spinlock lock;
    char *data;     /* one PGSIZE buffer, allocated in pipealloc() */
    uint nread;     // number of bytes read
    uint nwrite;    // number of bytes written
    int readopen;   // read fd is still open
    int writeopen;  // write fd is still open
    int rwait;      // readers currently sleeping on nread
    int wwait;      // writers currently sleeping on nwrite
    struct proc *rwaiter;  // the single reader sleeper, if rwait == 1
    struct proc *wwaiter;  // the single writer sleeper, if wwait == 1
    /* v21.45 ctx: the first sleeper on each side uses sleep_direct() (no
     * wakeup hash); it is remembered here so wake-all paths reach it. */
    struct proc *rwaiter0;
    struct proc *wwaiter0;
    /* 0 = byte-ring writability (default).  F_SETPIPE_SZ pins the pipe to
     * one page and switches EPOLLOUT to Linux one-slot accounting; see
     * kernel/fs/event.c pipe_poll(). */
    int slot_bytes;
    /* v21.16: logical capacity.  The buffer is PIPESIZE (64 KiB, Linux's
     * default), but F_SETPIPE_SZ can shrink it down to one page; the ring
     * checks and EPOLLOUT accounting use this value, exactly like Linux. */
    uint cap;
    /* Zero-copy pipe: nread/nwrite stay as total stream byte counters (used
     * by poll/blocking), while ring_r/ring_w track only bytes stored in the
     * inline ring.  zc segments are always older than any ring byte. */
    uint ring_r, ring_w;
    uint zc_bytes;
    int zq_head, zq_tail, zq_n;
    struct zc_seg zq[PIPE_ZC_Q];
};

// Functions exported from pipe.c
int pipealloc(struct file **, struct file **);
void pipeclose(struct pipe *, int);
int pipewrite(struct pipe *, uint64, int, int nonblock);
int piperead(struct pipe *, uint64, int, int nonblock);
#define PIPE_SMALL_MISS (-4097)
int pipewrite_small(struct pipe *, uint64, int, int nonblock);
int piperead_small(struct pipe *, uint64, int, int nonblock);
int pipewrite_kernel(struct pipe *, uint64, int);
int piperead_kernel(struct pipe *, uint64, int);

#endif  // __FS_PIPE_H__
