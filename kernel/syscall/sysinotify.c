/*
 * inotify(2): instances, watches and VFS event delivery.
 *
 * The kernel VFS is path/inode based (lwext4), so watch identity is the
 * (st_dev, st_ino) pair that vfs_ext_stat()/vfs_ext_fstat() already expose.
 * A watch follows its inode across rename, which is what inotify02 and the
 * RENAME/MOVE_SELF cases need.
 *
 * Event queue: one growable ring per instance.  It starts at 64 slots and
 * doubles up to /proc/sys/fs/inotify/max_queued_events (16384), so ordinary
 * cases never allocate more than a page while inotify05 can still fill the
 * real Linux queue depth.  When the ring is full an IN_Q_OVERFLOW event is
 * reported once the queued events have been drained, mirroring Linux's
 * overflow-event-at-the-tail behaviour.
 *
 * Delivery is parent-first then self, matching Linux fsnotify:
 *   dir watch: IN_OPEN/MODIFY/CLOSE/ACCESS/ATTRIB/CREATE/DELETE... with the
 *              child name and IN_ISDIR for directories;
 *   inode watch: same bits with an empty name.
 * DELETE_SELF/MOVE_SELF never carry IN_ISDIR (Linux sends the bare bit),
 * and a deleted inode always gets IN_IGNORED and drops its watches.
 *
 * Explicitly out of scope: mount/filesystem marks, IN_UNMOUNT, fdinfo, and
 * IN_EXCL_UNLINK (inotify03/07/08/12 need those / mount namespaces).
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "defs.h"
#include "errno.h"
#include "kalloc.h"
#include "fs/stat.h"
#include "fs/vfs/file.h"
#include "fs/vfs/ops.h"
#include "fs/fcntl.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/vfs/inotify.h"

#define IN_MAX_INSTANCES 32
#define IN_MAX_WATCHES 128
#define IN_NAME_MAX 64
#define IN_QUEUE_MAX 16384 /* /proc/sys/fs/inotify/max_queued_events */
#define IN_EVENT_HDR 16     /* sizeof(struct inotify_event) on 64-bit */

/* Linux IN_NONBLOCK/IN_CLOEXEC (not the kernel's O_* values). */
#define IN_NONBLOCK 0x00000800
#define IN_CLOEXEC 0x00080000

struct in_watch {
    int used;
    int wd;
    unsigned int ino;
    unsigned int mask; /* event bits only; IN_ISDIR is added per event */
    unsigned char isdir;
    unsigned char oneshot;
    unsigned char excl_unlink;
};

struct in_event {
    int wd;
    unsigned int mask;
    unsigned int cookie;
    unsigned int len; /* padded name length (multiple of 16), 0 if none */
    char name[IN_NAME_MAX];
};

struct in_inst {
    int used;
    int dead;
    int refs;   /* readers currently using the instance */
    int next_wd;
    struct spinlock lock;
    struct in_watch watches[IN_MAX_WATCHES];
    /* growable event ring */
    struct in_event *ring;
    int cap;
    int head;
    int tail;
    int count;
    int overflow; /* IN_Q_OVERFLOW pending */
};

static struct in_inst in_insts[IN_MAX_INSTANCES];
static struct spinlock in_glock;
static int in_inited;
static int in_active;   /* number of live instances */
static int in_nwatch;   /* number of live watches */
static int in_dirwatch; /* watches on directories (child-event interest) */
static unsigned int in_interest; /* OR of every watch mask */
static unsigned int in_cookie;

/* ------------------------------------------------------------------ */
/* init / bookkeeping                                                  */
/* ------------------------------------------------------------------ */

void inotify_init(void) {
    if (in_inited) return;
    initlock(&in_glock, "inotify");
    for (int i = 0; i < IN_MAX_INSTANCES; i++)
        initlock(&in_insts[i].lock, "inotifyq");
    in_inited = 1;
}

static void in_ensure_init(void) {
    if (!in_inited) inotify_init();
}

/* Recompute the global watch counters.  Called with in_glock held. */
static void in_recalc_locked(void) {
    int n = 0, ndir = 0;
    unsigned int interest = 0;
    for (int gi = 0; gi < IN_MAX_INSTANCES; gi++) {
        struct in_inst *in = &in_insts[gi];
        if (!in->used) continue;
        acquire(&in->lock);
        for (int i = 0; i < IN_MAX_WATCHES; i++) {
            if (!in->watches[i].used) continue;
            n++;
            if (in->watches[i].isdir) ndir++;
            interest |= in->watches[i].mask;
        }
        release(&in->lock);
    }
    in_nwatch = n;
    in_dirwatch = ndir;
    in_interest = interest;
}

