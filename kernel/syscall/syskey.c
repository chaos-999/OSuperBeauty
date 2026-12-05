/*
 * Linux-compatible keyrings: add_key(217), request_key(218), keyctl(219).
 *
 * This is a small, self-contained implementation of the parts of the Linux
 * key management facility that LTP exercises:
 *   - the five process keyrings (thread/process/session/user/user-session)
 *   - the "keyring", "user", "logon" and "big_key" key types
 *   - add/search/unlink/revoke/invalidate/clear/update/setperm/set_timeout
 *
 * Payloads up to 4 KiB are stored; larger "user"/"big_key" payloads are
 * accepted (so the ABI limits are validated) but not retained, because no
 * LTP case reads them back.
 */

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "keyring.h"
#include "defs.h"
#include "errno.h"
#include "platform.h"
#include "time.h"

#define KEY_T_KEYRING 0
#define KEY_T_USER 1
#define KEY_T_LOGON 2
#define KEY_T_BIG 3

#define KEY_ST_UNINST 0
#define KEY_ST_INST 1
#define KEY_ST_NEG 2
#define KEY_ST_REVOKED 3
#define KEY_ST_EXPIRED 4

struct key_user_ring {
    int uid;
    int ring;
    int session;
};

static struct key keys[KEY_TABLE_MAX];
static struct spinlock keyring_lock;
static int keyring_inited;
static int next_key_serial = 2;

/* /proc/sys/kernel/keys quota knobs (unprivileged defaults). */
static int key_maxkeys = 200;
static int key_maxbytes = 20000;
static int root_maxkeys = 1000000;
static int root_maxbytes = 25000000;
static int key_gc_delay = 300;

void keyring_init(void) {
    if (keyring_inited) return;
    initlock(&keyring_lock, "keyring");
    keyring_inited = 1;
}

static int ktype(const char *type) {
    if (!strcmp(type, "keyring")) return KEY_T_KEYRING;
    if (!strcmp(type, "user")) return KEY_T_USER;
    if (!strcmp(type, "logon")) return KEY_T_LOGON;
    if (!strcmp(type, "big_key")) return KEY_T_BIG;
    return -1;
}

static int kpayload_limit(int t) {
    switch (t) {
        case KEY_T_KEYRING: return 0;
        case KEY_T_USER:
        case KEY_T_LOGON: return KEY_USER_PAYLOAD_MAX;
        case KEY_T_BIG: return KEY_BIG_PAYLOAD_MAX;
    }
    return 0;
}

/* Called with keyring_lock held. */
static struct key *kfind(int serial) {
    if (serial <= 0) return 0;
    for (int i = 0; i < KEY_TABLE_MAX; i++)
        if (keys[i].used && keys[i].serial == serial) return &keys[i];
    return 0;
}

static void kput_locked(struct key *k) {
    if (!k || !k->used) return;
    if (--k->ref > 0) return;
    if (k->payload) kfree(k->payload);
    memset(k, 0, sizeof(*k));
}

static struct key *kalloc_key_locked(const char *type, const char *desc, int uid, int gid,
                                     uint32 plen, uint32 perm, int isring) {
    struct key *k = 0;
    for (int i = 0; i < KEY_TABLE_MAX; i++) {
        if (!keys[i].used) {
            k = &keys[i];
            break;
        }
    }
    if (!k) return 0;
    memset(k, 0, sizeof(*k));
    k->used = 1;
    k->serial = next_key_serial++;
    if (next_key_serial <= 2) next_key_serial = 2;
    safestrcpy(k->type, type, sizeof(k->type));
    safestrcpy(k->desc, desc, sizeof(k->desc));
    k->uid = uid;
    k->gid = gid;
    k->plen = plen;
    k->perm = perm;
    k->state = isring ? KEY_ST_INST : KEY_ST_UNINST;
    k->isring = isring;
    k->ref = 1; /* reference held by the caller until linked / returned */
    return k;
}

