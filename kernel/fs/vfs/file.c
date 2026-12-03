#include "types.h"
#include "platform.h"
#include "param.h"
#include "defs.h"
#include "lock/lock.h"
#include "fs/stat.h"
#include "fs/vfs/fs.h"
#include "fs/vfs/file.h"
#include "memlayout.h"
#include <fs/ext4/ext4_oflags.h>

#include "proc/proc.h"
#include "fs/vfs_ext4_ext.h"
#include "net/socket.h"

#ifdef LOONGARCH
#include "dev/pci/pci.h"
#endif

struct devsw devsw[NDEV];
struct {
    struct spinlock lock;
    struct file file[NFILE];
} ftable;

struct {
    struct spinlock lock;
    struct ext4_dir dir[NFILE];
    int valid[NFILE];
} ext4_dir_table;

struct {
    struct spinlock lock;
    struct ext4_file file[NFILE];
    int valid[NFILE];
} ext4_file_table;

/* ---- ext4 slot lifecycle diagnostics (temporary) ---- */
#define EXT4_EV_N 128
struct ext4_ev {
    int type;   /* 1=alloc_file 2=free_file 3=alloc_dir 4=free_dir 5=bad_write 6=bad_read */
    int slot;
    int pid;
    char path[72];
};
static struct ext4_ev ext4_evq[EXT4_EV_N];
static int ext4_evi;

void ext4_ev_log(int type, int slot, const char *path) {
    struct ext4_ev *e = &ext4_evq[ext4_evi++ % EXT4_EV_N];
    e->type = type;
    e->slot = slot;
    e->pid = myproc() ? myproc()->pid : -1;
    if (path) {
        strncpy(e->path, path, sizeof(e->path) - 1);
        e->path[sizeof(e->path) - 1] = 0;
    } else {
        e->path[0] = 0;
    }
}

void ext4_ev_dump(void) {
    printf("---- ext4 slot event history (last %d) ----\n", EXT4_EV_N);
    for (int i = 0; i < EXT4_EV_N; i++) {
        struct ext4_ev *e = &ext4_evq[(ext4_evi + i) % EXT4_EV_N];
        if (e->type == 0)
            continue;
        printf("ev t=%d slot=%d pid=%d path=%s\n", e->type, e->slot, e->pid, e->path);
    }
}

int ext4_file_slot(void *p) {
    if (!p) return -1;
    for (int i = 0; i < NFILE; i++)
        if (p == &ext4_file_table.file[i]) return i;
    return -1;
}

int ext4_dir_slot(void *p) {
    if (!p) return -1;
    for (int i = 0; i < NFILE; i++)
        if (p == &ext4_dir_table.dir[i]) return i;
    return -1;
}

int ext4_file_live(void *p) {
    int i = ext4_file_slot(p);
    if (i >= 0) return ext4_file_table.valid[i];
    i = ext4_dir_slot(p);
    if (i >= 0) return ext4_dir_table.valid[i];
    return 0;
}

int ext4_file_refs(void *p) {
    int n = 0;
    for (struct file *g = ftable.file; g < ftable.file + NFILE; g++)
        if (g->f_count > 0 && g->f_extfile == p) n++;
    return n;
}

/* Is this a plausible kernel pointer for a mountpoint? */
int ext4_ptr_ok(void *p) {
    uint64 v = (uint64)p;
#if defined(LOONGARCH)
    /* LoongArch kernel pointers live in the DMWIN window (top nibble 0x9). */
    if ((v >> 60) != 0x9ULL) return 0;
    v &= 0x0FFFFFFFFFFFFFFFULL;
    return v >= 0x80000000ULL && v < 0xC0000000ULL;
#else
    return v >= 0x80000000ULL && v < 0x90000000ULL;
#endif
}

/* Allocate a file structure. */
struct file *filealloc(void) {
    struct file *f;