static struct in_inst *in_from_fd(int fd) {
    if (fd < 0 || fd >= NOFILE) return 0;
    struct file *f = myproc()->ofile[fd];
    if (!f || f->f_type != FD_INOTIFY) return 0;
    return (struct in_inst *)f->private_data;
}

static int in_name_len(const char *name) {
    int n = (int)strlen(name) + 1;
    if (n > IN_NAME_MAX) return -1;
    return (n + 15) & ~15;
}

/* ------------------------------------------------------------------ */
/* event queue                                                         */
/* ------------------------------------------------------------------ */

/* called with in->lock held */
static int in_grow(struct in_inst *in) {
    int ncap = in->cap ? in->cap * 2 : 64;
    if (ncap > IN_QUEUE_MAX) ncap = IN_QUEUE_MAX;
    if (ncap <= in->cap) return -1;
    struct in_event *nr =
        (struct in_event *)kmalloc(sizeof(struct in_event) * (uint64)ncap);
    if (!nr) return -1;
    for (int i = 0; i < in->count; i++)
        nr[i] = in->ring[(in->head + i) % in->cap];
    if (in->ring) kfree(in->ring);
    in->ring = nr;
    in->cap = ncap;
    in->head = 0;
    in->tail = in->count;
    return 0;
}

/* called with in->lock held; coalesces with the last queued event */
static void in_queue(struct in_inst *in, int wd, unsigned int mask,
                     unsigned int cookie, const char *name, int len) {
    if (in->count > 0) {
        struct in_event *last =
            &in->ring[(in->head + in->count - 1) % in->cap];
        if (last->wd == wd && last->mask == mask && last->cookie == cookie &&
            last->len == (unsigned int)len) {
            if (len == 0 || memcmp(last->name, name, len) == 0) return;
        }
    }
    if (in->count >= in->cap) {
        if (in->cap < IN_QUEUE_MAX) in_grow(in);
    }
    if (in->count >= in->cap) {
        /* Full: drop the new event and remember the overflow.  Linux
         * appends a single overflow event at the tail of the queue. */
        in->overflow = 1;
        return;
    }
    struct in_event *ev = &in->ring[in->tail];
    ev->wd = wd;
    ev->mask = mask;
    ev->cookie = cookie;
    ev->len = (unsigned int)len;
    if (len > 0) memmove(ev->name, name, len);
    in->tail = (in->tail + 1) % in->cap;
    in->count++;
    wakeup(&in->count);
}

/* Remove a watch and queue the mandatory IN_IGNORED event. */
static void in_drop_watch(struct in_inst *in, struct in_watch *w) {
    if (!w->used) return;
    int wd = w->wd;
    w->used = 0;
    in_queue(in, wd, IN_IGNORED, 0, 0, 0);
}

static void in_oneshot(struct in_inst *in, struct in_watch *w) {
    if (w->oneshot) in_drop_watch(in, w);
}

/* ------------------------------------------------------------------ */
/* delivery                                                            */
/* ------------------------------------------------------------------ */

/*
 * Deliver one event.  parent_mask is delivered to a watch on @pino with the
 * child name, self_mask to a watch on @ino with an empty name.  isdir adds
 * IN_ISDIR to the mask.  Parent events are queued first, like fsnotify.
 */