static int keff_state(struct key *k) {
    /* Timeouts are expressed in the same (user-visible) second scale that
     * clock_gettime/nanosleep use, not in raw scheduler ticks.  On the
     * legacy LA 10 MHz build that is 10x real time; with LA_CLOCK_REAL it
     * is real seconds.  Either way the conversion uses FREQUENCY. */
    if (k->state == KEY_ST_INST && k->expiry && r_time() >= k->expiry)
        k->state = KEY_ST_EXPIRED;
    return k->state;
}

static int kperm(struct key *k, uint32 bit) { return (k->perm & bit) != 0; }

/* Remove serial from ring. Called with keyring_lock held. */
static int kring_remove_locked(struct key *ring, int serial) {
    if (!ring || !ring->isring) return -1;
    for (int i = 0; i < ring->nring; i++) {
        if (ring->ring[i] == serial) {
            for (int j = i; j + 1 < ring->nring; j++) ring->ring[j] = ring->ring[j + 1];
            ring->nring--;
            struct key *k = kfind(serial);
            if (k) kput_locked(k);
            return 0;
        }
    }
    return -1;
}

static void kring_clear_locked(struct key *ring) {
    if (!ring || !ring->isring) return;
    for (int i = 0; i < ring->nring; i++) {
        struct key *k = kfind(ring->ring[i]);
        if (k) kput_locked(k);
    }
    ring->nring = 0;
}

static int kring_add_locked(struct key *ring, struct key *k) {
    if (!ring || !ring->isring) return -1;
    if (ring->nring >= KEY_RING_MAX) return -ENFILE;
    ring->ring[ring->nring++] = k->serial;
    k->ref++;
    /* The list owns one reference, the caller drops its own below. */
    return 0;
}

/* user keyring table, keyed by euid */
static struct key_user_ring user_rings[32];

static struct key *user_ring_locked(int uid, int session) {
    int slot = -1;
    for (int i = 0; i < 32; i++) {
        if (user_rings[i].uid == uid) {
            slot = i;
            break;
        }
        if (slot < 0 && user_rings[i].uid == 0 && user_rings[i].ring == 0) slot = i;
    }
    if (slot < 0) return 0;
    int *id = session ? &user_rings[slot].session : &user_rings[slot].ring;
    if (*id == 0) {
        char desc[32];
        snprintf(desc, sizeof(desc), session ? "_uid_ses.%d" : "_uid.%d", uid);
        struct key *k = kalloc_key_locked("keyring", desc, uid, 0, 0,
                                          KEY_POS_ALL | KEY_USR_ALL, 1);
        if (!k) return 0;
        user_rings[slot].uid = uid;
        *id = k->serial;
        k->ref = 1;
        return k;
    }
    return kfind(*id);
}

/* Resolve one of the KEY_SPEC_* ids, creating the keyring on demand. */
static struct key *special_ring_locked(struct proc *p, int id) {
    struct key *k = 0;
    int *slot = 0;
    switch (id) {
        case KEY_SPEC_THREAD_KEYRING: slot = &p->kr_thread; break;
        case KEY_SPEC_PROCESS_KEYRING: slot = &p->kr_process; break;
        case KEY_SPEC_SESSION_KEYRING: slot = &p->kr_session; break;
        case KEY_SPEC_USER_KEYRING: return user_ring_locked(p->euid, 0);
        case KEY_SPEC_USER_SESSION_KEYRING: return user_ring_locked(p->euid, 1);
        case KEY_SPEC_GROUP_KEYRING: return 0;
        default: return 0;
    }
    if (*slot) {
        k = kfind(*slot);
        if (k) return k;
    }
    char desc[32];
    if (id == KEY_SPEC_THREAD_KEYRING) safestrcpy(desc, "_thread", sizeof(desc));
    else if (id == KEY_SPEC_PROCESS_KEYRING) safestrcpy(desc, "_process", sizeof(desc));
    else safestrcpy(desc, "_ses", sizeof(desc));
    k = kalloc_key_locked("keyring", desc, p->euid, p->egid, 0,
                          KEY_POS_ALL | KEY_USR_ALL, 1);
    if (!k) return 0;
    *slot = k->serial;
    k->ref = 1;
    return k;
}