    acquire(&ftable.lock);
    for (f = ftable.file; f < ftable.file + NFILE; f++) {
        if (f->f_count == 0) {
            /*
             * Reset every per-open field.  A closed slot used to keep the
             * previous owner's f_type/f_extfile/f_pipe; if the next open
             * failed before initialising them (e.g. ENOENT in sys_openat),
             * fileclose() saw the stale type and closed *another* file's
             * ext4 handle or pipe.  That corrupted unrelated live files
             * (ext4_assert(file->mp), bogus f_type on later writev).
             */
            f->f_type = FD_NONE;
            f->f_mode = 0;
            f->f_flags = 0;
            f->f_pos = 0;
            f->f_major = 0;
            f->f_pipe = 0;
            f->f_socket = 0;
            f->f_extfile = 0;
            f->private_data = 0;
            f->f_ip = 0;
            f->f_owner = 0;
            f->removed = 0;
            f->f_count = 1;
            release(&ftable.lock);
            return f;
        }
    }
    release(&ftable.lock);
    return 0;
}

/* True only for pointers into the kernel's static file table.  The file
 * table is a fixed array (not kalloc'd), so a stale ofile[] entry that
 * points at a reused proc slot must be rejected before f_count/f_path are
 * dereferenced. */
int filevalid(struct file *f) {
    return f >= ftable.file && f < ftable.file + NFILE;
}

/* Increment ref count for file f. */
struct file *filedup(struct file *f) {
    if (f == NULL) {
        return NULL;
    }
    acquire(&ftable.lock);
    if (f->f_count < 1) panic("filedup");
    f->f_count++;
    release(&ftable.lock);
    return f;
}

/* Close file f.  (Decrement ref count, close when reaches 0.) */
void fileclose(struct file *f) {
    struct file ff;

    acquire(&ftable.lock);
    if (f->f_count < 1) panic("fileclose");
    if (--f->f_count > 0) {
        release(&ftable.lock);
        return;
    }
    ff = *f;
    f->f_count = 0;
    f->f_type = FD_NONE;
    f->f_extfile = 0;
    f->f_pipe = 0;
    f->f_socket = 0;
    f->removed = 0;
    release(&ftable.lock);

    if (ff.f_type == FD_PIPE) {
        pipeclose(ff.f_pipe, get_fops()->writable(&ff));
    } else if (ff.f_type == FD_SOCKET) {
        socket_close(ff.f_socket);
    } else if (ff.f_type == FD_REG || ff.f_type == FD_DEVICE) {
        /*
         *file中需要得到filesystem的类型
         *但是这里暂时只支持EXT4
         */
        if (vfs_ext_is_dir(ff.f_path) == 0) {
            vfs_ext_dirclose(&ff);
        } else {
            vfs_ext_fclose(&ff);
        }
        if (ff.removed) {
            vfs_ext_rm(ff.f_path);
            ff.removed = 0;
        }
    }
}

/* Get metadata about file f. */
/* addr is a user virtual address, pointing to a struct stat. */
int filestat(struct file *f, uint64 addr) {
    struct proc *p = myproc();
    struct kstat st;
    // Special system files without ext4 backing
    if (f->f_extfile == NULL || ((struct ext4_file *)f->f_extfile)->mp == NULL) {
        memset(&st, 0, sizeof(st));
        st.st_dev = 0;
        st.st_ino = 1;
        st.st_mode = 0x81A4;  // S_IFREG | 0644
        st.st_nlink = 1;
        st.st_uid = 0;
        st.st_gid = 0;
        st.st_rdev = 0;
        {
            const char *sc = synthetic_file_content(f->f_path);
            st.st_size = sc ? (uint64)strlen(sc) : 0;
        }
        st.st_blksize = 4096;
        st.st_blocks = 1;
        st.st_atime_sec = 0;
        st.st_ctime_sec = 0;
        st.st_mtime_sec = 0;
        if (copyout(p->pagetable, addr, (char *)(&st), sizeof(st)) < 0) return -1;
        return 0;
    }
    /*
     * Use the inode behind the open file, not its path.  tmpfile() opens a
     * file and immediately unlinks it; a path-based fstat() then fails and
     * stdio falls back to an unbuffered FILE, making 5M putc/getc calls take
     * minutes instead of milliseconds.
     */
    if (vfs_ext_fstat(f, &st) < 0) {
        return -1;
    }
    if (copyout(p->pagetable, addr, (char *)(&st), sizeof(st)) < 0) return -1;
    return 0;
}

