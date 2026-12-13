#pragma once
// System call numbers
//
// The user ABI is the Linux asm-generic one for all calls taken by libc/LTP.
// xv6-style helpers used only by the in-kernel init program (kill, sbrk,
// sleep, uptime, mknod) used to sit on numbers 6/12/13/14/16, which are
// lsetxattr/llistxattr/flistxattr/removexattr/fremovexattr in asm-generic.
// Keep those helpers, but move them out of the Linux range.
#define SYS_kill 129
#define SYS_sbrk 1200
#define SYS_sleep 1201
#define SYS_uptime 1202
#define SYS_mknod 1203

/* Linux asm-generic extended attributes. */
#define SYS_setxattr 5
#define SYS_lsetxattr 6
#define SYS_fsetxattr 7
#define SYS_getxattr 8
#define SYS_lgetxattr 9
#define SYS_fgetxattr 10
#define SYS_listxattr 11
#define SYS_llistxattr 12
#define SYS_flistxattr 13
#define SYS_removexattr 14
#define SYS_lremovexattr 15
#define SYS_fremovexattr 16

/* Linux asm-generic process_vm_readv/writev. */
#define SYS_process_vm_readv 270
#define SYS_process_vm_writev 271

/* asm-generic puts io_setup..io_getevents on 0..4; fork/wait are xv6-only
 * init helpers and must move out of the Linux range. */
#define SYS_fork 1204
#define SYS_wait 1205
#define SYS_io_setup 0
#define SYS_io_destroy 1
#define SYS_io_submit 2
#define SYS_io_cancel 3
#define SYS_io_getevents 4
#define SYS_io_pgetevents 292
#define SYS_io_pgetevents_time64 416
#define SYS_getcwd 17
#define SYS_dup 23
#define SYS_dup3 24
#define SYS_fcntl 25
#define SYS_flock 32
#define SYS_mknodat 33
#define SYS_mkdirat 34
#define SYS_unlinkat 35
#define SYS_linkat 37
#define SYS_umount2 39
#define SYS_mount 40
#define SYS_chdir 49
#define SYS_fchmod 52
#define SYS_fchmodat 53
#define SYS_openat 56
#define SYS_close 57
#define SYS_pipe2 59
#define SYS_getdents64 61
#define SYS_lseek 62
#define SYS_read 63
#define SYS_write 64
#define SYS_readv 65
#define SYS_pread64 67
#define SYS_pwrite64 68
#define SYS_statfs 43
#define SYS_fstatfs 44
#define SYS_truncate 45
#define SYS_fstat 80
#define SYS_utimensat 88
#define SYS_shutdown 300
#define SYS_exit 93
#define SYS_exit_group 94
#define SYS_waitid 95
#define SYS_set_tid_address 96
#define SYS_getuid 174
#define SYS_setuid 146
#define SYS_getgid 176
#define SYS_setgid 144
#define SYS_geteuid 175
#define SYS_getegid 177
#define SYS_setreuid 145
#define SYS_setregid 143
#define SYS_setresuid 147
#define SYS_getresuid 148
#define SYS_setresgid 149
#define SYS_getresgid 150
#define SYS_setfsuid 151
#define SYS_setfsgid 152
#define SYS_getgroups 158
#define SYS_setgroups 159
#define SYS_nanosleep 101
#define SYS_sched_yield 124
#define SYS_times 153
#define SYS_uname 160
#define SYS_gettimeofday 169
#define SYS_settimeofday 170
#define SYS_getpid 172
#define SYS_getppid 173
#define SYS_brk 214
#define SYS_munmap 215
#define SYS_mremap 216
#define SYS_clone 220
#define SYS_clone3 435
#define SYS_execve 221
#define SYS_exec 1000  /* custom exec() helper (55 is fchown on the generic ABI) */
#define SYS_mmap 222
#define SYS_mprotect 226
#define SYS_madvise 233
#define SYS_waitpid 247
#define SYS_wait4 260
#define SYS_renameat2 276
#define SYS_statx 291

#define SYS_kills 129
#define SYS_ptrace 117
#define SYS_tkill 130
#define SYS_tgkill 131
#define SYS_sigaltstack 132
#define SYS_rt_sigsuspend 133
#define SYS_rt_sigaction 134
#define SYS_rt_sigprocmask 135
#define SYS_rt_sigtimedwait 137
#define SYS_rt_sigreturn 139

#define SYS_sendfile 71
#define SYS_pselect6 72
#define SYS_ppoll 73
#define SYS_gettid 178

#define SYS_writev 66
#define SYS_set_robust_list 99
#define SYS_get_robust_list 100
#define SYS_futex 98
#define SYS_futex_waitv 449
#define SYS_eventfd2 19
#define SYS_eventfd 290

#define SYS_readlinkat 78
#define SYS_clock_settime 112
#define SYS_clock_gettime 113
#define SYS_clock_getres 114
#define SYS_prlimit64 261
#define SYS_getrandom 278
#define SYS_fstatat 79
#define SYS_ioctl 29
#define SYS_syslog 116

