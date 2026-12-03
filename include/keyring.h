#pragma once

#include "types.h"
#include "lock/lock.h"

/* Linux keyring ABI constants (asm-generic syscalls 217/218/219). */
#define KEY_SPEC_THREAD_KEYRING -1
#define KEY_SPEC_PROCESS_KEYRING -2
#define KEY_SPEC_SESSION_KEYRING -3
#define KEY_SPEC_USER_KEYRING -4
#define KEY_SPEC_USER_SESSION_KEYRING -5
#define KEY_SPEC_GROUP_KEYRING -6

#define KEYCTL_GET_KEYRING_ID 0
#define KEYCTL_JOIN_SESSION_KEYRING 1
#define KEYCTL_UPDATE 2
#define KEYCTL_REVOKE 3
#define KEYCTL_CHOWN 4
#define KEYCTL_SETPERM 5
#define KEYCTL_DESCRIBE 6
#define KEYCTL_CLEAR 7
#define KEYCTL_LINK 8
#define KEYCTL_UNLINK 9
#define KEYCTL_SEARCH 10
#define KEYCTL_READ 11
#define KEYCTL_INSTANTIATE 12
#define KEYCTL_SET_REQKEY_KEYRING 14
#define KEYCTL_SET_TIMEOUT 15
#define KEYCTL_INVALIDATE 21

#define KEY_REQKEY_DEFL_DEFAULT 0
#define KEY_REQKEY_DEFL_THREAD_KEYRING 1
#define KEY_REQKEY_DEFL_PROCESS_KEYRING 2
#define KEY_REQKEY_DEFL_SESSION_KEYRING 3
#define KEY_REQKEY_DEFL_USER_KEYRING 4
#define KEY_REQKEY_DEFL_USER_SESSION_KEYRING 5

#define KEY_POS_VIEW 0x01000000
#define KEY_POS_READ 0x02000000
#define KEY_POS_WRITE 0x04000000
#define KEY_POS_SEARCH 0x08000000
#define KEY_POS_LINK 0x10000000
#define KEY_POS_SETATTR 0x20000000
#define KEY_POS_ALL 0x3f000000
#define KEY_USR_VIEW 0x00010000
#define KEY_USR_READ 0x00020000
#define KEY_USR_WRITE 0x00040000
#define KEY_USR_SEARCH 0x00080000
#define KEY_USR_LINK 0x00100000
#define KEY_USR_SETATTR 0x00200000
#define KEY_USR_ALL 0x003f0000

#define KEY_TYPE_MAX 16
#define KEY_DESC_MAX 64
#define KEY_RING_MAX 64
#define KEY_TABLE_MAX 1024
#define KEY_PAYLOAD_STORE_MAX 4096
#define KEY_USER_PAYLOAD_MAX 32767
#define KEY_BIG_PAYLOAD_MAX ((1 << 20) - 1)

struct key {
    int used;
    int serial;
    char type[KEY_TYPE_MAX];
    char desc[KEY_DESC_MAX];
    uint32 perm;
    int uid;
    int gid;
    int state; /* 0 uninstantiated, 1 instantiated, 2 negative, 3 revoked, 4 expired */
    int dead;  /* removed from every keyring */
    int ref;   /* links + in-flight syscall references */
    uint32 plen;
    char *payload;
    uint64 expiry; /* absolute r_time() cycles, 0 = never */
    int isring;
    int ring[KEY_RING_MAX];
    int nring;
};

void keyring_init(void);
int keyring_sysctl_text(const char *path, char *buf, int cap);
int keyring_sysctl_write(const char *path, char *buf, int n);