int filestatx(struct file *f, uint64 addr) {
    struct proc *p = myproc();
    struct statx sx;
    struct kstat ks;
    // Special system files without ext4 backing
    if (f->f_extfile == NULL || ((struct ext4_file *)f->f_extfile)->mp == NULL) {
        memset(&sx, 0, sizeof(sx));
        sx.stx_blksize = 4096;
        sx.stx_nlink = 1;
        sx.stx_mode = 0x81A4;  // S_IFREG | 0644
        sx.stx_ino = 1;
        {
            const char *sc = synthetic_file_content(f->f_path);
            sx.stx_size = sc ? (uint64)strlen(sc) : 0;
        }
        sx.stx_blocks = 1;
        if (copyout(p->pagetable, addr, (char *)(&sx), sizeof(sx)) < 0) return -1;
        return 0;
    }
    /* Same reason as filestat(): use the open inode, not the path. */
    if (vfs_ext_fstat(f, &ks) < 0) {
        return -1;
    }
    memset(&sx, 0, sizeof(sx));
    sx.stx_blksize = ks.st_blksize;
    sx.stx_nlink = ks.st_nlink;
    sx.stx_uid = ks.st_uid;
    sx.stx_gid = ks.st_gid;
    sx.stx_mode = (uint16)ks.st_mode;
    sx.stx_ino = ks.st_ino;
    sx.stx_size = ks.st_size;
    sx.stx_blocks = ks.st_blocks;
    sx.stx_atime.tv_sec = ks.st_atime_sec;
    sx.stx_atime.tv_nsec = (uint32)ks.st_atime_nsec;
    sx.stx_ctime.tv_sec = ks.st_ctime_sec;
    sx.stx_ctime.tv_nsec = (uint32)ks.st_ctime_nsec;
    sx.stx_mtime.tv_sec = ks.st_mtime_sec;
    sx.stx_mtime.tv_nsec = (uint32)ks.st_mtime_nsec;
    if (copyout(p->pagetable, addr, (char *)(&sx), sizeof(sx)) < 0) return -1;
    return 0;
}

int read_interrupt(struct file *f, uint64 addr, int n) {
    char buf[1024];
    int len = 0;
    acquire(&interrupt);
    uint64 virtio_counter = get_virtio();
    uint64 clock_counter = get_clock();
    uint64 uart_counter = get_uart();
    release(&interrupt);

#ifdef RISCV
    if (virtio_counter > 0) {
        // printf("get_virtio() = %lu\n", get_virtio());
        len +=
            snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", VIRTIO0_IRQ, virtio_counter);
    }
    if (clock_counter > 0) {
        // printf("get_clock() = %lu\n", get_clock());
        len += snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", CLOCK_IRQ, clock_counter);
    }
    if (uart_counter > 0) {
        // printf("get_uart() = %lu\n", get_uart());
        len += snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", UART0_IRQ, uart_counter);
    }
#elif defined(LOONGARCH)
    if (uart_counter > 0) {
        // printf("get_uart() = %lu\n", get_uart());
        len += snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", UART0_IRQ, uart_counter);
    }
    if (clock_counter > 0) {
        // printf("get_clock() = %lu\n", get_clock());
        len += snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", CLOCK_IRQ, clock_counter);
    }
    if (virtio_counter > 0) {
        // printf("get_virtio() = %lu\n", get_virtio());
        len += snprintf(buf + len, sizeof(buf) - len, "%d:        %lu\n", PCIE_IRQ, virtio_counter);
    }
#endif

    if (f->f_pos >= len) return 0;  // EOF
    int remain = len - f->f_pos;
    int tocopy = (remain < n) ? remain : n;
    if (copyout(myproc()->pagetable, addr, buf + f->f_pos, tocopy) < 0) return -1;
    f->f_pos += tocopy;
    return tocopy;
}

/* Read from file f. */
/*
 * Shared synthetic-file table so fileread() and vfs_ext_lseek() agree on the
 * content and its size.  glibc's NSS does fseeko(/etc/passwd, 0, SEEK_SET),
 * which used to fail with EBADF because the synthetic file had no ext4 handle.
 */
