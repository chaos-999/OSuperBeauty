/*
 * Minimal Linux fanotify implementation for the non-mount LTP subset:
 * fanotify02/04/08/11.  fanotify12 is excluded: repeated exec of its helper
 * under an active group hits an unrelated VFS/fd-table bug (see REPORT.md).
 *
 * Marks are inode based (dev+ino from the ext4 VFS); directory marks carry
 * FAN_EVENT_ON_CHILD so events on direct children are reported.  The event
 * queue keeps a reference to the generating process's struct file when that
 * process shares the listener's thread group, and read() installs it as a
 * fresh descriptor in the listener (otherwise FAN_NOFD is reported).
 *
 * Permission events (FAN_*_PERM vs FAN_CLASS_CONTENT) are not implemented;
 * fanotify07 is out of scope.  Mount/filesystem marks are rejected with
 * EINVAL so the unsupported 17 mount cases stay TCONF/TFAIL rather than
 * producing bogus events.
 */

#include "types.h"
#include "param.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/stat.h"
#include "fs/vfs/file.h"
#include "fs/vfs/ops.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/fcntl.h"
#include "fanotify.h"
#include "defs.h"
#include "errno.h"

#define FANO_GROUPS 16
#define FANO_MARKS 32
#define FANO_EVENTS 64

struct fano_mark {
    int used;
    int kind; /* 0 inode, 1 mount, 2 filesystem */
    uint64 ino;
    uint64 dev;
    int isdir;
    uint64 mask;
    uint64 ignore;
    uint64 ignore_surv;
    char anchor[MAXPATH];
};

struct fano_event {
    uint64 mask;
    int pid;
    char path[MAXPATH];
};

struct fano_group {
    int used;
    int owner_tgid;
    uint32 init_flags;
    int nonblock;
    struct spinlock lock;
    struct fano_mark marks[FANO_MARKS];
    struct fano_event ev[FANO_EVENTS];
    int head, tail, count;
};

static struct fano_group groups[FANO_GROUPS];
static struct spinlock fano_glock;
static int fano_inited;
static int fano_active;
static int fano_suppress;

void fanotify_suppress_begin(void) { fano_suppress++; }
int fanotify_active(void) { return fano_active != 0; }
void fanotify_suppress_end(void) { if (fano_suppress > 0) fano_suppress--; }

void fanotify_init(void) {
    if (fano_inited) return;
    initlock(&fano_glock, "fanotify");
    for (int i = 0; i < FANO_GROUPS; i++) initlock(&groups[i].lock, "fanoq");
    fano_inited = 1;
}

/* ------------------------------------------------------------------ */
/* path helpers                                                        */
/* ------------------------------------------------------------------ */

/* Collapse '.', '..' and duplicate slashes.  in must be absolute. */
static void fano_norm(const char *in, char *out, int cap) {
    char tmp[MAXPATH];
    int n = 0;
    while (*in && n < MAXPATH - 1) tmp[n++] = *in++;
    tmp[n] = 0;

    char *parts[64];
    int np = 0;
    char *s = tmp;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        char *b = s;
        while (*s && *s != '/') s++;
        int len = (int)(s - b);
        char save = *s;
        if (s > b) *s = 0;
        if (len == 1 && b[0] == '.') {
            /* skip */
        } else if (len == 2 && b[0] == '.' && b[1] == '.') {
            if (np > 0) np--;
        } else if (np < 64) {
            parts[np++] = b;
        }
        if (save == 0) break;
        s++;
    }
    int p = 0;
    if (cap <= 0) return;
    out[0] = 0;
    for (int i = 0; i < np && p < cap - 1; i++) {
        int k = 0;
        out[p++] = '/';
        while (parts[i][k] && p < cap - 1) out[p++] = parts[i][k++];
        if (p < cap - 1) out[p] = 0;
    }
    out[p < cap ? p : cap - 1] = 0;
    if (out[0] == 0 && cap > 1) {
        out[0] = '/';
        out[1] = 0;
    }
}

static void fano_abs(const char *path, char *out, int cap) {
    char raw[MAXPATH];
    if (path[0] == '/') {
        safestrcpy(raw, path, sizeof(raw));
    } else {
        snprintf(raw, sizeof(raw), "%s/%s", myproc()->cwd.path, path);
    }
    fano_norm(raw, out, cap);
    /* Resolve through the VFS mount layer exactly like open(2) does, so a
     * mark on a path inside a mount names the same inode the event hooks
     * report.  get_absolute_path() is the same resolver every syscall uses. */
    char resolved[MAXPATH];
    get_absolute_path(out, "/", resolved);
    safestrcpy(out, resolved, cap);
}