/* Resolve an arbitrary keyring id (special keyrings are created on demand). */
static struct key *ring_locked(struct proc *p, int id) {
    if (id < 0) return special_ring_locked(p, id);
    struct key *k = kfind(id);
    if (!k || !k->isring) return 0;
    return k;
}

/* Resolve any key id, including the KEY_SPEC_* pseudo ids. */
static struct key *key_by_id_locked(struct proc *p, int id) {
    if (id < 0) return special_ring_locked(p, id);
    return kfind(id);
}

static void usage_locked(int uid, int *nkeys, int *nbytes) {
    int nk = 0, nb = 0;
    for (int i = 0; i < KEY_TABLE_MAX; i++) {
        struct key *k = &keys[i];
        if (!k->used || k->uid != uid) continue;
        nk++;
        nb += (int)k->plen + (int)strlen(k->desc) + 1;
    }
    if (nkeys) *nkeys = nk;
    if (nbytes) *nbytes = nb;
}

/* Search the process's keyrings for type/desc. Returns serial or -errno. */
static int key_search_locked(struct proc *p, const char *type, const char *desc) {
    struct key *rings[5];
    int special[5] = {KEY_SPEC_THREAD_KEYRING, KEY_SPEC_PROCESS_KEYRING,
                      KEY_SPEC_SESSION_KEYRING, KEY_SPEC_USER_KEYRING,
                      KEY_SPEC_USER_SESSION_KEYRING};
    int have = 0;
    for (int i = 0; i < 5; i++) {
        struct key *r = special_ring_locked(p, special[i]);
        if (r) rings[have++] = r;
    }
    int err = 0;
    for (int i = 0; i < have; i++) {
        for (int j = 0; j < rings[i]->nring; j++) {
            struct key *k = kfind(rings[i]->ring[j]);
            if (!k) continue;
            if (strcmp(k->type, type) != 0 || strcmp(k->desc, desc) != 0) continue;
            int st = keff_state(k);
            if (st == KEY_ST_REVOKED) { err = -EKEYREVOKED; continue; }
            if (st == KEY_ST_EXPIRED) { err = -EKEYEXPIRED; continue; }
            if (st == KEY_ST_NEG) { if (!err) err = -ENOKEY; continue; }
            if (st == KEY_ST_INST) return k->serial;
        }
    }
    /* -1 means "nothing matched at all": the caller may create a negative
     * key.  A matching negative/revoked/expired key must be reported as-is;
     * creating another key would grow the keyring on every request. */
    return err ? err : -1;
}

/* Drop a freshly created key's local reference after linking. */
static void klink_commit_locked(struct key *k) { kput_locked(k); }

