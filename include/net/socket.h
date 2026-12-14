#pragma once

#include "types.h"
#include "lock/lock.h"

#define AF_UNIX 1
#define AF_INET 2
#define AF_INET6 10
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_RAW 3
#define SOCK_SEQPACKET 5
/* Linux socket(2)/accept4(2) type flags. */
#define SOCK_NONBLOCK 0x800
#define SOCK_CLOEXEC  0x80000

#define UNIX_PATH_MAX 108
#define UNIX_BIND_MAX 64

#define SOCK_MAX 512
#define SOCKBUF_N 40
#define SOCKBUF_SIZE 1048576
/* AF_UNIX socketpair rings.  hackbench opens 10 groups x 20 pairs (plus the
 * ready/wake pairs) before it forks, i.e. >400 endpoints alive at once, so
 * the 40-entry network ring pool is far too small (v20.2 lost all four
 * cyclictest groups on -ENOMEM).  Socketpairs only need pipe-sized staging,
 * so this separate pool costs 2 MB instead of 26 MB at 64 KB per ring. */
#define UNIXBUF_N 512
#define UNIXBUF_SIZE 4096
#define UDPQ_N 384
#define UDPQ_MAX 192
#define UDPQ_DATA 32768
#define BIND_MAX 256
#define EPHEMERAL_BASE 40000

struct proc;

struct sockaddr_in {
    uint16 sin_family;
    uint16 sin_port;
    uint32 sin_addr;
    char sin_zero[8];
};

/* Linux sockaddr_in6 layout (28 bytes).  The minimal IPv6 stack maps the
 * loopback address ::1 onto the same in-kernel 127.0.0.1 endpoint pair. */
struct sockaddr_in6 {
    uint16 sin6_family;
    uint16 sin6_port;
    uint32 sin6_flowinfo;
    uint8  sin6_addr[16];
    uint32 sin6_scope_id;
};

struct sockaddr_un {
    uint16 sun_family;
    char sun_path[UNIX_PATH_MAX];
};

struct sockbuf {
    struct spinlock lock;
    char *data;   /* ring storage: sb_data[] (network) or unixbuf_data[] */
    uint32 cap;   /* ring capacity in bytes, always a power of two */
    uint32 r;
    uint32 w;
    int closed;
    int refs;    /* endpoints sharing this buffer (2 for a TCP pair) */
    int rwait;   /* procs sleeping on &w (waiting for data) */
    int wwait;   /* procs sleeping on &r (waiting for space) */
    /* v21.46: the first sleeper on each side registers through
     * sleep_direct() and is not reachable through the wait-queue hash, so
     * its identity is kept here (same scheme as struct pipe).  rwaitp/wwaitp
     * are the most recent sleeper (hashed once a second one arrives). */
    struct proc *rwaitp;  /* the last reader, for O(1) wakeup */
    struct proc *wwaitp;  /* the last writer, for O(1) wakeup */
    struct proc *rwaitp0; /* the first (direct) reader */
    struct proc *wwaitp0; /* the first (direct) writer */
};

/* The payload is the object every UDP syscall copies: sendto() memmoves
 * user->data and recvfrom() memmoves data->user.  Keep data[] at an
 * 8-byte-aligned offset (it used to sit at offset 10, so *every* loopback
 * datagram copy ran memmove's 2-byte / shift-merge fallback: measured
 * 0.35 GB/s for the recv copy against 1.7 GB/s once both sides share an
 * 8-byte phase).  Pointers first, payload last, so the offset is a
 * compile-time constant for both architectures. */
