#pragma once
/* Linux mount(2) flags (asm-generic).  Only the ones the kernel implements are
 * used by sys_mount(); the rest are accepted and ignored like Linux does. */
/* statfs(2) f_flags: the low bits alias the MS_* mount flags, and bit 5 is
 * ST_VALID ("this filesystem returns valid f_flags").  Linux sets it on every
 * mount; LTP mount03 uses MS_REMOUNT (0x20) to check the remount case. */
#define ST_VALID 0x0020

#define MS_RDONLY 1
#define MS_NOSUID 2
#define MS_NODEV 4
#define MS_NOEXEC 8
#define MS_SYNCHRONOUS 16
#define MS_REMOUNT 32
#define MS_MANDLOCK 64
#define MS_DIRSYNC 128
#define MS_NOSYMFOLLOW 256
#define MS_NOATIME 1024
#define MS_NODIRATIME 2048
#define MS_BIND 4096
#define MS_MOVE 8192
#define MS_REC 16384
#define MS_SILENT 32768
#define MS_POSIXACL (1 << 16)
#define MS_UNBINDABLE (1 << 17)
#define MS_PRIVATE (1 << 18)
#define MS_SLAVE (1 << 19)
#define MS_SHARED (1 << 20)
#define MS_RELATIME (1 << 21)
#define MS_KERNMOUNT (1 << 22)
#define MS_I_VERSION (1 << 23)
#define MS_STRICTATIME (1 << 24)
#define MS_LAZYTIME (1 << 25)
