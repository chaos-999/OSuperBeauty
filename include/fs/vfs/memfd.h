#pragma once

#include "types.h"

struct file;

/* Linux fcntl sealing ABI (F_LINUX_SPECIFIC_BASE == 1024). */
#define F_ADD_SEALS 1033
#define F_GET_SEALS 1034

#define F_SEAL_SEAL 0x0001
#define F_SEAL_SHRINK 0x0002
#define F_SEAL_GROW 0x0004
#define F_SEAL_WRITE 0x0008
#define F_SEAL_FUTURE_WRITE 0x0010

#define MFD_CLOEXEC 0x0001U
#define MFD_ALLOW_SEALING 0x0002U
#define MFD_HUGETLB 0x0004U

#define MEMFD_MAX_NAME 64
/* LTP memfd_create01 writes MFD_DEF_SIZE*8 == 64 KiB. */
#define MEMFD_CAPACITY (128 * 1024)
#define MEMFD_MAX_FILES 16

struct memfd *memfd_alloc(const char *name, int flags);
void memfd_ref(struct memfd *m);
void memfd_free(struct memfd *m);
int memfd_truncate(struct memfd *m, uint64 len);
int memfd_read(struct memfd *m, uint64 addr, int n, uint64 off, int user);
int memfd_write(struct memfd *m, uint64 addr, int n, uint64 off, int user);
int memfd_fstat(struct memfd *m, uint64 addr);
int memfd_statx(struct memfd *m, uint64 addr);
int memfd_lseek(struct memfd *m, struct file *f, int64 offset, int whence);
int memfd_fcntl(struct memfd *m, struct file *f, int cmd, int arg);
int memfd_seals(struct memfd *m);
int memfd_fallocate(struct memfd *m, int mode, uint64 offset, uint64 length);
int memfd_has_write_mapping(struct memfd *m);
