/*
 * Extended attribute syscalls (Linux asm-generic 5..16).
 *
 * The filesystem data path is lwext4's ext4_{set,get,list,remove}xattr()
 * which already understands the on-disk user./system./trusted./security.
 * prefixes.  This file is the syscall/VFS glue:
 *   - copy paths/names/values from user space,
 *   - AT_FDCWD-relative path resolution (l* variants do not follow the
 *     final symlink, the others do),
 *   - Linux errno ordering (EINVAL/ERANGE/E2BIG/EEXIST/ENODATA/ERANGE),
 *   - fd variants via struct file::f_path,
 *   - the xattr_permission() rule that user.* is only valid on regular
 *     files and directories.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "fs/fcntl.h"
#include "fs/stat.h"
#include "fs/vfs/file.h"
#include "fs/vfs/fs.h"
#include "fs/vfs/ops.h"
#include "fs/vfs_ext4_ext.h"
#include "fs/ext4/ext4.h"
#include "defs.h"
#include "errno.h"

#define XATTR_CREATE 1
#define XATTR_REPLACE 2
#define XATTR_NAME_MAX 255
#define XATTR_SIZE_MAX 65536
#define XATTR_LIST_MAX 65536

#define K_S_IFMT 0170000
#define K_S_IFREG 0100000
#define K_S_IFDIR 0040000

static const char xattr_empty_value;

static int xattr_path_arg(int argi, int follow, char *out) {
    uint64 uaddr;
    char path[MAXPATH];
    char abs[MAXPATH];

    argaddr(argi, &uaddr);
    if (uaddr == 0) return -EFAULT;
    if (argstr(argi, path, MAXPATH) < 0) {
        char c;
        if (copyin(myproc()->pagetable, &c, uaddr, 1) < 0) return -EFAULT;
        return -ENAMETOOLONG;
    }
    if (path[0] == 0) return -ENOENT;

    get_absolute_path(path, myproc()->cwd.path, abs);
    if (follow) {
        vfs_ext_resolve_path(abs, out, MAXPATH);
    } else {
        safestrcpy(out, abs, MAXPATH);
    }
    return 0;
}

static int xattr_name_arg(int argi, char *name, int *len) {
    uint64 uaddr;
    int n;

    argaddr(argi, &uaddr);
    if (uaddr == 0) return -EFAULT;

    n = argstr(argi, name, XATTR_NAME_MAX + 2);
    if (n < 0) {
        char c;
        if (copyin(myproc()->pagetable, &c, uaddr, 1) < 0) return -EFAULT;
        return -ERANGE;
    }
    if (n == 0 || n > XATTR_NAME_MAX) return -ERANGE;
    *len = n;
    return 0;
}

/* user.* attributes are only allowed on regular files and directories. */
static int xattr_user_type_check(const char *path, const char *name, int nofollow) {
    struct kstat st;
    uint32 m;

    if (strncmp(name, "user.", 5) != 0) return 0;
    if (vfs_ext_stat(path, &st, nofollow) < 0) return -ENOENT;
    m = st.st_mode & K_S_IFMT;
    if (m != K_S_IFREG && m != K_S_IFDIR) return -EPERM;
    return 0;
}