static void in_deliver(unsigned int ino, unsigned int pino, int isdir,
                       unsigned int self_mask, unsigned int parent_mask,
                       unsigned int cookie, const char *name) {
    if (in_nwatch == 0) return;
    acquire(&in_glock);
    for (int gi = 0; gi < IN_MAX_INSTANCES; gi++) {
        struct in_inst *in = &in_insts[gi];
        if (!in->used) continue;
        acquire(&in->lock);
        if (parent_mask && name && name[0]) {
            int len = in_name_len(name);
            if (len > 0) {
                for (int i = 0; i < IN_MAX_WATCHES; i++) {
                    struct in_watch *w = &in->watches[i];
                    if (!w->used || w->ino != pino) continue;
                    if (!(w->mask & parent_mask)) continue;
                    unsigned int m = parent_mask | (isdir ? IN_ISDIR : 0);
                    in_queue(in, w->wd, m, cookie, name, len);
                    in_oneshot(in, w);
                }
            }
        }
        if (self_mask) {
            for (int i = 0; i < IN_MAX_WATCHES; i++) {
                struct in_watch *w = &in->watches[i];
                if (!w->used || w->ino != ino) continue;
                if (!(w->mask & self_mask)) continue;
                unsigned int m = self_mask | (isdir ? IN_ISDIR : 0);
                in_queue(in, w->wd, m, cookie, 0, 0);
                in_oneshot(in, w);
            }
        }
        release(&in->lock);
    }
    release(&in_glock);
}

/* Queue IN_IGNORED to every watch on @ino and remove those watches. */
static void in_drop_inode(unsigned int ino) {
    if (in_nwatch == 0) return;
    acquire(&in_glock);
    for (int gi = 0; gi < IN_MAX_INSTANCES; gi++) {
        struct in_inst *in = &in_insts[gi];
        if (!in->used) continue;
        acquire(&in->lock);
        for (int i = 0; i < IN_MAX_WATCHES; i++) {
            struct in_watch *w = &in->watches[i];
            if (w->used && w->ino == ino) in_drop_watch(in, w);
        }
        release(&in->lock);
    }
    in_recalc_locked();
    release(&in_glock);
}

/* Split an absolute path into its parent inode and base name. */
static int in_parent_info(const char *path, unsigned int *pino, char *name,
                          int cap) {
    char parent[MAXPATH];
    int slash = -1;
    int n = 0;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') slash = i;
        n = i;
    }
    /* strip trailing slashes */
    while (n > 0 && path[n] == '/') n--;
    const char *base = path;
    if (slash >= 0) {
        int plen = slash;
        if (plen == 0) {
            parent[0] = '/';
            parent[1] = 0;
        } else {
            if (plen >= MAXPATH) plen = MAXPATH - 1;
            memmove(parent, path, plen);
            parent[plen] = 0;
        }
        base = path + slash + 1;
    } else {
        parent[0] = '.';
        parent[1] = 0;
    }
    if (base[0] == 0) return -1;
    struct kstat st;
    if (vfs_ext_stat(parent, &st, 0) < 0) return -1;
    *pino = (unsigned int)st.st_ino;
    safestrcpy(name, base, cap);
    return 0;
}

/* ------------------------------------------------------------------ */
/* VFS hooks                                                           */
/* ------------------------------------------------------------------ */

void inotify_hook_open_path(const char *abs_path, int created) {
    if (in_nwatch == 0) return;
    if (!(in_interest & (IN_OPEN | IN_CREATE))) return;
    struct kstat st;
    if (vfs_ext_stat(abs_path, &st, 0) < 0) return;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    if (in_dirwatch > 0)
        in_parent_info(abs_path, &pino, name, sizeof(name));

    if (created && (in_interest & IN_CREATE))
        in_deliver((unsigned int)st.st_ino, pino, isdir, 0, IN_CREATE, 0, name);
    in_deliver((unsigned int)st.st_ino, pino, isdir, IN_OPEN, IN_OPEN, 0, name);
}

void inotify_hook_create_path(const char *abs_path, int isdir) {
    if (in_nwatch == 0 || !(in_interest & IN_CREATE)) return;
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    if (in_dirwatch > 0)
        in_parent_info(abs_path, &pino, name, sizeof(name));
    in_deliver(0, pino, isdir, 0, IN_CREATE, 0, name);
}

void inotify_hook_attrib_path(const char *abs_path) {
    if (in_nwatch == 0 || !(in_interest & IN_ATTRIB)) return;
    struct kstat st;
    if (vfs_ext_stat(abs_path, &st, 0) < 0) return;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    if (in_dirwatch > 0)
        in_parent_info(abs_path, &pino, name, sizeof(name));
    in_deliver((unsigned int)st.st_ino, pino, isdir, IN_ATTRIB, IN_ATTRIB, 0,
               name);
}

int inotify_watching(void) { return in_nwatch != 0; }