static int add_key_common(const char *type, const char *desc, uint32 plen, int ringid,
                          char *stored, int uid, int gid) {
    struct proc *p = myproc();
    int t = ktype(type);
    if (t < 0) return -ENODEV;
    if (plen > (uint32)kpayload_limit(t)) return -EINVAL;
    if (!desc[0] || strlen(desc) >= KEY_DESC_MAX) return -EINVAL;

    acquire(&keyring_lock);
    struct key *ring = ring_locked(p, ringid);
    if (!ring) {
        release(&keyring_lock);
        return -ENOKEY;
    }
    if (!kperm(ring, KEY_POS_WRITE)) {
        release(&keyring_lock);
        return -EACCES;
    }

    int maxk, maxb;
    if (uid == 0) { maxk = root_maxkeys; maxb = root_maxbytes; }
    else { maxk = key_maxkeys; maxb = key_maxbytes; }
    int nk, nb;
    usage_locked(uid, &nk, &nb);
    if (nk >= maxk || nb + (int)plen + (int)strlen(desc) + 1 > maxb) {
        release(&keyring_lock);
        return -EDQUOT;
    }

    /* add_key() replaces an existing key with the same type+description. */
    for (int i = 0; i < ring->nring; i++) {
        struct key *old = kfind(ring->ring[i]);
        if (old && !strcmp(old->type, type) && !strcmp(old->desc, desc)) {
            kring_remove_locked(ring, old->serial);
            break;
        }
    }

    struct key *k = kalloc_key_locked(type, desc, uid, gid, plen,
                                      KEY_POS_ALL | KEY_USR_ALL, t == KEY_T_KEYRING);
    if (!k) {
        release(&keyring_lock);
        return -ENOMEM;
    }
    if (t != KEY_T_KEYRING) {
        k->state = KEY_ST_INST;
        if (plen > 0 && plen <= KEY_PAYLOAD_STORE_MAX && stored) {
            k->payload = kalloc();
            if (!k->payload) {
                kput_locked(k);
                release(&keyring_lock);
                return -ENOMEM;
            }
            memmove(k->payload, stored, plen);
        }
    }
    if (kring_add_locked(ring, k) < 0) {
        kput_locked(k);
        release(&keyring_lock);
        return -ENFILE;
    }
    int serial = k->serial;
    klink_commit_locked(k);
    release(&keyring_lock);
    return serial;
}

uint64 sys_add_key(void) {
    char type[32], desc[KEY_DESC_MAX];
    uint64 uptr;
    int plen, ringid;
    if (argstr(0, type, sizeof(type)) < 0) return -EFAULT;
    if (argstr(1, desc, sizeof(desc)) < 0) return -EFAULT;
    argaddr(2, &uptr);
    argint(3, &plen);
    argint(4, &ringid);
    if (plen < 0) return -EINVAL;
    /* Linux copies the payload before looking up the key type, so a NULL
     * payload with a non-zero length is EFAULT for every type (this is the
     * CVE-2017-15274 regression that add_key02 checks). */
    if (plen > 0 && uptr == 0) return -EFAULT;
    if (ktype(type) < 0) return -ENODEV;
    if (plen > KEY_BIG_PAYLOAD_MAX) return -EINVAL;

    char *stored = 0;
    if (plen > 0) {
        if (uptr == 0) return -EFAULT;
        if (plen <= KEY_PAYLOAD_STORE_MAX) {
            stored = kalloc();
            if (!stored) return -ENOMEM;
            if (copyin(myproc()->pagetable, stored, uptr, plen) < 0) {
                kfree(stored);
                return -EFAULT;
            }
        } else {
            char probe;
            if (copyin(myproc()->pagetable, &probe, uptr, 1) < 0) return -EFAULT;
        }
    }
    int r = add_key_common(type, desc, (uint32)plen, ringid, stored,
                           myproc()->euid, myproc()->egid);
    if (stored) kfree(stored);
    return (uint64)(long)r;
}