/* v21.76 (a17): the payload is the object every UDP syscall copies -
 * sendto() memmoves user->data, recvfrom() memmoves data->user - so keep it
 * at an 8-byte-aligned offset.  It used to sit at offset 10, which made
 * 100% of the loopback datagram copies run memmove()'s 2-byte/shift-merge
 * fallback (measured 0.35 GB/s for the recv copy against 2.0 GB/s once both
 * sides share an 8-byte phase).
 *
 * The padding member is deliberate: every other field keeps exactly the
 * offset it had before (len 0, src_addr 4, src_port 8, next 32784,
 * src_sock 32792) and sizeof() stays 32800, so the change cannot affect any
 * code that reaches those fields, and it costs no memory.  Only data[]
 * moves (10 -> 16). */
struct udp_pkt {
    int len;
    uint32 src_addr;
    uint16 src_port;
    uint16 pad16;               /* explicit padding: keeps data[] 8-aligned */
    uint32 pad32;               /* (offset 16) without moving any other field */
    char data[UDPQ_DATA];
    struct udp_pkt *next;
    /* AF_UNIX datagram sender: recvfrom() needs its bound pathname to
     * reply.  NULL for IPv4/IPv6 packets. */
    struct socket *src_sock;
};

struct socket {
    int used;
    int family;   /* AF_INET (real) / AF_UNIX (stub for nscd probes) */
    int type;     /* SOCK_STREAM / SOCK_DGRAM */
    int state;    /* 0 free, 1 unbound, 2 bound, 3 listening, 4 connected */
    uint32 laddr;
    uint32 raddr;
    uint16 lport;
    uint16 rport;
    int bound;
    int nonblock;
    int peer_connected;
    int reuseaddr;
    int reuseport;
    int keepalive;
    int linger_on;
    int linger_sec;
    int sndbuf;
    int rcvbuf;

    /* AF_UNIX pathname/abstract binding (for getsockname/connect lookup). */
    char unix_path[UNIX_PATH_MAX];
    int unix_pathlen;
    int unix_abstract;

    /* SO_PEERCRED of the connected peer. */
    int peer_pid;
    int peer_uid;
    int peer_gid;

    /* MSG_MORE staging: stream bytes or a datagram under construction. */
    struct sockbuf *wpend;
    struct udp_pkt *dpending;
    uint32 pend_addr;
    uint16 pend_port;

    /* Stream ring buffers: write into tx, read from rx. */
    struct sockbuf *rx;
    struct sockbuf *tx;
    struct socket *peer;

    /* Listening socket accept queue. */
    struct socket *accept_q;
    struct socket *accept_next;

    /* Datagram receive queue. */
    struct udp_pkt *qhead;
    struct udp_pkt *qtail;
    int qlen;
    struct proc *qwaitp;  /* single recvfrom sleeper, O(1) wakeup */
    int qwait;            /* number of recvfrom sleepers */

    /* v21.75: loopback datagram destination resolved by the last send;
     * re-validated inside the destination's lock before every use. */
    struct socket *udp_hint;

    struct spinlock lock;
};

void socket_init(void);
struct socket *socket_alloc(int type);
void socket_close(struct socket *s);
int socket_read(struct socket *s, uint64 addr, int n);
int socket_write(struct socket *s, uint64 addr, int n);
int socket_write_flags(struct socket *s, uint64 addr, int n, int flags);
int socket_poll(struct socket *s, short events);
int socket_nonblock(struct socket *s, int on);
/* /proc/net/netstat: accept/connect/close/ring/UDP counters for debugging. */
int netstat_text(char *buf, int cap);

uint64 sys_socket(void);
uint64 sys_socketpair(void);
uint64 sys_bind(void);
uint64 sys_listen(void);
uint64 sys_accept(void);
uint64 sys_accept4(void);
uint64 sys_connect(void);
uint64 sys_getsockname(void);
uint64 sys_getpeername(void);
uint64 sys_sendto(void);
uint64 sys_recvfrom(void);
uint64 sys_sendmsg(void);
uint64 sys_recvmsg(void);
uint64 sys_sendmmsg(void);
uint64 sys_recvmmsg(void);
uint64 sys_setsockopt(void);
uint64 sys_getsockopt(void);
uint64 sys_sock_shutdown(void);