static void in_hook_file_common(struct file *f, unsigned int bit) {
    if (in_nwatch == 0 || !(in_interest & bit)) return;
    if (!f || f->f_type != FD_REG || f->f_extfile == 0) return;
    struct kstat st;
    if (vfs_ext_fstat(f, &st) < 0) return;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    /* Only a directory watch can consume the parent-relative copy of the
     * event; without one the parent lookup is pure overhead (inotify05
     * generates tens of thousands of file events). */
    if (in_dirwatch > 0)
        in_parent_info(f->f_path, &pino, name, sizeof(name));
    in_deliver((unsigned int)st.st_ino, pino, isdir, bit, bit, 0, name);
}

void inotify_hook_attrib_file(struct file *f) {
    in_hook_file_common(f, IN_ATTRIB);
}

void inotify_hook_access(struct file *f) {
    in_hook_file_common(f, IN_ACCESS);
}

void inotify_hook_modify(struct file *f) {
    in_hook_file_common(f, IN_MODIFY);
}

void inotify_hook_close(struct file *f) {
    if (in_nwatch == 0) return;
    unsigned int bit = filewriteable(f) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE;
    if (!(in_interest & bit)) return;
    in_hook_file_common(f, bit);
}

void inotify_hook_delete(const char *abs_path, unsigned int ino, int isdir,
                         int nlink) {
    if (in_nwatch == 0) return;
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    if (in_dirwatch > 0)
        in_parent_info(abs_path, &pino, name, sizeof(name));

    if (!isdir && (in_interest & IN_ATTRIB))
        in_deliver(ino, 0, 0, IN_ATTRIB, 0, 0, 0);
    if (isdir || nlink <= 1) {
        if (in_interest & IN_DELETE_SELF)
            in_deliver(ino, 0, 0, IN_DELETE_SELF, 0, 0, 0);
        in_drop_inode(ino);
    }
    if (in_interest & IN_DELETE)
        in_deliver(0, pino, isdir, 0, IN_DELETE, 0, name);
}

void inotify_hook_rename(unsigned int ino, const char *old_abs,
                         const char *new_abs, int isdir) {
    if (in_nwatch == 0) return;
    if (!(in_interest & (IN_MOVED_FROM | IN_MOVED_TO | IN_MOVE_SELF))) return;

    unsigned int opino = 0, npino = 0;
    char oname[MAXPATH], nname[MAXPATH];
    oname[0] = nname[0] = 0;
    int have_old = 0, have_new = 0;
    if (in_dirwatch > 0) {
        have_old = in_parent_info(old_abs, &opino, oname, sizeof(oname)) == 0;
        have_new = in_parent_info(new_abs, &npino, nname, sizeof(nname)) == 0;
    }

    if (have_old || have_new) {
        if (++in_cookie == 0) in_cookie++;
    }
    if (have_old && (in_interest & IN_MOVED_FROM))
        in_deliver(0, opino, isdir, 0, IN_MOVED_FROM, in_cookie, oname);
    if (have_new && (in_interest & IN_MOVED_TO))
        in_deliver(0, npino, isdir, 0, IN_MOVED_TO, in_cookie, nname);
    if (in_interest & IN_MOVE_SELF)
        in_deliver(ino, 0, 0, IN_MOVE_SELF, 0, 0, 0);
}

void inotify_hook_link(const char *old_abs, const char *new_abs) {
    if (in_nwatch == 0) return;
    if (!(in_interest & (IN_CREATE | IN_ATTRIB))) return;
    struct kstat ost;
    if (vfs_ext_stat(old_abs, &ost, 0) < 0) return;
    unsigned int pino = 0;
    char name[MAXPATH];
    name[0] = 0;
    if (in_dirwatch > 0)
        in_parent_info(new_abs, &pino, name, sizeof(name));
    if (in_interest & IN_ATTRIB)
        in_deliver((unsigned int)ost.st_ino, 0, 0, IN_ATTRIB, 0, 0, 0);
    if (in_interest & IN_CREATE)
        in_deliver(0, pino, 0, 0, IN_CREATE, 0, name);
}

/* ------------------------------------------------------------------ */
/* syscalls / fd layer                                                 */
/* ------------------------------------------------------------------ */