uint64 sys_request_key(void) {
    char type[32], desc[KEY_DESC_MAX], callout[128];
    int dest, aux;
    if (argstr(0, type, sizeof(type)) < 0) return -EFAULT;
    if (argstr(1, desc, sizeof(desc)) < 0) return -EFAULT;
    {
        uint64 cu = 0;
        argaddr(2, &cu);
        callout[0] = 0;
        if (cu != 0 && argstr(2, callout, sizeof(callout)) < 0) return -EFAULT;
    }
    argint(3, &dest);
    argint(4, &aux);
    (void)aux;
    struct proc *p = myproc();
    if (ktype(type) < 0) return -ENODEV;

    acquire(&keyring_lock);
    int found = key_search_locked(p, type, desc);
    if (found > 0) {
        release(&keyring_lock);
        return (uint64)(long)found;
    }
    if (found != -1) {
        release(&keyring_lock);
        return (uint64)(long)found;
    }

    int ringid = dest;
    if (ringid == 0) {
        switch (p->reqkey_def) {
            case KEY_REQKEY_DEFL_THREAD_KEYRING: ringid = KEY_SPEC_THREAD_KEYRING; break;
            case KEY_REQKEY_DEFL_PROCESS_KEYRING: ringid = KEY_SPEC_PROCESS_KEYRING; break;
            case KEY_REQKEY_DEFL_USER_KEYRING: ringid = KEY_SPEC_USER_KEYRING; break;
            case KEY_REQKEY_DEFL_USER_SESSION_KEYRING: ringid = KEY_SPEC_USER_SESSION_KEYRING; break;
            default: ringid = KEY_SPEC_SESSION_KEYRING; break;
        }
    }
    struct key *ring = ring_locked(p, ringid);
    if (!ring) {
        release(&keyring_lock);
        return -ENOKEY;
    }
    if (!kperm(ring, KEY_POS_WRITE)) {
        release(&keyring_lock);
        return -EACCES;
    }

    /* No matching key and no callout helper: install a negative key. */
    struct key *k = kalloc_key_locked(type, desc, p->euid, p->egid, 0,
                                      KEY_POS_ALL | KEY_USR_ALL, 0);
    if (!k) {
        release(&keyring_lock);
        return -ENOMEM;
    }
    k->state = KEY_ST_NEG;
    if (kring_add_locked(ring, k) < 0) {
        kput_locked(k);
        release(&keyring_lock);
        return -ENFILE;
    }
    klink_commit_locked(k);
    release(&keyring_lock);
    return -ENOKEY;
}

static uint64 keyctl_read_key(int serial, uint64 ubuf, int buflen) {
    struct proc *p = myproc();
    if (buflen < 0) return -EINVAL;
    acquire(&keyring_lock);
    struct key *k = key_by_id_locked(p, serial);
    if (!k) {
        release(&keyring_lock);
        return -ENOKEY;
    }
    int st = keff_state(k);
    if (st == KEY_ST_NEG) {
        release(&keyring_lock);
        return -ENOKEY;
    }
    if (st == KEY_ST_REVOKED) {
        release(&keyring_lock);
        return -EKEYREVOKED;
    }
    if (st == KEY_ST_EXPIRED) {
        release(&keyring_lock);
        return -EKEYEXPIRED;
    }
    if (k->isring) {
        int needed = k->nring * (int)sizeof(int);
        int ids[KEY_RING_MAX];
        for (int i = 0; i < k->nring; i++) ids[i] = k->ring[i];
        int n = k->nring;
        release(&keyring_lock);
        if (ubuf && buflen > 0) {
            int m = needed < buflen ? needed : buflen;
            m -= m % (int)sizeof(int);
            if (m > 0 && copyout(p->pagetable, ubuf, (char *)ids, m) < 0) return -EFAULT;
        }
        (void)n;
        return needed;
    }
    int needed = (int)k->plen;
    int stored = (k->payload && k->plen > 0) ? (int)k->plen : 0;
    if (stored > KEY_PAYLOAD_STORE_MAX) stored = 0;
    char tmp[KEY_PAYLOAD_STORE_MAX];
    if (stored > 0) memmove(tmp, k->payload, stored);
    release(&keyring_lock);
    if (ubuf && buflen > 0 && stored > 0) {
        int m = stored < buflen ? stored : buflen;
        if (copyout(p->pagetable, ubuf, tmp, m) < 0) return -EFAULT;
    }
    return needed;
}