const char *synthetic_file_content(const char *path) {
    const char *content = 0;
    if (strcmp(path, "/proc/meminfo") == 0) {
        content = "MemTotal:         1048576 kB\n"
                  "MemFree:           524288 kB\n"
                  "MemAvailable:      524288 kB\n"
                  "Buffers:                0 kB\n"
                  "Cached:                 0 kB\n"
                  "SwapTotal:              0 kB\n"
                  "SwapFree:               0 kB\n";
    } else if (strcmp(path, "/proc/version") == 0) {
        content = "Linux version 6.6.0 (oscomp) (gcc) #1 SMP\n";
    } else if (strcmp(path, "/proc/filesystems") == 0) {
        content = "nodev\tsysfs\nnodev\tproc\n\text4\n";
    } else if (strcmp(path, "/proc/mounts") == 0) {
        content = "/dev/vda / ext4 rw,relatime 0 0\n";
    } else if (strcmp(path, "/etc/passwd") == 0) {
        content = "root:x:0:0:root:/root:/bin/sh\n"
                  "nobody:x:65534:65534:nobody:/nonexistent:/bin/false\n";
    } else if (strcmp(path, "/etc/group") == 0) {
        content = "root:x:0:\nnogroup:x:65534:\nnobody:x:65534:\n";
    } else if (strcmp(path, "/proc/sys/kernel/pid_max") == 0) {
        content = "32768\n";
    } else if (strcmp(path, "/sys/devices/system/cpu/possible") == 0 ||
               strcmp(path, "/sys/devices/system/cpu/online") == 0 ||
               strcmp(path, "/sys/devices/system/cpu/present") == 0 ||
               strcmp(path, "/sys/devices/system/node/possible") == 0 ||
               strcmp(path, "/sys/devices/system/node/online") == 0) {
        /* libnuma / glibc sysconf only need a valid one-CPU node mask. */
        content = "0\n";
    } else if (strcmp(path, "/sys/devices/system/cpu/cpu0/online") == 0) {
        content = "1\n";
    } else if (strcmp(path, "/sys/devices/system/node/node0/cpulist") == 0) {
        content = "0\n";
    } else if (strcmp(path, "/sys/devices/system/node/node0/meminfo") == 0) {
        content = "Node 0 MemTotal:       1048576 kB\n"
                  "Node 0 MemFree:         524288 kB\n"
                  "Node 0 MemUsed:         524288 kB\n"
                  "Node 0 Active:                0 kB\n"
                  "Node 0 Inactive:              0 kB\n";
    } else if (strcmp(path, "/sys/devices/system/node/node0/cpumap") == 0) {
        content = "00000000,00000001\n";
    } else if (strcmp(path, "/sys/devices/system/node/node0/online") == 0) {
        content = "1\n";
    } else if (strcmp(path, "/proc/cpuinfo") == 0) {
        content = "processor\t: 0\nhart\t: 0\nisa\t: rv64imafdc\n";
    } else if (strcmp(path, "/proc/stat") == 0) {
        content = "cpu  0 0 0 0 0 0 0 0 0 0\n";
    }
    return content;
}

