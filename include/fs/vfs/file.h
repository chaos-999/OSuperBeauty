#pragma once

#include "param.h"
#include "types.h"
#include "lock/lock.h"
#include "fs/ext4/ext4.h"

struct file;

struct file_operations {
    struct file *(*dup)(struct file *self);
    int (*read)(struct file *self, uint64 addr, int n);
    int (*readat)(struct file *self, uint64 addr, int n, uint64 offset);
    int (*write)(struct file *self, uint64 addr, int n);
    int (*writeat)(struct file *self, uint64 addr, int n, uint64 offset);
    void (*close)(struct file *self);
    char (*writable)(struct file *self);
    char (*readable)(struct file *self);
    int (*fstat)(struct file *self, uint64 addr);
    int (*statx)(struct file *self, uint64 addr);
};

extern struct file_operations file_ops;

struct file_vnode {
    char path[MAXPATH];    /* full path */
    struct filesystem *fs; /* filesystem */
    void *data;            /* file-specific data */
};

#define FD_INTERRUPT 18

/*
 * Dynamic procfs entries.  They cannot use the static synthetic_file_content
 * table because their contents depend on the calling process (/proc/self/maps,
 * /proc/<pid>/stat).  The open path stores the requested path in f_path and
 * fileread() regenerates the text on every read.
 */
#define FD_PROC_MAPS 10
#define FD_PROC_STAT 11
#define FD_PROC_NETSTAT 12
#define FD_PROC_STATUS 20
#define FD_PROC_TASKDIR 21
#define FD_PROC_COMM 22

int proc_synthetic_type(const char *path);
int proc_synthetic_read(struct file *f, uint64 addr, int n);
int proc_task_dir_open(const char *path, int *tgid);
int proc_task_getdents(struct file *f, char *buf, int len);

struct socket;

struct file {
    enum {
        FD_NONE,
        FD_PIPE,
        FD_REG,
        FD_DEVICE,
        FD_SOCKET,
        FD_MEMFD,
        FD_FIFO,
        FD_MQ = 7,
        FD_EPOLL = 13,
        FD_TIMERFD = 14,
        FD_SIGNALFD = 15,
        FD_EVENTFD = 16,
        FD_INOTIFY = 17,
        FD_FANOTIFY = 19,
        FD_RAMFS = 20
    } f_type;
    uint8 f_mode; /* 访问模式 */
    int f_flags;  /* 进程打开的时候的标志 (扩展为int以支持更多标志位) */
    uint64 f_pos; /* 偏移量 */
    uint16 f_count;
    short f_major;
    char f_atime_checked; /* relatime: first read of this open checked atime */
    void *private_data;   /* 隐私数据 */
    int f_owner;          /* 拥有file的进程 */
    struct inode *f_ip;   /* FD_REG and FD_DEVICE */
    struct pipe *f_pipe;  /* FD_PIPE */
    struct socket *f_socket; /* FD_SOCKET */
    void *f_extfile;      /* For EXT4 ext_dir || ext_file */
    char f_path[MAXPATH]; /* 文件路径 */
};

struct devsw {
    int (*read)(int, uint64, int);
    int (*write)(int, uint64, int);
};

extern struct devsw devsw[];

struct iovec {
    void *iov_base;  // 缓冲区起始地址
    int iov_len;     // 缓冲区长度
};

#define IOV_MAX 1024

/*
 * Kernel-side mirror of the 64-bit Linux struct flock.  Layout must match
 * the riscv64/loongarch64 user ABI: two shorts, four bytes padding, two
 * 64-bit offsets, a 32-bit pid and four bytes tail padding (32 bytes).
 */
struct kflock {
    short l_type;
    short l_whence;
    int64 l_start;
    int64 l_len;
    int l_pid;
    int __pad;
};

void posix_lock_init(void);
void kernel_flock_init(void);
void kernel_flock_close(struct file *f);
int posix_lock_getlk(struct file *f, struct kflock *fl);
int posix_lock_setlk(struct file *f, struct kflock *fl, int wait);
void posix_lock_release(struct file *f, int pid);

void fileinit(void);
struct ext4_dir *alloc_ext4_dir(void);
struct ext4_file *alloc_ext4_file(void);
void ext4_ev_log(int type, int slot, const char *path);
void ext4_ev_dump(void);
int ext4_file_slot(void *p);
int ext4_file_live(void *p);
int fanotify_active(void);
int inotify_watching(void);
int ext4_dir_slot(void *p);
int ext4_is_dir_handle(void *p);
int ext4_file_ino_open_count(uint32_t ino);
int ext4_mark_orphans_by_ino(uint32_t ino);
int ext4_file_is_orphan(void *p);
int ext4_file_refs(void *p);
int ext4_ptr_ok(void *p);
void free_ext4_dir(struct ext4_dir *dir);
void free_ext4_file(struct ext4_file *file);
struct file_operations *get_fops();
struct file *filealloc(void);