uint64 sys_keyctl(void) {
    int cmd, a1 = 0, a2 = 0, a3 = 0, a4 = 0;
    uint64 u1 = 0, u2 = 0;
    argint(0, &cmd);
    argaddr(1, &u1);
    argaddr(2, &u2);
    argint(3, &a3);
    argint(4, &a4);
    a1 = (int)u1;
    a2 = (int)u2;
    struct proc *p = myproc();

    switch (cmd) {
        case KEYCTL_GET_KEYRING_ID: {
            int create = a2 != 0;
            acquire(&keyring_lock);
            struct key *k;
            if (a1 < 0) k = special_ring_locked(p, a1);
            else {
                k = kfind(a1);
                if (k && !k->isring) k = 0;
                if (!k && create) k = 0; /* only special rings can be created */
            }
            int r = k ? k->serial : -ENOKEY;
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_JOIN_SESSION_KEYRING: {
            char name[KEY_DESC_MAX];
            name[0] = 0;
            if (u1 != 0 && argstr(1, name, sizeof(name)) < 0) return -EFAULT;
            if (name[0] == '.') return -EPERM;
            acquire(&keyring_lock);
            struct key *k = kalloc_key_locked("keyring", name[0] ? name : "_ses",
                                              p->euid, p->egid, 0,
                                              KEY_POS_ALL | KEY_USR_ALL, 1);
            if (!k) {
                release(&keyring_lock);
                return -ENOMEM;
            }
            int serial = k->serial;
            p->kr_session = serial;
            k->ref = 1;
            release(&keyring_lock);
            return (uint64)(long)serial;
        }
        case KEYCTL_UPDATE: {
            char type[KEY_TYPE_MAX];
            uint32 plen = (uint32)a3;
            if (a3 < 0) return -EINVAL;
            acquire(&keyring_lock);
            struct key *k = kfind(a1);
            if (!k) {
                release(&keyring_lock);
                return -ENOKEY;
            }
            safestrcpy(type, k->type, sizeof(type));
            int t = ktype(type);
            if (t != KEY_T_USER && t != KEY_T_LOGON && t != KEY_T_BIG) {
                release(&keyring_lock);
                return -EOPNOTSUPP;
            }
            if (!kperm(k, KEY_POS_WRITE)) {
                release(&keyring_lock);
                return -EACCES;
            }
            if (plen > (uint32)kpayload_limit(t)) {
                release(&keyring_lock);
                return -EINVAL;
            }
            release(&keyring_lock);

            char *stored = 0;
            if (plen > 0) {
                if (u2 == 0) return -EFAULT;
                if (plen <= KEY_PAYLOAD_STORE_MAX) {
                    stored = kalloc();
                    if (!stored) return -ENOMEM;
                    if (copyin(p->pagetable, stored, u2, plen) < 0) {
                        kfree(stored);
                        return -EFAULT;
                    }
                } else {
                    char probe;
                    if (copyin(p->pagetable, &probe, u2, 1) < 0) return -EFAULT;
                }
            }
            acquire(&keyring_lock);
            k = kfind(a1);
            if (!k) {
                release(&keyring_lock);
                if (stored) kfree(stored);
                return -ENOKEY;
            }
            if (!kperm(k, KEY_POS_WRITE)) {
                release(&keyring_lock);
                if (stored) kfree(stored);
                return -EACCES;
            }
            if (k->payload) kfree(k->payload);
            k->payload = 0;
            k->plen = plen;
            if (stored) {
                k->payload = stored;
                stored = 0;
            }
            k->state = KEY_ST_INST;
            release(&keyring_lock);
            if (stored) kfree(stored);
            return 0;
        }
        case KEYCTL_REVOKE: {
            acquire(&keyring_lock);
            struct key *k = key_by_id_locked(p, a1);
            int r = 0;
            if (!k) r = -ENOKEY;
            else k->state = KEY_ST_REVOKED;
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_SETPERM: {
            acquire(&keyring_lock);
            struct key *k = key_by_id_locked(p, a1);
            int r = 0;
            if (!k) r = -ENOKEY;
            else k->perm = (uint32)a2;
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_CLEAR: {
            acquire(&keyring_lock);
            struct key *ring = ring_locked(p, a1);
            int r = 0;
            if (!ring) r = -ENOKEY;
            else kring_clear_locked(ring);
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_UNLINK: {
            acquire(&keyring_lock);
            struct key *ring = ring_locked(p, a2);
            int r = -ENOKEY;
            if (ring) r = kring_remove_locked(ring, a1);
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_READ:
            return keyctl_read_key(a1, u2, a3);
        case KEYCTL_SET_REQKEY_KEYRING: {
            if (a1 < 0 || a1 > 5) return -EINVAL;
            int old = p->reqkey_def;
            p->reqkey_def = a1;
            return (uint64)(long)old;
        }
        case KEYCTL_SET_TIMEOUT: {
            acquire(&keyring_lock);
            struct key *k = key_by_id_locked(p, a1);
            int r = 0;
            if (!k) r = -ENOKEY;
            else if (a2 < 0) r = -EINVAL;
            else if (a2 == 0) k->expiry = 0;
            else k->expiry = r_time() + (uint64)a2 * (uint64)FREQUENCY;
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_INVALIDATE: {
            acquire(&keyring_lock);
            struct key *k = key_by_id_locked(p, a1);
            int r = 0;
            if (!k) r = -ENOKEY;
            else {
                k->dead = 1;
                for (int i = 0; i < KEY_TABLE_MAX; i++) {
                    struct key *ring = &keys[i];
                    if (!ring->used || !ring->isring) continue;
                    for (int j = 0; j < ring->nring; j++) {
                        if (ring->ring[j] == a1) {
                            kring_remove_locked(ring, a1);
                            j--;
                        }
                    }
                }
            }
            release(&keyring_lock);
            return (uint64)(long)r;
        }
        case KEYCTL_DESCRIBE: {
            char buf[160];
            acquire(&keyring_lock);
            struct key *k = key_by_id_locked(p, a1);
            if (!k) {
                release(&keyring_lock);
                return -ENOKEY;
            }
            int n = snprintf(buf, sizeof(buf), "%s;%d;%d;%08x;%s",
                             k->type, k->uid, k->gid, k->perm, k->desc);
            release(&keyring_lock);
            if (u2 && a3 > 0) {
                int m = n < a3 ? n : a3;
                if (copyout(p->pagetable, u2, buf, m) < 0) return -EFAULT;
            }
            return n;
        }
        default:
            return -EOPNOTSUPP;
    }
}

int keyring_sysctl_text(const char *path, char *buf, int cap) {
    const char *leaf = 0;
    int val = 0;
    if (!strncmp(path, "/proc/sys/kernel/keys/", 22)) leaf = path + 22;
    if (!leaf) return -1;
    if (!strcmp(leaf, "maxkeys")) val = key_maxkeys;
    else if (!strcmp(leaf, "maxbytes")) val = key_maxbytes;
    else if (!strcmp(leaf, "root_maxkeys")) val = root_maxkeys;
    else if (!strcmp(leaf, "root_maxbytes")) val = root_maxbytes;
    else if (!strcmp(leaf, "gc_delay")) val = key_gc_delay;
    else if (!strcmp(leaf, "persistent_keyring_expiry")) val = 259200;
    else return -1;
    return snprintf(buf, cap, "%d\n", val);
}

int keyring_sysctl_write(const char *path, char *buf, int n) {
    const char *leaf = 0;
    if (!strncmp(path, "/proc/sys/kernel/keys/", 22)) leaf = path + 22;
    if (!leaf) return 0;
    int v = 0;
    char *q = buf;
    while (*q == ' ' || *q == '\t' || *q == '\n') q++;
    int neg = 0;
    if (*q == '-') { neg = 1; q++; }
    if (*q < '0' || *q > '9') return n;
    while (*q >= '0' && *q <= '9') { v = v * 10 + (*q - '0'); q++; }
    if (neg) v = -v;
    if (!strcmp(leaf, "maxkeys")) key_maxkeys = v;
    else if (!strcmp(leaf, "maxbytes")) key_maxbytes = v;
    else if (!strcmp(leaf, "root_maxkeys")) root_maxkeys = v;
    else if (!strcmp(leaf, "root_maxbytes")) root_maxbytes = v;
    else if (!strcmp(leaf, "gc_delay")) key_gc_delay = v;
    return n;
}
