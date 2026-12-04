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

#define PIPESIZE PGSIZE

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
    /* 0 = byte-ring writability (default).  F_SETPIPE_SZ pins the pipe to
     * one page and switches EPOLLOUT to Linux one-slot accounting; see
     * kernel/fs/event.c pipe_poll(). */
    int slot_bytes;
};

// Functions exported from pipe.c
int pipealloc(struct file **, struct file **);
void pipeclose(struct pipe *, int);
int pipewrite(struct pipe *, uint64, int, int nonblock);
int piperead(struct pipe *, uint64, int, int nonblock);
int pipewrite_kernel(struct pipe *, uint64, int);
int piperead_kernel(struct pipe *, uint64, int);

#endif  // __FS_PIPE_H__
