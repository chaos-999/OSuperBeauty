#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"
#include "proc/proc.h"
#include "syscall/syscall.h"
#include "defs.h"
#include "errno.h"

// Fetch the uint64 at addr from the current process.
int fetchaddr(uint64 addr, uint64 *ip) {
    struct proc *p = myproc();
    // if(addr >= p->sz || addr+sizeof(uint64) > p->sz) // both tests needed, in case of overflow
    //   return -1;
    if (copyin(p->pagetable, (char *)ip, addr, sizeof(*ip)) != 0) return -1;
    return 0;
}

// Fetch the nul-terminated string at addr from the current process.
// Returns length of string, not including nul, or -1 for error.
int fetchstr(uint64 addr, char *buf, int max) {
    struct proc *p = myproc();
    if (copyinstr(p->pagetable, buf, addr, max) < 0) {
        return -1;
    }
    return strlen(buf);
}

static uint64 argraw(int n) {
    struct proc *p = myproc();
    switch (n) {
        case 0:
            return p->trapframe->a0;
        case 1:
            return p->trapframe->a1;
        case 2:
            return p->trapframe->a2;
        case 3:
            return p->trapframe->a3;
        case 4:
            return p->trapframe->a4;
        case 5:
            return p->trapframe->a5;
    }
    panic("argraw");
    return -1;
}

// Fetch the nth 32-bit system call argument.
void argint(int n, int *ip) { *ip = argraw(n); }

// Retrieve an argument as a pointer.
// Doesn't check for legality, since
// copyin/copyout will do that.
void argaddr(int n, uint64 *ip) { *ip = argraw(n); }

// Fetch the nth word-sized system call argument as a null-terminated string.
// Copies into buf, at most max.
// Returns string length if OK (including nul), -1 if error.
int argstr(int n, char *buf, int max) {
    uint64 addr;
    argaddr(n, &addr);
    int r = fetchstr(addr, buf, max);
    return r;
}