static uint64 xattr_set_path(const char *path, const char *name, int nlen, uint64 uvalue,
                             uint64 usize, int flags, int nofollow) {
    void *kbuf = 0;
    size_t dsize = 0;
    int r;

    if (flags & ~(XATTR_CREATE | XATTR_REPLACE)) return -EINVAL;
    if ((flags & (XATTR_CREATE | XATTR_REPLACE)) == (XATTR_CREATE | XATTR_REPLACE))
        return -EINVAL;
    if (usize > XATTR_SIZE_MAX) return -E2BIG;

    r = xattr_user_type_check(path, name, nofollow);
    if (r < 0) return r;

    /*
     * lwext4's ext4_xattr_set() replaces silently; Linux gives the
     * XATTR_CREATE/XATTR_REPLACE flags their filesystem semantics.
     */
    r = ext4_getxattr(path, name, nlen, 0, 0, &dsize);
    /* A freshly-created lwext4 inode has extra_isize but an uninitialised
     * in-inode xattr header; lwext4 reports EIO there, Linux reports
     * ENODATA (the first ext4_xattr_set() initialises the header). */
    if (r == EIO) r = ENODATA;
    if (r != 0 && r != ENODATA) return -r;
    if ((flags & XATTR_REPLACE) && r == ENODATA) return -ENODATA;
    if ((flags & XATTR_CREATE) && r == 0) return -EEXIST;

    if (usize) {
        kbuf = kmalloc(usize);
        if (!kbuf) return -ENOMEM;
        if (copyin(myproc()->pagetable, (char *)kbuf, uvalue, usize) < 0) {
            kfree(kbuf);
            return -EFAULT;
        }
    }

    r = ext4_setxattr(path, name, nlen, kbuf ? kbuf : &xattr_empty_value, usize);
    if (kbuf) kfree(kbuf);
    return r == 0 ? 0 : -r;
}

static uint64 xattr_get_path(const char *path, const char *name, int nlen, uint64 ubuf,
                             uint64 usize) {
    void *kbuf = 0;
    size_t dsize = 0;
    int r;

    if (usize > XATTR_SIZE_MAX) usize = XATTR_SIZE_MAX;
    if (usize) {
        kbuf = kmalloc(usize);
        if (!kbuf) return -ENOMEM;
    }

    r = ext4_getxattr(path, name, nlen, kbuf, usize, &dsize);
    if (r == EIO) r = ENODATA;
    if (r != 0) {
        if (kbuf) kfree(kbuf);
        return -r;
    }
    if (usize && dsize > usize) {
        if (kbuf) kfree(kbuf);
        return -ERANGE;
    }
    if (usize && dsize &&
        copyout(myproc()->pagetable, ubuf, (char *)kbuf, dsize) < 0) {
        if (kbuf) kfree(kbuf);
        return -EFAULT;
    }
    if (kbuf) kfree(kbuf);
    return dsize;
}

static uint64 xattr_list_path(const char *path, uint64 ubuf, uint64 usize) {
    void *kbuf = 0;
    size_t dsize = 0;
    int r;

    if (usize > XATTR_LIST_MAX) usize = XATTR_LIST_MAX;
    if (usize) {
        kbuf = kmalloc(usize);
        if (!kbuf) return -ENOMEM;
    }

    r = ext4_listxattr(path, kbuf, usize, &dsize);
    if (r != 0) {
        if (kbuf) kfree(kbuf);
        return -r;
    }
    if (usize && dsize > usize) {
        if (kbuf) kfree(kbuf);
        return -ERANGE;
    }
    if (usize && dsize &&
        copyout(myproc()->pagetable, ubuf, (char *)kbuf, dsize) < 0) {
        if (kbuf) kfree(kbuf);
        return -EFAULT;
    }
    if (kbuf) kfree(kbuf);
    return dsize;
}

static uint64 xattr_remove_path(const char *path, const char *name, int nlen, int nofollow) {
    size_t dsize = 0;
    int r;

    r = xattr_user_type_check(path, name, nofollow);
    if (r < 0) return r;

    /* lwext4 returns EOK when removing a missing entry; Linux ENODATA. */
    r = ext4_getxattr(path, name, nlen, 0, 0, &dsize);
    if (r == EIO) r = ENODATA;
    if (r != 0) return -r;

    r = ext4_removexattr(path, name, nlen);
    return r == 0 ? 0 : -r;
}

/*
 * fd variants operate on the file the descriptor refers to.  f_path is an
 * absolute ext4 path; follow it so that a descriptor opened on a symlink
 * (this kernel's open() does not follow) still acts on the target, matching
 * Linux file-description semantics.
 */
static int xattr_fd_path(int argi, int follow, char *out) {
    struct file *f;

    if (argfd(argi, 0, &f) < 0) return -EBADF;
    if (!f) return -EBADF;
    if (f->f_type == FD_SOCKET) return -ENOTSUP;
    if (f->f_path[0] == 0) return -ENOTSUP;
    if (follow) {
        vfs_ext_resolve_path(f->f_path, out, MAXPATH);
    } else {
        safestrcpy(out, f->f_path, MAXPATH);
    }
    return 0;
}

