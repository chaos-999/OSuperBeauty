/*
 * b9-final pilot init: run only the POSIX mqueue LTP binaries under both libcs
 * and print one machine-parsable RESULT line per case.  This file is a test
 * harness only; it is not part of b9-mq.patch.
 */

#include "types.h"
#include "fs/stat.h"
#include "user/user.h"
#include "fs/fcntl.h"

#define CONSOLE 1

static const char *tests[] = {
    "inotify_init1_01", "inotify_init1_02",
    "inotify01", "inotify02", "inotify04", "inotify05",
    "inotify06", "inotify09", "inotify10", "inotify11",
};

static void sjoin(char *dst, const char *a, const char *b) {
    int i = 0;
    while (*a) dst[i++] = *a++;
    while (*b) dst[i++] = *b++;
    dst[i] = 0;
}

static int has_sub(const char *s, const char *t) {
    for (; *s; s++) {
        const char *a = s, *b = t;
        while (*b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static void reap_all(void) {
    kill(-1, 9);
    for (int i = 0; i < 200; i++) {
        int st;
        int r = waitpid(-1, &st, 1);
        if (r < 0) break;
        if (r == 0) {
            struct timespec ms = {0, 2000000};
            nanosleep(&ms, 0);
        }
    }
}

static void run_one(const char *libc, const char *name) {
    char path[128], tmp[128];
    sjoin(tmp, libc, "/ltp/testcases/bin/");
    sjoin(path, tmp, name);

    printf("RUN PILOT %s %s\n", libc, name);
    struct timespec c0, c1;
    clock_gettime(1, &c0);

    unlinkat(AT_FDCWD, "/tmp/p.out", 0);
    int pid = fork();
    if (pid == 0) {
        close(1);
        close(2);
        int fd = open("/tmp/p.out", O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd >= 0) dup(1);
        char *av[] = {(char *)name, 0};
        char *ev[] = {libc[1] == 'm' ? "LD_LIBRARY_PATH=/musl/lib"
                                    : "LD_LIBRARY_PATH=/glibc/lib",
                      0};
        execve(path, av, ev);
        exit(127);
    }

    int st = 0, done = 0, pump_off = 0;
    if (pid > 0) {
        struct timespec w0, wn;
        clock_gettime(1, &w0);
        for (;;) {
            int wp = waitpid(pid, &st, 1);
            if (wp == pid || wp < 0) { done = 1; break; }
            clock_gettime(1, &wn);
            if (wn.tv_sec - w0.tv_sec >= 900) break;
            /* Pump new test output to the serial log so an interrupted
             * pilot still shows the last case that ran. */
            int pf = open("/tmp/p.out", O_RDONLY, 0);
            if (pf >= 0) {
                char tb[1024];
                int tr = read(pf, tb, sizeof(tb));
                if (tr > pump_off) {
                    write(1, "  | ", 4);
                    write(1, tb + pump_off, tr - pump_off);
                    pump_off = tr;
                }
                close(pf);
            }
            struct timespec ms = {0, 100000000};
            nanosleep(&ms, 0);
        }
        if (!done) {
            kill(pid, 9);
            for (int i = 0; i < 100; i++) {
                int wp = waitpid(pid, &st, 1);
                if (wp == pid || wp < 0) break;
                struct timespec ms = {0, 10000000};
                nanosleep(&ms, 0);
            }
        }
    }

    struct timespec settle = {0, 100000000};
    nanosleep(&settle, 0);

    int pass = 0, fail = 0, brk = 0, skip = 0;
    int fd = open("/tmp/p.out", O_RDONLY, 0);
    if (fd >= 0) {
        static char buf[16384];
        static char line[1024];
        int ll = 0, r;
        while ((r = read(fd, buf, sizeof(buf))) > 0) {
            for (int k = 0; k < r; k++) {
                char c = buf[k];
                if (c == '\n') {
                    line[ll] = 0;
                    if (has_sub(line, "TPASS")) { pass++; printf("  %s\n", line); }
                    else if (has_sub(line, "TFAIL")) { fail++; printf("  %s\n", line); }
                    else if (has_sub(line, "TBROK")) { brk++; printf("  %s\n", line); }
                    else if (has_sub(line, "TCONF") || has_sub(line, "TSKIP")) {
                        skip++;
                        printf("  %s\n", line);
                    }
                    ll = 0;
                } else if (ll < (int)sizeof(line) - 1) {
                    line[ll++] = c;
                }
            }
        }
        if (ll > 0) {
            line[ll] = 0;
            if (has_sub(line, "TPASS")) { pass++; printf("  %s\n", line); }
            else if (has_sub(line, "TFAIL")) { fail++; printf("  %s\n", line); }
        }
        close(fd);
    }

    clock_gettime(1, &c1);
    long ms = (c1.tv_sec - c0.tv_sec) * 1000 + (c1.tv_nsec - c0.tv_nsec) / 1000000;
    printf("RESULT %s %s pass=%d fail=%d brk=%d skip=%d status=%d done=%d ms=%ld\n",
           libc, name, pass, fail, brk, skip, st & 0xff, done, ms);
    reap_all();
}

int main(void) {
    if (open("console", O_RDWR) < 0) {
        mknod("console", CONSOLE, 0);
        open("console", O_RDWR);
    }
    dup(0);
    dup(0);

    mkdirat(AT_FDCWD, "/tmp", 0777);
    mkdirat(AT_FDCWD, "/boot", 0755);
    int cfg = open("/boot/config-4.19.0", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (cfg >= 0) {
        const char *cs = "CONFIG_SYSVIPC=y\nCONFIG_SYSVIPC_SYSCTL=y\n"
                         "CONFIG_CHECKPOINT_RESTORE=y\nCONFIG_PROC_FS=y\n"
                         "CONFIG_EXT4_FS=y\nCONFIG_64BIT=y\nCONFIG_MMU=y\n"
                         "CONFIG_AIO=y\nCONFIG_EVENTFD=y\n";
        write(cfg, cs, strlen(cs));
        close(cfg);
    }
    mkdirat(AT_FDCWD, "/dev", 0777);
    mknod("/dev/null", 1, 3);
    mkdirat(AT_FDCWD, "/lib", 0755);
    mkdirat(AT_FDCWD, "/lib64", 0755);
    mkdirat(AT_FDCWD, "/usr", 0755);
    mkdirat(AT_FDCWD, "/usr/lib64", 0755);
    /* RV loaders. */
    linkat(AT_FDCWD, "/musl/lib/libc.so", AT_FDCWD, "/lib/ld-musl-riscv64.so.1", 0);
    linkat(AT_FDCWD, "/glibc/lib/ld-linux-riscv64-lp64d.so.1", AT_FDCWD,
           "/lib/ld-linux-riscv64-lp64d.so.1", 0);
    linkat(AT_FDCWD, "/glibc/lib/libc.so.6", AT_FDCWD, "/lib/libc.so.6", 0);
    /* LA loaders. */
    linkat(AT_FDCWD, "/musl/lib/libc.so", AT_FDCWD,
           "/lib64/ld-musl-loongarch-lp64d.so.1", 0);
    linkat(AT_FDCWD, "/glibc/lib/ld-linux-loongarch-lp64d.so.1", AT_FDCWD,
           "/lib64/ld-linux-loongarch-lp64d.so.1", 0);
    linkat(AT_FDCWD, "/glibc/lib/ld-linux-loongarch-lp64d.so.1", AT_FDCWD,
           "/usr/lib64/ld-linux-loongarch-lp64d.so.1", 0);
    linkat(AT_FDCWD, "/glibc/lib/libc.so.6", AT_FDCWD, "/usr/lib64/libc.so.6", 0);

    printf("\n===== b19 inotify pilot =====\n");
    int n = (int)(sizeof(tests) / sizeof(tests[0]));
    for (int l = 0; l < 2; l++) {
        const char *libc = l == 0 ? "/musl" : "/glibc";
        for (int i = 0; i < n; i++) run_one(libc, tests[i]);
    }
    printf("PILOT DONE\n");
    /* init must never exit (the kernel panics on "init exiting"). */
    for (;;) {
        struct timespec ms = {0, 100000000};
        nanosleep(&ms, 0);
    }
}