// Prototypes for the functions that handle system calls.
extern uint64 sys_fork(void);
extern uint64 sys_exit(void);
extern uint64 sys_wait(void);
extern uint64 sys_read(void);
extern uint64 sys_pread64(void);
extern uint64 sys_pwrite64(void);
extern uint64 sys_kill(void);
extern uint64 sys_execve(void);
extern uint64 sys_fstat(void);
extern uint64 sys_statfs(void);
extern uint64 sys_fstatfs(void);
extern uint64 sys_chdir(void);
extern uint64 sys_fchmod(void);
extern uint64 sys_fchmodat(void);
extern uint64 sys_fchown(void);
extern uint64 sys_fchownat(void);
extern uint64 sys_dup(void);
extern uint64 sys_getpid(void);
extern uint64 sys_getppid(void);
extern uint64 sys_sbrk(void);
extern uint64 sys_sleep(void);
extern uint64 sys_uptime(void);
extern uint64 sys_openat(void);
extern uint64 sys_write(void);
extern uint64 sys_unlinkat(void);
extern uint64 sys_linkat(void);
extern uint64 sys_mkdirat(void);
extern uint64 sys_close(void);
extern uint64 sys_mknod(void);
extern uint64 sys_mknodat(void);
extern uint64 sys_exec(void);
extern uint64 sys_pipe2(void);
extern uint64 sys_getcwd(void);
extern uint64 sys_dup3(void);
extern uint64 sys_getdents64(void);
extern uint64 sys_mount(void);
extern uint64 sys_umount2(void);
extern uint64 sys_shutdown(void);
extern uint64 sys_brk(void);
extern uint64 sys_clone(void);
extern uint64 sys_clone3(void);
extern uint64 sys_gettimeofday(void);
extern uint64 sys_settimeofday(void);
extern uint64 sys_nanosleep(void);
extern uint64 sys_wait4(void);
extern uint64 sys_waitid(void);
extern uint64 sys_waitpid(void);
extern uint64 sys_sched_yield(void);
extern uint64 sys_times(void);
extern uint64 sys_uname(void);
extern uint64 sys_mmap(void);
extern uint64 sys_munmap(void);
extern uint64 sys_statx(void);
extern uint64 sys_set_tid_address(void);
extern uint64 sys_getuid(void);
extern uint64 sys_setuid(void);
extern uint64 sys_setresuid(void);
extern uint64 sys_getresuid(void);
extern uint64 sys_setresgid(void);
extern uint64 sys_getresgid(void);
extern uint64 sys_setfsuid(void);
extern uint64 sys_setfsgid(void);
extern uint64 sys_getgroups(void);
extern uint64 sys_setgroups(void);
extern uint64 sys_getgid(void);
extern uint64 sys_setgid(void);
extern uint64 sys_geteuid(void);
extern uint64 sys_getegid(void);
extern uint64 sys_setreuid(void);
extern uint64 sys_setregid(void);
extern uint64 sys_fcntl(void);
extern uint64 sys_flock(void);
extern uint64 sys_exit_group(void);
extern uint64 sys_kills(void);
extern uint64 sys_tkill(void);
extern uint64 sys_tgkill(void);
extern uint64 sys_rt_sigaction(void);
extern uint64 sys_rt_sigprocmask(void);
extern uint64 sys_sigaltstack(void);
extern uint64 sys_perf_event_open(void);
extern uint64 sys_bpf(void);
extern uint64 sys_io_uring_setup(void);
extern uint64 sys_open_tree(void);
extern uint64 sys_fsopen(void);
extern uint64 sys_fspick(void);
extern uint64 sys_pidfd_open(void);
extern uint64 sys_userfaultfd(void);
extern uint64 sys_memfd_secret(void);
extern uint64 sys_rt_sigsuspend(void);
extern uint64 sys_rt_sigtimedwait(void);
extern uint64 sys_rt_sigreturn(void);
extern uint64 sys_sendfile(void);
extern uint64 sys_pselect6(void);
extern uint64 sys_ppoll(void);
extern uint64 sys_epoll_create1(void);
extern uint64 sys_epoll_create(void);
extern uint64 sys_epoll_ctl(void);
extern uint64 sys_epoll_pwait(void);
extern uint64 sys_epoll_pwait2(void);
extern uint64 sys_timerfd_create(void);
extern uint64 sys_timerfd_settime(void);
extern uint64 sys_timerfd_gettime(void);
extern uint64 sys_signalfd4(void);
extern uint64 sys_signalfd(void);
extern uint64 sys_gettid(void);
extern uint64 sys_writev(void);
extern uint64 sys_set_robust_list(void);
extern uint64 sys_get_robust_list(void);
extern uint64 sys_readlinkat(void);
extern uint64 sys_clock_gettime(void);
extern uint64 sys_clock_getres(void);
extern uint64 sys_clock_settime(void);
extern uint64 sys_prlimit64(void);
extern uint64 sys_getrandom(void);
extern uint64 sys_fstatat(void);
extern uint64 sys_ioctl(void);
extern uint64 sys_syslog(void);
extern uint64 sys_faccessat(void);
extern uint64 sys_faccessat2(void);
extern uint64 sys_fchdir(void);
extern uint64 sys_mincore(void);
extern uint64 sys_sysinfo(void);
extern uint64 sys_clock_nanosleep(void);
extern uint64 sys_utimensat(void);
extern uint64 sys_readv(void);
extern uint64 sys_lseek(void);
extern uint64 sys_renameat2(void);
extern uint64 sys_madvise(void);
extern uint64 sys_preadv(void);
extern uint64 sys_pwritev(void);
extern uint64 sys_preadv2(void);
extern uint64 sys_pwritev2(void);
extern uint64 sys_personality(void);
extern uint64 sys_sched_setparam(void);
extern uint64 sys_sched_setscheduler(void);
extern uint64 sys_sched_getscheduler(void);
extern uint64 sys_sched_getparam(void);
extern uint64 sys_sched_setaffinity(void);
extern uint64 sys_sched_getaffinity(void);
extern uint64 sys_getrusage(void);
extern uint64 sys_prctl(void);
extern uint64 sys_setitimer(void);
extern uint64 sys_umask(void);
extern uint64 sys_msync(void);
extern uint64 sys_getitimer(void);
extern uint64 sys_setpgid(void);
extern uint64 sys_setsid(void);
extern uint64 sys_mlock(void);
extern uint64 sys_munlock(void);
extern uint64 sys_mlockall(void);
extern uint64 sys_munlockall(void);
extern uint64 sys_membarrier(void);
extern uint64 sys_rseq(void);
extern uint64 sys_mremap(void);
extern uint64 sys_mprotect(void);
extern uint64 sys_futex(void);
extern uint64 sys_futex_waitv(void);
extern uint64 sys_eventfd(void);
extern uint64 sys_eventfd2(void);
extern uint64 sys_getpgid(void);
extern uint64 sys_copy_file_range(void);
extern uint64 sys_truncate(void);
extern uint64 sys_ftruncate(void);
extern uint64 sys_fallocate(void);
extern uint64 sys_splice(void);
extern uint64 sys_symlinkat(void);
extern uint64 sys_fsync(void);
extern uint64 sys_fdatasync(void);
extern uint64 sys_sync(void);
extern uint64 sys_socketpair(void);
extern uint64 sys_socket(void);
extern uint64 sys_bind(void);
extern uint64 sys_listen(void);
extern uint64 sys_accept(void);
extern uint64 sys_accept4(void);
extern uint64 sys_connect(void);
extern uint64 sys_getsockname(void);
extern uint64 sys_getpeername(void);
extern uint64 sys_sendto(void);
extern uint64 sys_recvfrom(void);
extern uint64 sys_sendmsg(void);
extern uint64 sys_recvmsg(void);
extern uint64 sys_sendmmsg(void);
extern uint64 sys_recvmmsg(void);
extern uint64 sys_setsockopt(void);
extern uint64 sys_getsockopt(void);
extern uint64 sys_sock_shutdown(void);
extern uint64 sys_semget(void);
extern uint64 sys_semctl(void);
extern uint64 sys_semop(void);
extern uint64 sys_semtimedop(void);
extern uint64 sys_msgget(void);
extern uint64 sys_msgctl(void);
extern uint64 sys_msgrcv(void);
extern uint64 sys_msgsnd(void);
extern uint64 sys_shmget(void);
extern uint64 sys_shmat(void);
extern uint64 sys_shmctl(void);
extern uint64 sys_shmdt(void);
extern uint64 sys_get_mempolicy(void);
extern uint64 sys_memfd_create(void);
extern uint64 sys_openat2(void);
extern uint64 sys_name_to_handle_at(void);
extern uint64 sys_open_by_handle_at(void);
extern uint64 sys_capget(void);
extern uint64 sys_io_setup(void);
extern uint64 sys_io_destroy(void);
extern uint64 sys_io_submit(void);
extern uint64 sys_io_cancel(void);
extern uint64 sys_io_getevents(void);
extern uint64 sys_io_pgetevents(void);
extern uint64 sys_add_key(void);
extern uint64 sys_ptrace(void);
extern uint64 sys_request_key(void);
extern uint64 sys_keyctl(void);
extern uint64 sys_fanotify_init(void);
extern uint64 sys_fanotify_mark(void);
extern uint64 sys_capset(void);
extern uint64 sys_mq_open(void);
extern uint64 sys_mq_unlink(void);
extern uint64 sys_mq_timedsend(void);
extern uint64 sys_mq_timedreceive(void);
extern uint64 sys_mq_notify(void);
extern uint64 sys_mq_getsetattr(void);
extern uint64 sys_inotify_init1(void);
extern uint64 sys_inotify_add_watch(void);
extern uint64 sys_inotify_rm_watch(void);
extern uint64 sys_setxattr(void);
extern uint64 sys_lsetxattr(void);
extern uint64 sys_fsetxattr(void);
extern uint64 sys_getxattr(void);
extern uint64 sys_lgetxattr(void);
extern uint64 sys_fgetxattr(void);
extern uint64 sys_listxattr(void);
extern uint64 sys_llistxattr(void);
extern uint64 sys_flistxattr(void);
extern uint64 sys_removexattr(void);
extern uint64 sys_lremovexattr(void);
extern uint64 sys_fremovexattr(void);
extern uint64 sys_process_vm_readv(void);
extern uint64 sys_process_vm_writev(void);