/* Linux generic (asm-generic) event syscalls */
#define SYS_epoll_create1 20
#define SYS_epoll_create 21
#define SYS_epoll_ctl 21
#define SYS_epoll_pwait 22
#define SYS_epoll_pwait2 441
#define SYS_signalfd4 74
#define SYS_signalfd 282
#define SYS_timerfd_create 85
#define SYS_timerfd_settime 86
#define SYS_timerfd_gettime 87

#define SYS_faccessat 48
#define SYS_sysinfo 179
#define SYS_clock_nanosleep 115

#define SYS_getpgid 155

#define SYS_copy_file_range 285
#define SYS_ftruncate 46
#define SYS_fallocate 47

#define SYS_splice 76

#define SYS_symlinkat 36
#define SYS_sync 81
#define SYS_fsync 82
#define SYS_fdatasync 83

/* SysV semaphores (asm-generic numbers) */
#define SYS_semget 190
#define SYS_semctl 191
#define SYS_semtimedop 192
#define SYS_semop 193

/* SysV shared memory and NUMA compatibility (asm-generic numbers) */
#define SYS_socketpair 199
#define SYS_msgget 186
#define SYS_msgctl 187
#define SYS_msgrcv 188
#define SYS_msgsnd 189
#define SYS_shmget 194
#define SYS_shmctl 195
#define SYS_shmat 196
#define SYS_shmdt 197
#define SYS_get_mempolicy 236
#define SYS_fchownat 54
#define SYS_fchown 55

// Small compatibility syscalls (asm-generic numbers, used by LTP)
#define SYS_preadv 69
#define SYS_pwritev 70
#define SYS_preadv2 286
#define SYS_pwritev2 287
#define SYS_personality 92
#define SYS_sched_setparam 118
#define SYS_sched_setscheduler 119
#define SYS_sched_getscheduler 120
#define SYS_sched_getparam 121
#define SYS_sched_setaffinity 122
#define SYS_sched_getaffinity 123
#define SYS_getrusage 165
#define SYS_prctl 167
#define SYS_mlock 228
#define SYS_munlock 229
#define SYS_mlockall 230
#define SYS_munlockall 231
#define SYS_membarrier 283
#define SYS_rseq 293
#define SYS_faccessat2 439
#define SYS_setitimer 103
#define SYS_getitimer 102
#define SYS_setpgid 154
#define SYS_setsid 157
#define SYS_umask 166
#define SYS_msync 227

// Additional LTP compatibility syscalls
#define SYS_fchdir 50
#define SYS_mincore 232
#define SYS_memfd_create 279
#define SYS_openat2 437
#define SYS_name_to_handle_at 264
#define SYS_open_by_handle_at 265
#define SYS_capget 90
#define SYS_capset 91

// Keyrings (asm-generic numbers)
#define SYS_add_key 217
#define SYS_request_key 218
#define SYS_keyctl 219

// fanotify (asm-generic numbers)
#define SYS_fanotify_init 262
#define SYS_fanotify_mark 263

// IPv4 loopback sockets
#define SYS_socket 198
#define SYS_socketpair 199
#define SYS_bind 200
#define SYS_listen 201
#define SYS_accept 202
#define SYS_connect 203
#define SYS_getsockname 204
#define SYS_getpeername 205
#define SYS_sendto 206
#define SYS_recvfrom 207
#define SYS_setsockopt 208
#define SYS_getsockopt 209
#define SYS_sock_shutdown 210

/* inotify (asm-generic 26-28) */
#define SYS_inotify_init1 26
#define SYS_inotify_add_watch 27
#define SYS_inotify_rm_watch 28

/* POSIX message queues (asm-generic 180-185) */
#define SYS_mq_open 180
#define SYS_mq_unlink 181
#define SYS_mq_timedsend 182
#define SYS_mq_timedreceive 183
#define SYS_mq_notify 184
#define SYS_mq_getsetattr 185

#define SYS_sendmsg 211
#define SYS_recvmsg 212
#define SYS_accept4 242
#define SYS_recvmmsg 243
#define SYS_sendmmsg 269

/* Anonymous-fd factories used by LTP's tst_fd iterator (accept03 checks
 * that accept() rejects every non-socket descriptor with ENOTSOCK/EBADF).
 * The objects are real file-descriptor types in the Linux ABI; this kernel
 * only needs their fd identity and close/poll behaviour. */
#define SYS_perf_event_open 241
#define SYS_bpf 280
#define SYS_io_uring_setup 425
#define SYS_open_tree 428
#define SYS_fsopen 430
#define SYS_fspick 433
#define SYS_pidfd_open 434
#define SYS_userfaultfd 444
#define SYS_memfd_secret 447

/* a15 diagnostic: dump iozone I/O counters. */
#define SYS_iozstat 463