uint64 sys_inotify_init1(void) {
    int flags;
    argint(0, &flags);
    in_ensure_init();
    if (flags & ~(IN_CLOEXEC | IN_NONBLOCK)) return -EINVAL;

    acquire(&in_glock);
    struct in_inst *in = 0;
    for (int i = 0; i < IN_MAX_INSTANCES; i++) {
        if (!in_insts[i].used) {
            in = &in_insts[i];
            break;
        }
    }
    if (!in) {
        release(&in_glock);
        return -ENOSPC;
    }
    acquire(&in->lock);
    memset(in->watches, 0, sizeof(in->watches));
    in->head = in->tail = in->count = 0;
    in->overflow = 0;
    in->next_wd = 1;
    in->refs = 0;
    in->dead = 0;
    in->used = 1;
    release(&in->lock);
    in_active++;
    release(&in_glock);

    struct file *f = filealloc();
    if (!f) {
        acquire(&in_glock);
        in->used = 0;
        in_active--;
        release(&in_glock);
        return -ENFILE;
    }
    int fd = fdalloc(f);
    if (fd < 0) {
        get_fops()->close(f);
        acquire(&in_glock);
        in->used = 0;
        in_active--;
        release(&in_glock);
        return -EMFILE;
    }
    f->f_type = FD_INOTIFY;
    f->f_flags = (flags & IN_NONBLOCK) ? O_NONBLOCK : 0;
    f->private_data = in;
    f->f_extfile = 0;
    f->f_ip = 0;
    safestrcpy(f->f_path, "inotify", sizeof(f->f_path));
    if (flags & IN_CLOEXEC) myproc()->files->cloexec[fd] = 1;
    return fd;
}

uint64 sys_inotify_add_watch(void) {
    int fd;
    char path[MAXPATH];
    uint64 mask64 = 0;
    unsigned int mask;
    argint(0, &fd);
    if (argstr(1, path, sizeof(path)) < 0) return -EFAULT;
    argaddr(2, &mask64);
    mask = (unsigned int)mask64;
    if (path[0] == 0) return -ENOENT;

    in_ensure_init();
    struct in_inst *in = in_from_fd(fd);
    if (!in) return -EBADF;

    unsigned int event_mask = mask & IN_ALL_EVENTS;
    unsigned int flags = mask & ~IN_ALL_EVENTS;
    if (flags & ~(unsigned int)(IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK |
                                IN_MASK_CREATE | IN_MASK_ADD | IN_ONESHOT))
        return -EINVAL;

    char abs[MAXPATH];
    get_absolute_path(path, myproc()->cwd.path, abs);
    struct kstat st;
    int nofollow = (flags & IN_DONT_FOLLOW) != 0;
    if (vfs_ext_stat(abs, &st, nofollow) < 0) return -ENOENT;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    if ((flags & IN_ONLYDIR) && !isdir) return -ENOTDIR;

    acquire(&in->lock);
    struct in_watch *w = 0;
    for (int i = 0; i < IN_MAX_WATCHES; i++) {
        if (in->watches[i].used && in->watches[i].ino == (unsigned int)st.st_ino) {
            w = &in->watches[i];
            break;
        }
    }
    if (w) {
        if (flags & IN_MASK_CREATE) {
            release(&in->lock);
            return -EEXIST;
        }
        if (flags & IN_MASK_ADD)
            w->mask |= event_mask;
        else
            w->mask = event_mask;
        w->oneshot = (flags & IN_ONESHOT) != 0;
        w->excl_unlink = (flags & IN_EXCL_UNLINK) != 0;
        int wd = w->wd;
        release(&in->lock);
        acquire(&in_glock);
        in_recalc_locked();
        release(&in_glock);
        return wd;
    }
    for (int i = 0; i < IN_MAX_WATCHES; i++) {
        if (!in->watches[i].used) {
            w = &in->watches[i];
            break;
        }
    }
    if (!w) {
        release(&in->lock);
        return -ENOSPC;
    }
    w->used = 1;
    w->wd = in->next_wd++;
    w->ino = (unsigned int)st.st_ino;
    w->mask = event_mask;
    w->isdir = isdir;
    w->oneshot = (flags & IN_ONESHOT) != 0;
    w->excl_unlink = (flags & IN_EXCL_UNLINK) != 0;
    int wd = w->wd;
    release(&in->lock);

    acquire(&in_glock);
    in_recalc_locked();
    release(&in_glock);
    return wd;
}

