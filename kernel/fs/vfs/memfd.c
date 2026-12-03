#include "types.h"
#include "platform.h"
#include "param.h"
#include "defs.h"
#include "lock/lock.h"
#include "kalloc.h"
#include "fs/stat.h"
#include "fs/vfs/fs.h"
#include "fs/vfs/file.h"
#include "fs/vfs/memfd.h"
#include "fs/fcntl.h"
#include "errno.h"
#include "mem.h"

#include "proc/proc.h"

#define FALLOC_FL_KEEP_SIZE 0x01
#define FALLOC_FL_PUNCH_HOLE 0x02

struct memfd {
    int used;
    int refs;
    int flags;
    uint32 seals;
    uint64 size;
    uint64 cap;
    char name[MEMFD_MAX_NAME];
    char *data;
};

static struct memfd memfds[MEMFD_MAX_FILES];
static struct spinlock memfd_lock;
static int memfd_inited;

static void memfd_lock_init(void) {
    if (!memfd_inited) {
        initlock(&memfd_lock, "memfd");
        memfd_inited = 1;
    }
}

struct memfd *memfd_alloc(const char *name, int flags) {
    struct memfd *m = 0;
    char *data;

    memfd_lock_init();
    data = kcalloc(1, MEMFD_CAPACITY);
    if (data == 0)
        return 0;

    acquire(&memfd_lock);
    for (int i = 0; i < MEMFD_MAX_FILES; i++) {
        if (!memfds[i].used) {
            m = &memfds[i];
            memset(m, 0, sizeof(*m));
            m->used = 1;
            m->refs = 1;
            m->flags = flags;
            m->cap = MEMFD_CAPACITY;
            m->data = data;
            /* Without MFD_ALLOW_SEALING the file is born fully sealed. */
            m->seals = (flags & MFD_ALLOW_SEALING) ? 0 : F_SEAL_SEAL;
            safestrcpy(m->name, name, sizeof(m->name));
            break;
        }
    }
    release(&memfd_lock);
    if (m == 0)
        kfree(data);
    return m;
}

void memfd_ref(struct memfd *m) {
    if (!m) return;
    acquire(&memfd_lock);
    m->refs++;
    release(&memfd_lock);
}

void memfd_free(struct memfd *m) {
    char *data = 0;
    if (!m) return;
    acquire(&memfd_lock);
    if (m->refs > 0)
        m->refs--;
    if (m->refs == 0) {
        data = m->data;
        m->data = 0;
        m->used = 0;
    }
    release(&memfd_lock);
    if (data)
        kfree(data);
}

int memfd_truncate(struct memfd *m, uint64 len) {
    if (!m) return -EBADF;
    if (len > m->cap) return -EFBIG;
    if (len < m->size && (m->seals & F_SEAL_SHRINK)) return -EPERM;
    if (len > m->size && (m->seals & F_SEAL_GROW)) return -EPERM;
    if (len < m->size)
        memset(m->data + len, 0, m->size - len);
    else if (len > m->size)
        memset(m->data + m->size, 0, len - m->size);
    m->size = len;
    return 0;
}

int memfd_read(struct memfd *m, uint64 addr, int n, uint64 off, int user) {
    if (!m) return -EBADF;
    if (n < 0) return -EINVAL;
    if (off >= m->size) return 0;
    if ((uint64)n > m->size - off)
        n = (int)(m->size - off);
    if (n == 0) return 0;
    if (user) {
        if (copyout(myproc()->pagetable, addr, m->data + off, n) < 0)
            return -EFAULT;
    } else {
        memmove((void *)addr, m->data + off, n);
    }
    return n;
}

int memfd_write(struct memfd *m, uint64 addr, int n, uint64 off, int user) {
    uint64 end;
    if (!m) return -EBADF;
    if (n < 0) return -EINVAL;
    if (n == 0) return 0;
    if (m->seals & F_SEAL_WRITE) return -EPERM;
    end = off + (uint64)n;
    if (end < off) return -EFBIG;
    if (end > m->cap) return -EFBIG;
    if (end > m->size && (m->seals & F_SEAL_GROW)) return -EFBIG;
    if (user) {
        if (copyin(myproc()->pagetable, m->data + off, addr, n) < 0)
            return -EFAULT;
    } else {
        memmove(m->data + off, (void *)addr, n);
    }
    if (end > m->size) {
        if (m->size < off)
            memset(m->data + m->size, 0, off - m->size);
        m->size = end;
    }
    return n;
}

