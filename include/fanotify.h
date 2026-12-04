#pragma once

#include "types.h"

/* Linux asm-generic fanotify ABI (syscalls 262/263). */
#define FAN_ACCESS 0x00000001
#define FAN_MODIFY 0x00000002
#define FAN_ATTRIB 0x00000004
#define FAN_CLOSE_WRITE 0x00000008
#define FAN_CLOSE_NOWRITE 0x00000010
#define FAN_OPEN 0x00000020
#define FAN_OPEN_EXEC 0x00001000
#define FAN_ONDIR 0x40000000
#define FAN_EVENT_ON_CHILD 0x08000000
#define FAN_CLOSE (FAN_CLOSE_WRITE | FAN_CLOSE_NOWRITE)

#define FAN_CLOEXEC 0x00000001
#define FAN_NONBLOCK 0x00000002
#define FAN_UNLIMITED_QUEUE 0x00000010
#define FAN_UNLIMITED_MARKS 0x00000020
#define FAN_REPORT_TID 0x00000100
#define FAN_REPORT_PIDFD 0x00000080
#define FAN_REPORT_FID 0x00000200
#define FAN_REPORT_DIR_FID 0x00000400
#define FAN_REPORT_NAME 0x00000800
#define FAN_REPORT_TARGET_FID 0x00001000

#define FAN_CLASS_NOTIF 0x00000000
#define FAN_CLASS_CONTENT 0x00000004
#define FAN_CLASS_PRE_CONTENT 0x00000008

#define FAN_MARK_ADD 0x00000001
#define FAN_MARK_REMOVE 0x00000002
#define FAN_MARK_DONT_FOLLOW 0x00000004
#define FAN_MARK_ONLYDIR 0x00000008
#define FAN_MARK_MOUNT 0x00000010
#define FAN_MARK_IGNORED_MASK 0x00000020
#define FAN_MARK_IGNORED_SURV_MODIFY 0x00000040
#define FAN_MARK_FLUSH 0x00000080
#define FAN_MARK_FILESYSTEM 0x00000100
#define FAN_MARK_EVICTABLE 0x00000200
#define FAN_MARK_IGNORE 0x00000400
#define FAN_MARK_INODE 0x00000000

#define FAN_NOFD (-1)
#define FANOTIFY_METADATA_VERSION 3

struct fanotify_event_metadata {
    uint32 event_len;
    uint8 vers;
    uint8 reserved;
    uint16 metadata_len;
    uint64 mask;
    int fd;
    int pid;
};

struct file;

void fanotify_init(void);
void fanotify_suppress_begin(void);
void fanotify_suppress_end(void);
struct file *fanotify_open_path(const char *path);
uint64 sys_fanotify_init(void);
uint64 sys_fanotify_mark(void);
int fanotify_read(struct file *f, uint64 addr, int n);
int fanotify_write(struct file *f, uint64 addr, int n);
void fanotify_release(void *group);

void fanotify_open_event(struct file *f);
void fanotify_access_event(struct file *f);
void fanotify_modify_event(struct file *f);
void fanotify_close_event(struct file *f);
void fanotify_exec_event(const char *path);