uint64 sys_setxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 uvalue, usize;
    int nlen, flags, r;

    argaddr(2, &uvalue);
    argaddr(3, &usize);
    argint(4, &flags);
    r = xattr_path_arg(0, 1, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_set_path(path, name, nlen, uvalue, usize, flags, 0);
}

uint64 sys_lsetxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 uvalue, usize;
    int nlen, flags, r;

    argaddr(2, &uvalue);
    argaddr(3, &usize);
    argint(4, &flags);
    r = xattr_path_arg(0, 0, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_set_path(path, name, nlen, uvalue, usize, flags, 1);
}

uint64 sys_fsetxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 uvalue, usize;
    int nlen, flags, r;

    argaddr(2, &uvalue);
    argaddr(3, &usize);
    argint(4, &flags);
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    r = xattr_fd_path(0, 1, path);
    if (r == -ENOTSUP) return -EPERM; /* sockets/pipes: user.* not valid */
    if (r < 0) return r;
    return xattr_set_path(path, name, nlen, uvalue, usize, flags, 0);
}

uint64 sys_getxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 ubuf, usize;
    int nlen, r;

    argaddr(2, &ubuf);
    argaddr(3, &usize);
    r = xattr_path_arg(0, 1, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_get_path(path, name, nlen, ubuf, usize);
}

uint64 sys_lgetxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 ubuf, usize;
    int nlen, r;

    argaddr(2, &ubuf);
    argaddr(3, &usize);
    r = xattr_path_arg(0, 0, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_get_path(path, name, nlen, ubuf, usize);
}

uint64 sys_fgetxattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    uint64 ubuf, usize;
    int nlen, r;

    argaddr(2, &ubuf);
    argaddr(3, &usize);
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    r = xattr_fd_path(0, 1, path);
    if (r == -ENOTSUP) return -ENODATA; /* sockets/pipes have no xattrs */
    if (r < 0) return r;
    return xattr_get_path(path, name, nlen, ubuf, usize);
}

uint64 sys_listxattr(void) {
    char path[MAXPATH];
    uint64 ubuf, usize;
    int r;

    argaddr(1, &ubuf);
    argaddr(2, &usize);
    r = xattr_path_arg(0, 1, path);
    if (r < 0) return r;
    return xattr_list_path(path, ubuf, usize);
}

uint64 sys_llistxattr(void) {
    char path[MAXPATH];
    uint64 ubuf, usize;
    int r;

    argaddr(1, &ubuf);
    argaddr(2, &usize);
    r = xattr_path_arg(0, 0, path);
    if (r < 0) return r;
    return xattr_list_path(path, ubuf, usize);
}

uint64 sys_flistxattr(void) {
    char path[MAXPATH];
    uint64 ubuf, usize;
    int r;

    argaddr(1, &ubuf);
    argaddr(2, &usize);
    r = xattr_fd_path(0, 1, path);
    if (r == -ENOTSUP) return 0;
    if (r < 0) return r;
    return xattr_list_path(path, ubuf, usize);
}

uint64 sys_removexattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    int nlen, r;

    r = xattr_path_arg(0, 1, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_remove_path(path, name, nlen, 0);
}

uint64 sys_lremovexattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    int nlen, r;

    r = xattr_path_arg(0, 0, path);
    if (r < 0) return r;
    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    return xattr_remove_path(path, name, nlen, 1);
}

uint64 sys_fremovexattr(void) {
    char path[MAXPATH], name[XATTR_NAME_MAX + 2];
    int nlen, r;

    r = xattr_name_arg(1, name, &nlen);
    if (r < 0) return r;
    r = xattr_fd_path(0, 1, path);
    if (r == -ENOTSUP) return -ENODATA;
    if (r < 0) return r;
    return xattr_remove_path(path, name, nlen, 0);
}