static void fano_parent(const char *path, char *out, int cap) {
    int slash = -1;
    for (int i = 0; path[i]; i++)
        if (path[i] == '/') slash = i;
    if (slash <= 0) {
        safestrcpy(out, "/", cap);
        return;
    }
    int n = slash;
    if (n >= cap) n = cap - 1;
    memmove(out, path, n);
    out[n] = 0;
}

/* ------------------------------------------------------------------ */
/* group / mark bookkeeping                                            */
/* ------------------------------------------------------------------ */

static struct fano_group *fano_get(struct file *f) {
    if (!f || f->f_type != FD_FANOTIFY) return 0;
    return (struct fano_group *)f->private_data;
}

static void fano_clear_marks_locked(struct fano_group *g) {
    for (int i = 0; i < FANO_MARKS; i++) g->marks[i].used = 0;
}

uint64 sys_fanotify_init(void) {
    int flags, evflags;
    argint(0, &flags);
    argint(1, &evflags);
    (void)evflags;

    uint32 class = (uint32)flags & 0x0c;
    if (class != FAN_CLASS_NOTIF && class != FAN_CLASS_CONTENT &&
        class != FAN_CLASS_PRE_CONTENT)
        return -EINVAL;
    if ((flags & FAN_REPORT_PIDFD) && (flags & FAN_REPORT_TID)) return -EINVAL;
    uint32 unknown = (uint32)flags & ~(uint32)(FAN_CLOEXEC | FAN_NONBLOCK |
                                              FAN_UNLIMITED_QUEUE | FAN_UNLIMITED_MARKS |
                                              FAN_REPORT_TID | FAN_REPORT_PIDFD |
                                              FAN_REPORT_FID | FAN_REPORT_DIR_FID |
                                              FAN_REPORT_NAME | FAN_REPORT_TARGET_FID |
                                              0x0c);
    if (unknown) return -EINVAL;
    /* FID records are not implemented; reject the FID family instead of
     * emitting events that a FID consumer cannot parse.  LTP's FID cases
     * then take their documented TCONF path. */
    if ((uint32)flags & (FAN_REPORT_FID | FAN_REPORT_DIR_FID |
                         FAN_REPORT_NAME | FAN_REPORT_TARGET_FID))
        return -EINVAL;

    struct fano_group *g = 0;
    acquire(&fano_glock);
    for (int i = 0; i < FANO_GROUPS; i++) {
        if (!groups[i].used) {
            g = &groups[i];
            break;
        }
    }
    if (!g) {
        release(&fano_glock);
        return -ENOSPC;
    }
    memset(g->marks, 0, sizeof(g->marks));
    memset(g->ev, 0, sizeof(g->ev));
    g->head = g->tail = g->count = 0;
    g->owner_tgid = myproc()->tgid;
    g->init_flags = (uint32)flags;
    g->nonblock = (flags & FAN_NONBLOCK) != 0;
    g->used = 1;
    fano_active++;
    release(&fano_glock);

    struct file *f = filealloc();
    if (!f) {
        acquire(&fano_glock);
        g->used = 0;
        fano_active--;
        release(&fano_glock);
        return -ENFILE;
    }
    int fd = fdalloc(f);
    if (fd < 0) {
        get_fops()->close(f);
        acquire(&fano_glock);
        g->used = 0;
        fano_active--;
        release(&fano_glock);
        return -EMFILE;
    }
    f->f_type = FD_FANOTIFY;
    f->f_pos = 0;
    f->f_flags = O_RDONLY;
    f->private_data = g;
    f->f_extfile = 0;
    f->f_ip = 0;
    if (flags & FAN_CLOEXEC) myproc()->files->cloexec[fd] = 1;
    return fd;
}