// An array mapping syscall numbers from syscall.h
// to the function that handles the system call.
static uint64 (*syscalls[])(void) = {
    [SYS_fork] sys_fork,
    [SYS_exit] sys_exit,
    [SYS_wait] sys_wait,
    [SYS_pipe2] sys_pipe2,
    [SYS_read] sys_read,
    [SYS_pread64] sys_pread64,
    [SYS_pwrite64] sys_pwrite64,
    [SYS_kill] sys_kill,
    [SYS_execve] sys_execve,
    [SYS_statfs] sys_statfs,
    [SYS_fstatfs] sys_fstatfs,
    [SYS_fstat] sys_fstat,
    [SYS_chdir] sys_chdir,
    [SYS_dup] sys_dup,
    [SYS_getpid] sys_getpid,
    [SYS_getppid] sys_getppid,
    [SYS_sbrk] sys_sbrk,
    [SYS_sleep] sys_sleep,
    [SYS_uptime] sys_uptime,
    [SYS_openat] sys_openat,
    [SYS_write] sys_write,
    [SYS_unlinkat] sys_unlinkat,
    [SYS_linkat] sys_linkat,
    [SYS_mkdirat] sys_mkdirat,
    [SYS_close] sys_close,
    [SYS_mknod] sys_mknod,
    [SYS_mknodat] sys_mknodat,
    [SYS_exec] sys_exec,
    [SYS_getcwd] sys_getcwd,
    [SYS_dup3] sys_dup3,
    [SYS_getdents64] sys_getdents64,
    [SYS_umount2] sys_umount2,
    [SYS_mount] sys_mount,
    [SYS_shutdown] sys_shutdown,
    [SYS_brk] sys_brk,
    [SYS_clone] sys_clone,
    [SYS_clone3] sys_clone3,
    [SYS_gettimeofday] sys_gettimeofday,
    [SYS_settimeofday] sys_settimeofday,
    [SYS_nanosleep] sys_nanosleep,
    [SYS_wait4] sys_wait4,
    [SYS_waitid] sys_waitid,
    [SYS_waitpid] sys_waitpid,
    [SYS_sched_yield] sys_sched_yield,
    [SYS_times] sys_times,
    [SYS_uname] sys_uname,
    [SYS_mmap] sys_mmap,
    [SYS_munmap] sys_munmap,
    [SYS_statx] sys_statx,
    [SYS_set_tid_address] sys_set_tid_address,
    [SYS_getuid] sys_getuid,
    [SYS_setuid] sys_setuid,
    [SYS_setresuid] sys_setresuid,
    [SYS_getresuid] sys_getresuid,
    [SYS_setresgid] sys_setresgid,
    [SYS_getresgid] sys_getresgid,
    [SYS_setfsuid] sys_setfsuid,
    [SYS_setfsgid] sys_setfsgid,
    [SYS_getgroups] sys_getgroups,
    [SYS_setgroups] sys_setgroups,
    [SYS_getgid] sys_getgid,
    [SYS_setgid] sys_setgid,
    [SYS_geteuid] sys_geteuid,
    [SYS_getegid] sys_getegid,
    [SYS_setreuid] sys_setreuid,
    [SYS_setregid] sys_setregid,
    [SYS_fcntl] sys_fcntl,
    [SYS_flock] sys_flock,
    [SYS_exit_group] sys_exit_group,
    [SYS_tkill] sys_tkill,
    [SYS_tgkill] sys_tgkill,
    [SYS_rt_sigaction] sys_rt_sigaction,
    [SYS_rt_sigprocmask] sys_rt_sigprocmask,
    [SYS_sigaltstack] sys_sigaltstack,
    [SYS_perf_event_open] sys_perf_event_open,
    [SYS_bpf] sys_bpf,
    [SYS_io_uring_setup] sys_io_uring_setup,
    [SYS_open_tree] sys_open_tree,
    [SYS_fsopen] sys_fsopen,
    [SYS_fspick] sys_fspick,
    [SYS_pidfd_open] sys_pidfd_open,
    [SYS_userfaultfd] sys_userfaultfd,
    [SYS_memfd_secret] sys_memfd_secret,
    [SYS_rt_sigsuspend] sys_rt_sigsuspend,
    [SYS_ptrace] sys_ptrace,
    [SYS_rt_sigtimedwait] sys_rt_sigtimedwait,
    [SYS_rt_sigreturn] sys_rt_sigreturn,
    [SYS_sendfile] sys_sendfile,
    [SYS_pselect6] sys_pselect6,
    [SYS_ppoll] sys_ppoll,
    [SYS_epoll_create1] sys_epoll_create1,
    [SYS_epoll_create] sys_epoll_create,
    [SYS_epoll_ctl] sys_epoll_ctl,
    [SYS_epoll_pwait] sys_epoll_pwait,
    [SYS_epoll_pwait2] sys_epoll_pwait2,
    [SYS_timerfd_create] sys_timerfd_create,
    [SYS_timerfd_settime] sys_timerfd_settime,
    [SYS_timerfd_gettime] sys_timerfd_gettime,
    [SYS_signalfd4] sys_signalfd4,
    [SYS_signalfd] sys_signalfd,
    [SYS_gettid] sys_gettid,
    [SYS_writev] sys_writev,
    [SYS_set_robust_list] sys_set_robust_list,
    [SYS_get_robust_list] sys_get_robust_list,
    [SYS_readlinkat] sys_readlinkat,
    [SYS_clock_gettime] sys_clock_gettime,
    [SYS_clock_getres] sys_clock_getres,
    [SYS_clock_settime] sys_clock_settime,
    [SYS_prlimit64] sys_prlimit64,
    [SYS_getrandom] sys_getrandom,
    [SYS_fstatat] sys_fstatat,
    [SYS_ioctl] sys_ioctl,
    [SYS_syslog] sys_syslog,
    [SYS_faccessat] sys_faccessat,
    [SYS_sysinfo] sys_sysinfo,
    [SYS_clock_nanosleep] sys_clock_nanosleep,
    [SYS_lseek] sys_lseek,
    [SYS_readv] sys_readv,
    [SYS_utimensat] sys_utimensat,
    [SYS_mremap] sys_mremap,
    [SYS_mprotect] sys_mprotect,
    [SYS_madvise] sys_madvise,
    [SYS_renameat2] sys_renameat2,
    [SYS_futex] sys_futex,
    [SYS_futex_waitv] sys_futex_waitv,
    [SYS_eventfd] sys_eventfd,
    [SYS_eventfd2] sys_eventfd2,
    [SYS_getpgid] sys_getpgid,
    [SYS_copy_file_range] sys_copy_file_range,
    [SYS_truncate] sys_truncate,
    [SYS_ftruncate] sys_ftruncate,
    [SYS_fallocate] sys_fallocate,
    [SYS_splice] sys_splice,
    [SYS_fchmod] sys_fchmod,
    [SYS_fchmodat] sys_fchmodat,
    [SYS_fchown] sys_fchown,
    [SYS_fchownat] sys_fchownat,
    [SYS_symlinkat] sys_symlinkat,
    [SYS_fsync] sys_fsync,
    [SYS_fdatasync] sys_fdatasync,
    [SYS_sync] sys_sync,
    [SYS_socketpair] sys_socketpair,
    [SYS_socket] sys_socket,
    [SYS_bind] sys_bind,
    [SYS_listen] sys_listen,
    [SYS_accept] sys_accept,
    [SYS_accept4] sys_accept4,
    [SYS_connect] sys_connect,
    [SYS_getsockname] sys_getsockname,
    [SYS_getpeername] sys_getpeername,
    [SYS_sendto] sys_sendto,
    [SYS_recvfrom] sys_recvfrom,
    [SYS_sendmsg] sys_sendmsg,
    [SYS_recvmsg] sys_recvmsg,
    [SYS_sendmmsg] sys_sendmmsg,
    [SYS_recvmmsg] sys_recvmmsg,
    [SYS_setsockopt] sys_setsockopt,
    [SYS_getsockopt] sys_getsockopt,
    [SYS_sock_shutdown] sys_sock_shutdown,
    [SYS_semget] sys_semget,
    [SYS_semctl] sys_semctl,
    [SYS_semtimedop] sys_semtimedop,
    [SYS_semop] sys_semop,
    [SYS_msgget] sys_msgget,
    [SYS_msgctl] sys_msgctl,
    [SYS_msgrcv] sys_msgrcv,
    [SYS_msgsnd] sys_msgsnd,
    [SYS_shmget] sys_shmget,
    [SYS_shmat] sys_shmat,
    [SYS_shmctl] sys_shmctl,
    [SYS_shmdt] sys_shmdt,
    [SYS_get_mempolicy] sys_get_mempolicy,
[SYS_preadv] sys_preadv,
    [SYS_pwritev] sys_pwritev,
    [SYS_preadv2] sys_preadv2,
    [SYS_pwritev2] sys_pwritev2,
    [SYS_personality] sys_personality,
    [SYS_sched_setparam] sys_sched_setparam,
    [SYS_sched_setscheduler] sys_sched_setscheduler,
    [SYS_sched_getscheduler] sys_sched_getscheduler,
    [SYS_sched_getparam] sys_sched_getparam,
    [SYS_sched_setaffinity] sys_sched_setaffinity,
    [SYS_sched_getaffinity] sys_sched_getaffinity,
    [SYS_getrusage] sys_getrusage,
    [SYS_prctl] sys_prctl,
    [SYS_mlock] sys_mlock,
    [SYS_munlock] sys_munlock,
    [SYS_mlockall] sys_mlockall,
    [SYS_munlockall] sys_munlockall,
    [SYS_membarrier] sys_membarrier,
    [SYS_rseq] sys_rseq,
    [SYS_faccessat2] sys_faccessat2,
    [SYS_iozstat] sys_iozstat,
    [SYS_fchdir] sys_fchdir,
    [SYS_mincore] sys_mincore,
[SYS_setitimer] sys_setitimer,
    [SYS_getitimer] sys_getitimer,
    [SYS_setpgid] sys_setpgid,
    [SYS_umask] sys_umask,
    [SYS_msync] sys_msync,
    [SYS_setsid] sys_setsid,
    [SYS_memfd_create] sys_memfd_create,
    [SYS_openat2] sys_openat2,
    [SYS_name_to_handle_at] sys_name_to_handle_at,
    [SYS_open_by_handle_at] sys_open_by_handle_at,
    [SYS_capget] sys_capget,
    [SYS_add_key] sys_add_key,
    [SYS_io_setup] sys_io_setup,
    [SYS_io_destroy] sys_io_destroy,
    [SYS_io_submit] sys_io_submit,
    [SYS_io_cancel] sys_io_cancel,
    [SYS_io_getevents] sys_io_getevents,
    [SYS_io_pgetevents] sys_io_pgetevents,
    [SYS_io_pgetevents_time64] sys_io_pgetevents,
    [SYS_request_key] sys_request_key,
    [SYS_keyctl] sys_keyctl,
    [SYS_fanotify_init] sys_fanotify_init,
    [SYS_fanotify_mark] sys_fanotify_mark,
    [SYS_capset] sys_capset,
    [SYS_mq_open] sys_mq_open,
    [SYS_mq_unlink] sys_mq_unlink,
    [SYS_mq_timedsend] sys_mq_timedsend,
    [SYS_mq_timedreceive] sys_mq_timedreceive,
    [SYS_mq_notify] sys_mq_notify,
    [SYS_mq_getsetattr] sys_mq_getsetattr,
    [SYS_inotify_init1] sys_inotify_init1,
    [SYS_inotify_add_watch] sys_inotify_add_watch,
    [SYS_inotify_rm_watch] sys_inotify_rm_watch,
    [SYS_setxattr] sys_setxattr,
    [SYS_lsetxattr] sys_lsetxattr,
    [SYS_fsetxattr] sys_fsetxattr,
    [SYS_getxattr] sys_getxattr,
    [SYS_lgetxattr] sys_lgetxattr,
    [SYS_fgetxattr] sys_fgetxattr,
    [SYS_listxattr] sys_listxattr,
    [SYS_llistxattr] sys_llistxattr,
    [SYS_flistxattr] sys_flistxattr,
    [SYS_removexattr] sys_removexattr,
    [SYS_lremovexattr] sys_lremovexattr,
    [SYS_fremovexattr] sys_fremovexattr,
    [SYS_process_vm_readv] sys_process_vm_readv,
    [SYS_process_vm_writev] sys_process_vm_writev,
};

// `p` is supplied by the trap handler, which already called myproc(): asking
// for it again costs a CSR read plus a dependent load on every syscall.
void syscall(struct proc *p) {
    int num = p->trapframe->a7;
    if (num >= 0 && num < (int)NELEM(syscalls) && syscalls[num]) {
        // Use num to lookup the system call function for num, call it,
        // and store its return value in p->trapframe->a0
        uint64 ret = syscalls[num]();
        /*
         * rt_sigreturn restores the interrupted user context (including the
         * syscall return value in a0) from the signal frame.  Writing the
         * sigreturn syscall's own return value here would clobber it with 0:
         * a wait() that was interrupted by SIGALRM then looked like it
         * returned 0, which made LTP mmapstress01 abort with "unknown child
         * pid 0".  Linux ignores rt_sigreturn's return value for this reason.
         */
        if (num != SYS_rt_sigreturn)
            p->trapframe->a0 = ret;
    } else {
        printf("%d %s: unknown sys call %d\n", p->pid, p->name, num);
        p->trapframe->a0 = -ENOSYS;
    }
}