uint64 sys_inotify_rm_watch(void) {
    int fd, wd;
    argint(0, &fd);
    argint(1, &wd);
    in_ensure_init();
    struct in_inst *in = in_from_fd(fd);
    if (!in) return -EBADF;
    acquire(&in->lock);
    struct in_watch *w = 0;
    for (int i = 0; i < IN_MAX_WATCHES; i++) {
        if (in->watches[i].used && in->watches[i].wd == wd) {
            w = &in->watches[i];
            break;
        }
    }
    if (!w) {
        release(&in->lock);
        return -EINVAL;
    }
    struct in_watch tmp = *w;
    in_drop_watch(in, w);
    release(&in->lock);
    acquire(&in_glock);
    in_recalc_locked();
    release(&in_glock);
    (void)tmp;
    return 0;
}

int inotify_read(struct file *f, uint64 addr, int n) {
    struct in_inst *in = f ? (struct in_inst *)f->private_data : 0;
    if (!in) return -EBADF;
    if (n < IN_EVENT_HDR) return -EINVAL;

    int total = 0;
    int rc = 0;
    acquire(&in->lock);
    in->refs++;
    for (;;) {
        if (in->dead) {
            rc = total > 0 ? total : -EBADF;
            break;
        }
        if (in->count == 0 && !in->overflow) {
            if (total > 0) break;
            if (f->f_flags & O_NONBLOCK) {
                rc = -EAGAIN;
                break;
            }
            sleep(&in->count, &in->lock);
            if (myproc()->killed) {
                rc = total > 0 ? total : -EINTR;
                break;
            }
            continue;
        }
        if (in->count > 0) {
            struct in_event *ev = &in->ring[in->head];
            int esz = IN_EVENT_HDR + (int)ev->len;
            if (total + esz > n) {
                if (total == 0) rc = -EINVAL;
                break;
            }
            struct {
                int wd;
                unsigned int mask;
                unsigned int cookie;
                unsigned int len;
            } uh;
            uh.wd = ev->wd;
            uh.mask = ev->mask;
            uh.cookie = ev->cookie;
            uh.len = ev->len;
            in->head = (in->head + 1) % in->cap;
            in->count--;
            if (copyout(myproc()->pagetable, addr + total, (char *)&uh,
                        sizeof(uh)) < 0 ||
                (ev->len &&
                 copyout(myproc()->pagetable, addr + total + sizeof(uh),
                         ev->name, (int)ev->len) < 0)) {
                rc = -EFAULT;
                break;
            }
            total += esz;
            continue;
        }
        /* Queue empty, overflow pending.  Emit it last, as Linux does. */
        if (total + IN_EVENT_HDR > n) break;
        struct {
            int wd;
            unsigned int mask;
            unsigned int cookie;
            unsigned int len;
        } uh;
        uh.wd = -1;
        uh.mask = IN_Q_OVERFLOW;
        uh.cookie = 0;
        uh.len = 0;
        in->overflow = 0;
        if (copyout(myproc()->pagetable, addr + total, (char *)&uh,
                    sizeof(uh)) < 0) {
            rc = -EFAULT;
            break;
        }
        total += IN_EVENT_HDR;
        break;
    }
    release(&in->lock);
    acquire(&in_glock);
    if (--in->refs == 0 && !in->used && in->ring) {
        kfree(in->ring);
        in->ring = 0;
        in->cap = 0;
    }
    release(&in_glock);
    return rc ? rc : total;
}

int inotify_poll(struct file *f, unsigned int events) {
    struct in_inst *in = f ? (struct in_inst *)f->private_data : 0;
    if (!in) return 0;
    (void)events;
    int ready = 0;
    acquire(&in->lock);
    if (in->count > 0 || in->overflow) ready = 1;
    release(&in->lock);
    return ready ? 1 : 0;
}

void inotify_release(void *arg) {
    struct in_inst *in = (struct in_inst *)arg;
    if (!in) return;
    acquire(&in_glock);
    acquire(&in->lock);
    for (int i = 0; i < IN_MAX_WATCHES; i++) in->watches[i].used = 0;
    in->head = in->tail = in->count = 0;
    in->overflow = 0;
    in->used = 0;
    in->dead = 1;
    wakeup(&in->count);
    int free_ring = (in->refs == 0);
    if (free_ring) {
        if (in->ring) kfree(in->ring);
        in->ring = 0;
        in->cap = 0;
    }
    release(&in->lock);
    if (in_active > 0) in_active--;
    in_recalc_locked();
    release(&in_glock);
}
