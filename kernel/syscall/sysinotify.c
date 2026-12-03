/*
 * inotify(2) instance management.
 *
 * This batch implements inotify_init1() only: a real descriptor with the
 * Linux IN_NONBLOCK/IN_CLOEXEC semantics, which is what LTP
 * inotify_init1_01/02 verify.  The watch/event machinery is the next batch
 * (see REPORT.md); add_watch/rm_watch stay unimplemented so callers get
 * ENOSYS instead of a fake "watch" that would never fire.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "errno.h"
#include "fs/vfs/file.h"
#include "fs/fcntl.h"

/* Linux uapi/linux/inotify.h values (the kernel's O_CLOEXEC differs). */
#define IN_CLOEXEC 0x00080000
#define IN_NONBLOCK 0x00000800

uint64 sys_inotify_init1(void) {
    int flags;
    struct file *f;
    int fd;

    argint(0, &flags);
    if (flags & ~(IN_CLOEXEC | IN_NONBLOCK)) return -EINVAL;

    f = filealloc();
    if (f == 0) return -ENFILE;
    fd = fdalloc(f);
    if (fd < 0) {
        fileclose(f);
        return -EMFILE;
    }
    f->f_type = FD_INOTIFY;
    f->f_flags = (flags & IN_NONBLOCK) ? O_NONBLOCK : 0;
    f->private_data = 0;
    safestrcpy(f->f_path, "inotify", sizeof(f->f_path));
    if (flags & IN_CLOEXEC) myproc()->files->cloexec[fd] = 1;
    return fd;
}