/* addr is a user virtual address. */
int fileread(struct file *f, uint64 addr, int n) {
    int r = 0;

#ifdef LA2K1000
    if (f == NULL) {
        printf("[DBG] fileread: NULL file* addr=%lx n=%d\n", addr, n);
        return -1;
    }
#endif

    // printf("fileread addr = %lx, n = %d\n", addr, n);

    if (get_fops()->readable(f) == 0) return -1;

    if (f->f_type == FD_INTERRUPT) {
        return read_interrupt(f, addr, n);
    }

    if (f->f_type == FD_PIPE) {
        r = piperead(f->f_pipe, addr, n);
    } else if (f->f_type == FD_SOCKET) {
        r = socket_read(f->f_socket, addr, n);
    } else if (f->f_type == FD_DEVICE) {
        if (f->f_major < 0 || f->f_major >= NDEV || !devsw[f->f_major].read) return -1;
        r = devsw[f->f_major].read(1, addr, n);
    } else if (f->f_type == FD_REG) {
        // printf("here1\n");
        r = vfs_ext_read(f, 1, addr, n);
    } else if (f->f_type == 9) {
        /*
         * Synthetic files: /dev/null returns EOF, but /proc/meminfo,
         * /proc/version and friends must return content or LTP's
         * tst_memutils aborts every test with TBROK.
         */
        if (!strcmp(f->f_path, "/dev/urandom") || !strcmp(f->f_path, "/dev/random")) {
            static uint64 rng = 0x9e3779b97f4a7c15ULL;
            char rbuf[256];
            int left = n;
            while (left > 0) {
                int chunk = left > (int)sizeof(rbuf) ? (int)sizeof(rbuf) : left;
                for (int i = 0; i < chunk; i++) {
                    rng ^= rng << 13;
                    rng ^= rng >> 7;
                    rng ^= rng << 17;
                    rbuf[i] = (char)(rng >> 24);
                }
                if (copyout(myproc()->pagetable, addr + (n - left), rbuf, chunk) < 0)
                    return -1;
                left -= chunk;
            }
            return n;
        }
        const char *content = synthetic_file_content(f->f_path);
        if (content == 0) {
            return 0; /* EOF, e.g. /dev/null */
        }
        int clen = (int)strlen(content);
        if (f->f_pos >= clen) return 0;
        int m = n;
        if (m > clen - f->f_pos) m = clen - f->f_pos;
        if (copyout(myproc()->pagetable, addr, (char *)content + f->f_pos, m) < 0) return -1;
        f->f_pos += m;
        return m;
    } else if (f->f_type == 8) {
        /*
         * /dev/zero: every read fills the user buffer with zero bytes and
         * returns the requested count; it never signals EOF.  (/dev/null is
         * f_type == 9 above and correctly returns 0.)  A shared static
         * zero buffer avoids re-zeroing 512 bytes of kernel stack on every
         * read while still chunking large requests.
         */
        if (n <= 0) return 0;
        static char zeros[512];
        int remain = n;
        while (remain > 0) {
            int chunk = remain < (int)sizeof(zeros) ? remain : (int)sizeof(zeros);
            if (copyout(myproc()->pagetable, addr, zeros, chunk) < 0) return -1;
            addr += chunk;
            remain -= chunk;
        }
        return n;
    } else {
        panic("fileread");
    }
    // printf("fileread done r = %d\n", r);

    return r;
}

/* Write to file f. */
/* addr is a user virtual address. */
int filewrite(struct file *f, uint64 addr, int n) {
    int ret = 0;

#ifdef LA2K1000
    if (f == NULL) {
        printf("[DBG] filewrite: NULL file* addr=%lx n=%d\n", addr, n);
        return -1;
    }
#endif
    if (get_fops()->writable(f) == 0) return -1;

    if (f->f_type == FD_REG) {
        uint64 lim = myproc()->rlim_fsize_cur;
        if (lim != (uint64)-1 &&
            (f->f_pos >= lim || (uint64)n > lim - f->f_pos))
            return -EFBIG;
    }

    if (f->f_type == FD_INTERRUPT) return -1;

    if (f->f_type == FD_PIPE) {
        ret = pipewrite(f->f_pipe, addr, n);
    } else if (f->f_type == FD_SOCKET) {
        ret = socket_write(f->f_socket, addr, n);
    } else if (f->f_type == FD_DEVICE) {
        // printf("filewrite: device write, major=%d, NDEV=%d\n", f->f_major, NDEV);
        if (f->f_major < 0 || f->f_major >= NDEV) {
            // printf("filewrite: invalid major number %d\n", f->f_major);
            return -1;
        }
        if (!devsw[f->f_major].write) {
            // printf("filewrite: no write function for device %d\n", f->f_major);
            return -1;
        }
        // printf("filewrite: calling device write function\n");
        ret = devsw[f->f_major].write(1, addr, n);
        // printf("filewrite: device write returned %d\n", ret);
    } else if (f->f_type == FD_REG) {
        ret = vfs_ext_write(f, 1, addr, n);
    } else if (f->f_type == 9) {
        /*
         * Synthetic files: /dev/null, /dev/rtc and the procfs stubs.  Reads
         * are handled in fileread(); writes are accepted and discarded.
         * LTP tests redirect stdio to /dev/null and musl emits the final
         * flush with writev(), which reached the old panic("filewrite").
         */
        ret = n;
    } else if (f->f_type == 8) {
        /* /dev/zero: accept and discard writes. */
        ret = n;
    } else {
        printf("FILEWRITE bad: f_type=%d f_mode=%x f_flags=%x pid=%d name=%s\n",
               (int)f->f_type, f->f_mode, f->f_flags, myproc()->pid, myproc()->name);
        return -1;
    }

    return ret;
}