static int memfd_index(struct memfd *m) {
    return (int)(m - memfds);
}

int memfd_fstat(struct memfd *m, uint64 addr) {
    struct kstat st;
    struct proc *p = myproc();
    if (!m) return -EBADF;
    memset(&st, 0, sizeof(st));
    st.st_dev = 2;
    st.st_ino = 100000 + (uint64)memfd_index(m);
    st.st_mode = 0100600; /* S_IFREG | 0600 */
    st.st_nlink = 1;
    st.st_uid = 0;
    st.st_gid = 0;
    st.st_size = m->size;
    st.st_blksize = PGSIZE;
    st.st_blocks = (m->size + 511) / 512;
    if (copyout(p->pagetable, addr, (char *)&st, sizeof(st)) < 0)
        return -EFAULT;
    return 0;
}

int memfd_statx(struct memfd *m, uint64 addr) {
    struct statx sx;
    struct proc *p = myproc();
    if (!m) return -EBADF;
    memset(&sx, 0, sizeof(sx));
    sx.stx_blksize = PGSIZE;
    sx.stx_nlink = 1;
    sx.stx_mode = 0100600;
    sx.stx_ino = 100000 + (uint64)memfd_index(m);
    sx.stx_size = m->size;
    sx.stx_blocks = (m->size + 511) / 512;
    sx.stx_mask = 0x7ff;
    if (copyout(p->pagetable, addr, (char *)&sx, sizeof(sx)) < 0)
        return -EFAULT;
    return 0;
}

int memfd_lseek(struct memfd *m, struct file *f, int64 offset, int whence) {
    int64 base;
    if (!m) return -EBADF;
    switch (whence) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = (int64)f->f_pos; break;
        case SEEK_END: base = (int64)m->size; break;
        default: return -EINVAL;
    }
    if (offset > 0 && base > (int64)0x7fffffffffffffffLL - offset)
        return -EINVAL;
    int64 pos = base + offset;
    if (pos < 0) return -EINVAL;
    f->f_pos = (uint64)pos;
    return (int)pos;
}

int memfd_seals(struct memfd *m) {
    if (!m) return -EINVAL;
    return (int)m->seals;
}

/* Any live MAP_SHARED writable mapping of this memfd prevents F_SEAL_WRITE. */
int memfd_has_write_mapping(struct memfd *m) {
    struct proc *vo = proc_vma_owner(myproc());
    for (int i = 0; i < vo->vma_n; i++) {
        struct vma *v = &vo->vmas[i];
        if (!v->valid || !v->f) continue;
        if (v->f->f_type != FD_MEMFD) continue;
        if (v->f->private_data != m) continue;
        if ((v->flags & MAP_SHARED) && (v->prot & PROT_WRITE))
            return 1;
    }
    return 0;
}

int memfd_fcntl(struct memfd *m, struct file *f, int cmd, int arg) {
    if (!m) return -EINVAL;
    switch (cmd) {
        case F_GET_SEALS:
            return (int)m->seals;
        case F_ADD_SEALS:
            if ((f->f_flags & 3) == O_RDONLY)
                return -EPERM;
            if (m->seals & F_SEAL_SEAL)
                return -EPERM;
            if (arg & ~(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW |
                        F_SEAL_WRITE | F_SEAL_FUTURE_WRITE))
                return -EINVAL;
            if ((arg & F_SEAL_WRITE) && memfd_has_write_mapping(m))
                return -EBUSY;
            m->seals |= (uint32)arg;
            return 0;
        default:
            return -EINVAL;
    }
}

int memfd_fallocate(struct memfd *m, int mode, uint64 offset, uint64 length) {
    if (!m) return -EBADF;
    if (mode == 0) {
        uint64 end = offset + length;
        if (end < offset) return -EFBIG;
        if (end > m->cap) return -EFBIG;
        if (end > m->size && (m->seals & F_SEAL_GROW)) return -EPERM;
        if (end > m->size) {
            memset(m->data + m->size, 0, end - m->size);
            m->size = end;
        }
        return 0;
    }
    if ((mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) ==
        (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)) {
        if (m->seals & F_SEAL_WRITE) return -EPERM;
        uint64 end = offset + length;
        if (end > m->size) end = m->size;
        if (offset < end)
            memset(m->data + offset, 0, end - offset);
        return 0;
    }
    return -ENOTSUP;
}