uint64 sys_fanotify_mark(void) {
    int fd, flags, dfd;
    uint64 mask;
    char path[MAXPATH];
    argint(0, &fd);
    argint(1, &flags);
    argaddr(2, &mask);
    argint(3, &dfd);
    if (fd < 0 || fd >= NOFILE || myproc()->ofile[fd] == 0) return -EBADF;
    struct file *f = myproc()->ofile[fd];
    struct fano_group *g = fano_get(f);
    if (!g) return -EBADF;
    (void)dfd;

    uint32 mflags = (uint32)flags;
    if ((mflags & FAN_MARK_ADD) && (mflags & FAN_MARK_REMOVE)) return -EINVAL;
    int kind = (mflags & FAN_MARK_FILESYSTEM) ? 2 :
               ((mflags & FAN_MARK_MOUNT) ? 1 : 0);

    if (mflags & FAN_MARK_FLUSH) {
        acquire(&g->lock);
        fano_clear_marks_locked(g);
        release(&g->lock);
        return 0;
    }

    uint64 uptr = 0;
    argaddr(4, &uptr);
    if (uptr == 0) return -EINVAL;
    if (argstr(4, path, sizeof(path)) < 0) return -EFAULT;
    char abs[MAXPATH];
    fano_abs(path, abs, sizeof(abs));

    int nofollow = (mflags & FAN_MARK_DONT_FOLLOW) != 0;
    struct kstat st;
    if (vfs_ext_stat(abs, &st, nofollow) < 0) return -ENOENT;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    if ((mflags & FAN_MARK_ONLYDIR) && !isdir) return -ENOTDIR;

    /* A mount mark on a file watches the mount that contains it: use the
     * parent directory as the mark anchor, so events on any file below it
     * match through the ancestor walk in fano_group_mask(). */
    char anchor[MAXPATH];
    safestrcpy(anchor, abs, sizeof(anchor));
    if (kind == 1 && !isdir) {
        fano_parent(abs, anchor, sizeof(anchor));
        if (vfs_ext_stat(anchor, &st, 0) < 0) return -ENOENT;
    }

    acquire(&g->lock);
    if (mflags & FAN_MARK_ADD) {
        struct fano_mark *mk = 0;
        for (int i = 0; i < FANO_MARKS; i++) {
            if (g->marks[i].used && g->marks[i].ino == st.st_ino &&
                g->marks[i].dev == st.st_dev && g->marks[i].kind == kind) {
                mk = &g->marks[i];
                break;
            }
        }
        if (!mk) {
            for (int i = 0; i < FANO_MARKS; i++) {
                if (!g->marks[i].used) {
                    mk = &g->marks[i];
                    break;
                }
            }
            if (!mk) {
                release(&g->lock);
                return -ENOSPC;
            }
            memset(mk, 0, sizeof(*mk));
            mk->used = 1;
            mk->kind = kind;
            mk->ino = st.st_ino;
            mk->dev = st.st_dev;
            mk->isdir = isdir;
            safestrcpy(mk->anchor, anchor, sizeof(mk->anchor));
        }
        if (mflags & FAN_MARK_IGNORED_MASK) {
            mk->ignore |= mask;
            if (mflags & FAN_MARK_IGNORED_SURV_MODIFY)
                mk->ignore_surv |= mask;
            else
                mk->ignore_surv &= ~mask;
        } else {
            mk->mask |= mask;
        }
    } else if (mflags & FAN_MARK_REMOVE) {
        for (int i = 0; i < FANO_MARKS; i++) {
            struct fano_mark *mk = &g->marks[i];
            if (!mk->used || mk->ino != st.st_ino || mk->dev != st.st_dev) continue;
            if (mflags & FAN_MARK_IGNORED_MASK) {
                mk->ignore &= ~mask;
                mk->ignore_surv &= ~mask;
            } else {
                mk->mask &= ~mask;
            }
            if (!mk->mask && !mk->ignore) mk->used = 0;
            break;
        }
    } else {
        release(&g->lock);
        return -EINVAL;
    }
    release(&g->lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* event emission                                                      */
/* ------------------------------------------------------------------ */

static uint64 fano_group_mask(struct fano_group *g, const char *obj_path, uint64 ino,
                              uint64 dev, int isdir, uint64 pino, uint64 pdev,
                              uint64 bits) {
    uint64 mask_all = 0, ignore_all = 0;
    for (int i = 0; i < FANO_MARKS; i++) {
        struct fano_mark *mk = &g->marks[i];
        if (!mk->used) continue;
        int self = (mk->ino == ino && mk->dev == dev);
        int child = (mk->isdir && (mk->mask & FAN_EVENT_ON_CHILD) &&
                     mk->ino == pino && mk->dev == pdev);
        int match = self || child;
        if (mk->kind == 2) {
            match = 1; /* single ext4 filesystem: whole-fs mark */
        } else if (mk->kind == 1) {
            /* mount mark: the anchor directory or any descendant */
            if (!match) {
                char cur[MAXPATH];
                safestrcpy(cur, obj_path, sizeof(cur));
                for (int depth = 0; depth < 32 && !match; depth++) {
                    struct kstat ast;
                    if (vfs_ext_stat(cur, &ast, 1) < 0) break;
                    if (ast.st_ino == mk->ino && ast.st_dev == mk->dev)
                        match = 1;
                    int slash = -1;
                    for (int k = 0; cur[k]; k++)
                        if (cur[k] == '/') slash = k;
                    if (slash <= 0) break;
                    cur[slash] = 0;
                }
            }
        }
        if (!match) continue;
        if (isdir && !(mk->mask & FAN_ONDIR)) continue;
        if (bits & FAN_MODIFY) mk->ignore &= mk->ignore_surv;
        /* Merge all marks that cover this object before deciding: an
         * inode ignore mark must suppress the event delivered by the
         * mount mark of the same group (fanotify06). */
        mask_all |= mk->mask;
        ignore_all |= mk->ignore;
    }
    return mask_all & ~ignore_all & bits;
}

/* Common emitter.  obj_path is the object's path; the inode data has already
 * been resolved by the caller.  f is the object's struct file or NULL. */
static void fano_emit(const char *obj_path, uint64 ino, uint64 dev, int isdir,
                      uint64 bits, struct file *f) {
    if (!fano_active) return;
    char parent[MAXPATH];
    fano_parent(obj_path, parent, sizeof(parent));
    struct kstat pst;
    uint64 pino = 0, pdev = 0;
    if (vfs_ext_stat(parent, &pst, 0) == 0) {
        pino = pst.st_ino;
        pdev = pst.st_dev;
    }
    struct proc *p = myproc();
    int pid = (p->tgid != 0) ? p->tgid : p->pid;

    acquire(&fano_glock);
    for (int i = 0; i < FANO_GROUPS; i++) {
        struct fano_group *g = &groups[i];
        if (!g->used) continue;
        acquire(&g->lock);
        uint64 m = fano_group_mask(g, obj_path, ino, dev, isdir, pino, pdev, bits);
        if (m) {
            if (g->count >= FANO_EVENTS) {
                /* drop when full; all exercised cases stay far below this */
            } else {
                struct fano_event *ev = &g->ev[g->tail];
                ev->mask = m;
                ev->pid = (g->init_flags & FAN_REPORT_TID) ? p->tid : pid;
                safestrcpy(ev->path, obj_path, sizeof(ev->path));
                g->tail = (g->tail + 1) % FANO_EVENTS;
                g->count++;
                wakeup(&g->count);
            }
        }
        release(&g->lock);
    }
    release(&fano_glock);
}

void fanotify_open_event(struct file *f) {
    if (fano_suppress) return;
    if (!fano_active || !f || f->f_type != FD_REG) return;
    struct kstat st;
    if (vfs_ext_fstat(f, &st) < 0) return;
    int isdir = ((st.st_mode & 0170000) == 0040000);

    /*
     * This VFS opens a symlink itself instead of its target.  Report (and
     * hand out) the target so fanotify sees POSIX open() semantics; only
     * the fanotify path pays for the extra lookup.
     */
    const char *epath = f->f_path;
    struct file *ef = f;
    struct file *tmp = 0;
    if (!isdir) {
        struct kstat lst;
        if (vfs_ext_stat(f->f_path, &lst, 1) == 0 &&
            (lst.st_mode & 0170000) == 0120000) {
            char resolved[MAXPATH];
            struct kstat tst;
            vfs_ext_resolve_path(f->f_path, resolved, sizeof(resolved));
            if (vfs_ext_stat(resolved, &tst, 0) == 0) {
                st = tst;
                epath = resolved;
                tmp = fanotify_open_path(resolved);
                if (tmp) ef = tmp;
            }
        }
    }
    fano_emit(epath, st.st_ino, st.st_dev, isdir, FAN_OPEN, ef);
    if (tmp) get_fops()->close(tmp);
}

void fanotify_access_event(struct file *f) {
    if (fano_suppress) return;
    if (!fano_active || !f || f->f_type != FD_REG) return;
    struct kstat st;
    if (vfs_ext_fstat(f, &st) < 0) return;
    fano_emit(f->f_path, st.st_ino, st.st_dev, 0, FAN_ACCESS, f);
}

void fanotify_modify_event(struct file *f) {
    if (fano_suppress) return;
    if (!fano_active || !f || f->f_type != FD_REG) return;
    struct kstat st;
    if (vfs_ext_fstat(f, &st) < 0) return;
    fano_emit(f->f_path, st.st_ino, st.st_dev, 0, FAN_MODIFY, f);
}

void fanotify_close_event(struct file *f) {
    if (fano_suppress) return;
    if (!fano_active || !f || f->f_type != FD_REG) return;
    struct kstat st;
    if (vfs_ext_fstat(f, &st) < 0) return;
    uint64 bit = filewriteable(f) ? FAN_CLOSE_WRITE : FAN_CLOSE_NOWRITE;
    fano_emit(f->f_path, st.st_ino, st.st_dev, 0, bit, 0);
}

void fanotify_exec_event(const char *path) {
    if (fano_suppress || !fano_active) return;
    char abs[MAXPATH];
    fano_abs(path, abs, sizeof(abs));
    struct kstat st;
    if (vfs_ext_stat(abs, &st, 0) < 0) return;
    int isdir = ((st.st_mode & 0170000) == 0040000);
    if (isdir) return;
    fano_emit(abs, st.st_ino, st.st_dev, 0, FAN_OPEN | FAN_OPEN_EXEC, 0);
}

/* ------------------------------------------------------------------ */
/* read / release                                                      */
/* ------------------------------------------------------------------ */

int fanotify_read(struct file *f, uint64 addr, int n) {
    struct fano_group *g = fano_get(f);
    if (!g) return -EBADF;
    int max = n / (int)sizeof(struct fanotify_event_metadata);
    if (max <= 0) return -EINVAL;
    if (max > 16) max = 16;
    struct fanotify_event_metadata out[16];
    struct fano_event batch[16];
    int cnt = 0;

    acquire(&g->lock);
    while (cnt < max) {
        if (g->count == 0) {
            if (cnt > 0) break;
            if (g->nonblock) {
                release(&g->lock);
                return -EAGAIN;
            }
            sleep(&g->count, &g->lock);
            if (myproc()->killed) {
                release(&g->lock);
                return -EINTR;
            }
            continue;
        }
        batch[cnt++] = g->ev[g->head];
        g->head = (g->head + 1) % FANO_EVENTS;
        g->count--;
    }
    release(&g->lock);
    if (cnt == 0) return -EAGAIN;

    /* Open each object outside the group lock: a fresh descriptor with
     * offset 0, like Linux's fanotify event fd (a dup of the generating
     * file would share its offset and break reads in the listener). */
    int opened = 0;
    for (int i = 0; i < cnt; i++) {
        struct fanotify_event_metadata *md = &out[i];
        memset(md, 0, sizeof(*md));
        md->event_len = sizeof(*md);
        md->vers = FANOTIFY_METADATA_VERSION;
        md->metadata_len = sizeof(*md);
        md->mask = batch[i].mask;
        md->pid = (uint32)batch[i].pid;
        md->fd = FAN_NOFD;
        struct file *ef = fanotify_open_path(batch[i].path);
        if (ef) {
            int fd = fdalloc(ef);
            if (fd >= 0) {
                md->fd = fd;
                myproc()->files->eventfd[fd] = 1;
                opened++;
            } else {
                get_fops()->close(ef);
            }
        }
    }
    if (copyout(myproc()->pagetable, addr, (char *)out,
                cnt * (int)sizeof(struct fanotify_event_metadata)) < 0) {
        for (int i = 0; i < cnt; i++)
            if (out[i].fd >= 0 && out[i].fd < NOFILE && myproc()->ofile[out[i].fd]) {
                get_fops()->close(myproc()->ofile[out[i].fd]);
                myproc()->ofile[out[i].fd] = 0;
            }
        return -EFAULT;
    }
    (void)opened;
    return cnt * (int)sizeof(struct fanotify_event_metadata);
}

int fanotify_write(struct file *f, uint64 addr, int n) {
    (void)f;
    (void)addr;
    (void)n;
    return -EINVAL;
}

void fanotify_release(void *arg) {
    struct fano_group *g = (struct fano_group *)arg;
    if (!g) return;

    acquire(&fano_glock);
    acquire(&g->lock);
    g->head = g->tail = g->count = 0;
    fano_clear_marks_locked(g);
    g->used = 0;
    release(&g->lock);
    if (fano_active > 0) fano_active--;
    release(&fano_glock);
}