int filewriteat(struct file *f, uint64 addr, int n, uint64 offset) {
    int r = 0;

    if (get_fops()->writable(f) == 0) return -1;

    if (f->f_type == FD_REG) {
        uint64 lim = myproc()->rlim_fsize_cur;
        if (lim != (uint64)-1 &&
            (offset >= lim || (uint64)n > lim - offset))
            return -EFBIG;
        r = vfs_ext_writeat(f, 0, addr, n, offset);
    } else {
        return -1;
    }

    return r;
}

int filereadat(struct file *f, uint64 addr, int n, uint64 offset) {
    int r = 0;

    if (get_fops()->readable(f) == 0) return -1;
    if (f->f_type == FD_REG) {
        r = vfs_ext_readat(f, 0, addr, n, offset);
    }
    return r;
}

char filereadable(struct file *f) {
    char readable = !(f->f_flags & O_WRONLY);
    return readable;
}

char filewriteable(struct file *f) {
    char writeable = (f->f_flags & O_WRONLY) || (f->f_flags & O_RDWR);
    return writeable;
}

struct file_operations file_ops = {
    .dup = &filedup,
    .close = &fileclose,
    .read = &fileread,
    .readat = &filereadat,
    .write = &filewrite,
    .writeat = &filewriteat,
    .fstat = &filestat,
    .statx = &filestatx,
    .writable = &filewriteable,
    .readable = &filereadable,
};

struct file_operations *get_fops() { return &file_ops; }

void fileinit(void) {
    socket_init();
    initlock(&ftable.lock, "ftable");
    initlock(&ext4_dir_table.lock, "ext4_dir_table");
    initlock(&ext4_file_table.lock, "ext4_file_table");
    memset(ftable.file, 0, sizeof(ftable.file));
}

struct ext4_dir *alloc_ext4_dir(void) {
    int i;
    acquire(&ext4_dir_table.lock);
    for (i = 0; i < NFILE; i++) {
        if (ext4_dir_table.valid[i] == 0) {
            ext4_dir_table.valid[i] = 1;
            break;
        }
    }
    release(&ext4_dir_table.lock);
    if (i == NFILE) {
        return NULL;
    }
    return &ext4_dir_table.dir[i];
}

struct ext4_file *alloc_ext4_file(void) {
    int i;
    acquire(&ext4_file_table.lock);
    for (i = 0; i < NFILE; i++) {
        if (ext4_file_table.valid[i] == 0) {
            ext4_file_table.valid[i] = 1;
            break;
        }
    }
    release(&ext4_file_table.lock);
    if (i == NFILE) {
        return NULL;
    }
    return &ext4_file_table.file[i];
}

void free_ext4_dir(struct ext4_dir *dir) {
    int i;
    acquire(&ext4_dir_table.lock);
    for (i = 0; i < NFILE; i++) {
        if (dir == &ext4_dir_table.dir[i]) {
            ext4_ev_log(4, i, 0);
            ext4_dir_table.valid[i] = 0;
            break;
        }
    }
    release(&ext4_dir_table.lock);
}

void free_ext4_file(struct ext4_file *file) {
    int i;
    ext4_ev_log(2, ext4_file_slot(file), 0);
    acquire(&ext4_file_table.lock);
    for (i = 0; i < NFILE; i++) {
        if (file == &ext4_file_table.file[i]) {
            ext4_file_table.valid[i] = 0;
            break;
        }
    }
    release(&ext4_file_table.lock);
}
