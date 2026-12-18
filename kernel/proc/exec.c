#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "platform.h"
#include "lock/lock.h"  // 假设锁的定义在这里
#include "proc/proc.h"
#include "defs.h"
#include "lib/elf.h"
#include "fs/vfs/inode.h"
#include "fs/vfs_ext4_ext.h"
#include "fanotify.h"
#include "fs/vfs/ops.h"
#include "errno.h"

int flags2perm(int flags) {
#ifdef RISCV
    int perm = 0;
    if (flags & 0x1) perm = PTE_X;
    if (flags & 0x2) perm |= PTE_W;
    return perm;
#elif defined(LOONGARCH)
    int perm = PTE_P | PTE_PLV | PTE_MAT | PTE_D;
    if ((flags & 0x1) == 0) {
        perm |= PTE_NX;
    }
    if (flags & 0x2) {
        perm |= PTE_W;
    }
    return perm;
#endif
}

#define AUXV(id, val)       \
    do {                    \
        aux[index++] = id;  \
        aux[index++] = val; \
    } while (0);

/* v21.43: map the exec-time stack pages that will receive argv/envp/auxv
 * in the NEW page table.  The process still runs on the old table here,
 * so the normal lazy-fault path (myproc()->pagetable) cannot be used. */
/* v21.43: zero [lo,hi) inside a freshly mapped, non-zeroed segment. */
static void exec_zero_range(pagetable_t pagetable, uint64 lo, uint64 hi) {
    for (uint64 a = lo; a < hi;) {
        uint64 pa = walkaddr(pagetable, PGROUNDDOWN(a));
        if (pa == 0) {
            a = PGROUNDDOWN(a) + PGSIZE;
            continue;
        }
        uint64 off = a & (uint64)(PGSIZE - 1);
        uint64 n = (uint64)PGSIZE - off;
        if (n > hi - a)
            n = hi - a;
        memset((void *)(pa + off), 0, n);
        a += n;
    }
}

static int exec_stack_map(pagetable_t pagetable, uint64 lo, uint64 hi) {
    for (uint64 a = PGROUNDDOWN(lo); a < hi; a += PGSIZE) {
        if (walkaddr(pagetable, a) != 0)
            continue;
        void *pa = kalloc();
        if (pa == 0)
            return -1;
#ifdef RISCV
        int perm = PTE_W | PTE_R | PTE_U;
#else
        int perm = PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D;
#endif
        if (mappages_try(pagetable, a, PGSIZE, (uint64)pa, perm) != 0) {
            kfree(pa);
            return -1;
        }
    }
    return 0;
}

static int loadseg(pde_t *, uint64, struct inode *, uint, uint);

/*
 * Record the real executable path for /proc/self/exe.
 *
 * Do not store the literal "/proc/self/exe": doing so makes the next
 * /proc/self/exe lookup resolve to itself and fail.  Also store an absolute
 * path so a later chdir() does not change what /proc/self/exe refers to.
 */
static void set_exec_path(const char *path) {
    struct proc *p = myproc();
    char absolute[MAXPATH];

    if (strncmp(path, "/proc/self/exe", 14) == 0
        && (path[14] == '\0' || path[14] == '/'))
        return;

    get_absolute_path(path, p->cwd.path, absolute);
    safestrcpy(p->exec_path, absolute, MAXPATH);
}

#if defined(RISCV) || defined(LOONGARCH)
/*
 * 动态链接二进制在 ELF 的 PT_INTERP 中给出解释器路径，例如：
 *   RISC-V: /lib/ld-musl-riscv64-sf.so.1
 *           /lib/ld-linux-riscv64-lp64d.so.1
 *   LA:     /lib64/ld-musl-loongarch-lp64d.so.1
 *           /lib64/ld-linux-loongarch-lp64d.so.1
 *
 * 测试镜像并没有这些标准路径：musl 的 libc.so 在 /musl/lib/libc.so，
 * glibc 的解释器在 /glibc/lib/ld-linux-*-lp64d.so.1。
 * 所以先按原路径找，再尝试镜像里的实际位置。
 */
static struct inode *exec_open_interp(const char *path) {
    struct inode *ip = namei((char *)path);
    if (ip)
        return ip;

    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            base = p + 1;

    char alt[MAXPATH];
    const char *dirs[] = {"/musl/lib/", "/glibc/lib/"};
    for (int d = 0; d < (int)(sizeof(dirs) / sizeof(dirs[0])); d++) {
        int n = strlen(dirs[d]);
        safestrcpy(alt, dirs[d], MAXPATH);
        safestrcpy(alt + n, base, MAXPATH - n);
        ip = namei(alt);
        if (ip)
            return ip;
    }

    /*
     * musl 的 libc.so 同时就是动态链接器本身。镜像里没有
     * ld-musl-riscv64*.so.1 / ld-musl-loongarch-lp64d.so.1 这些名字，
     * 统一回落到 /musl/lib/libc.so。
     */
    if (strncmp(base, "ld-musl-", 8) == 0)
        return namei("/musl/lib/libc.so");

    return 0;
}

static int exec_load_interp(pagetable_t pagetable, struct inode *ip,
                            uint64 base, uint64 *entry_out, uint64 *end_out) {
    struct elfhdr lelf;
    struct proghdr ph;
    uint64 off;
    int i;
    uint64 maxend = base;

    if (ip->i_op->read(ip, 0, (uint64)&lelf, 0, sizeof(lelf)) != sizeof(lelf))
        return -1;
    if (lelf.magic != ELF_MAGIC)
        return -1;

    for (i = 0, off = lelf.phoff; i < lelf.phnum; i++, off += sizeof(ph)) {
        if (ip->i_op->read(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph))
            return -1;
        if (ph.type != ELF_PROG_LOAD)
            continue;
        if (ph.memsz < ph.filesz)
            return -1;
        if (ph.vaddr + ph.memsz < ph.vaddr)
            return -1;

        uint64 va = base + ph.vaddr;
        uint64 vend = va + ph.memsz;
        if (va < base || vend < va)
            return -1;
        if (uva_shadowed(va, ph.memsz))
            return -1;
        if (vend > maxend)
            maxend = vend;

        /* 解释器不进入 p->sz，单独映射到 base 以上的固定区域。 */
#ifdef RISCV
        int perm = PTE_W | PTE_X | PTE_R | PTE_U;
#elif defined(LOONGARCH)
        int perm = PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D;
#endif
        /* kalloc() already zeroes the page.  The old loop zeroed every
         * interpreter page twice (kalloc + memset) and then cleared BSS a
         * third time.  Use kalloc_nz() and zero only the bytes outside the
         * file image [va, va+filesz) in each mapped page; loadseg() writes
         * that image directly. */
        uint64 fstart = va;
        uint64 fend = va + ph.filesz;
        for (uint64 pg = PGROUNDDOWN(va); pg < PGROUNDUP(vend); pg += PGSIZE) {
            char *mem = kalloc_nz();
            if (mem == 0)
                return -1;
            if (pg < fstart) {
                uint64 z = (fstart < pg + PGSIZE) ? (fstart - pg) : PGSIZE;
                memset(mem, 0, z);
            }
            if (pg + PGSIZE > fend) {
                uint64 s = (fend > pg) ? (fend - pg) : 0;
                memset(mem + s, 0, PGSIZE - s);
            }
            if (mappages(pagetable, pg, PGSIZE, (uint64)mem, perm) < 0) {
                kfree(mem);
                return -1;
            }
        }

        /* 拷贝文件内容。va 可能不是页对齐的。改为 64 KiB 批量读，避免每页
         * 一次 i_op->read()（ext4 每次都按路径重新打开文件）。 */
        if (ph.filesz != 0 &&
            loadseg(pagetable, va, ip, ph.off, ph.filesz) < 0)
            return -1;
    }

    *entry_out = base + lelf.entry;
    if (end_out) *end_out = maxend;
    return 0;
}
#endif /* RISCV || LOONGARCH */

/*
 * B50: minimal binfmt_script (#! interpreter) support.
 *
 * The kernel previously returned -ENOEXEC for every non-ELF file, so
 * execve() of a shell script only worked when the calling libc retried
 * with /bin/sh (musl does, glibc's execvp does, LTP's tst_mkfs does not).
 * This implements the Linux binfmt_script rewrite for up to SB_MAX levels:
 *
 *   #!<interp>[ <optional-arg>]\n
 *   argv = [interp, optional-arg?, script-path, original argv[1..]]
 *
 * state->interp/arg are owned by the caller (execve stack frame) and stay
 * alive for the whole exec.  The original argv is never mutated: sys_execve
 * kfree()s every element of its own array after execve() returns.
 *
 * Return 0 = not a script (run the existing ELF path unchanged),
 *        1 = *out_path / *out_argv rewritten,
 *        <0 = errno.
 */
#define SB_MAX 2

struct sb_state {
    char interp[SB_MAX][MAXPATH];
    char arg[SB_MAX][MAXPATH];
    char *av[SB_MAX][MAXARG];
};

static int exec_shebang(char *path, char **argv, struct sb_state *state,
                        char **out_path, char ***out_argv)
{
    char buf[256];
    char *cur_path = path;
    char **cur_argv = argv;
    int level;

    for (level = 0; level < SB_MAX; level++) {
        struct inode *sip = namei(cur_path);
        int n;

        if (sip == 0)
            return 0;               /* missing file: existing -ENOENT path */
        sip->i_op->lock(sip);
        n = sip->i_op->read(sip, 0, (uint64)buf, 0, sizeof(buf) - 1);
        sip->i_op->unlock(sip);
        if (n < 2 || buf[0] != '#' || buf[1] != '!') {
            if (level == 0)
                return 0;           /* regular ELF or plain text */
            *out_path = cur_path;
            *out_argv = cur_argv;
            return 1;
        }
        buf[n] = '\0';

        /* The script itself must be executable (Linux does this before
         * following the interpreter); keeps execve03's 0444 EACCES. */
        {
            struct kstat st;
            if (vfs_ext_stat(cur_path, &st, 0) == 0) {
                if ((st.st_mode & 0111) == 0) {
                    return -EACCES;
                }
            }
        }

        char *p = buf + 2;
        while (*p == ' ' || *p == '\t')
            p++;
        char *istart = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
            p++;
        int ilen = p - istart;
        if (ilen == 0)
            return -ENOEXEC;
        if (ilen >= MAXPATH)
            return -ENAMETOOLONG;
        memmove(state->interp[level], istart, ilen);
        state->interp[level][ilen] = '\0';

        char *astart = 0;
        int alen = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p && *p != '\n' && *p != '\r') {
            astart = p;
            while (*p && *p != '\n' && *p != '\r')
                p++;
            alen = p - astart;
            if (alen >= MAXPATH)
                return -E2BIG;
            memmove(state->arg[level], astart, alen);
            state->arg[level][alen] = '\0';
        }

        int ai = 0;
        state->av[level][ai++] = state->interp[level];
        if (astart)
            state->av[level][ai++] = state->arg[level];
        state->av[level][ai++] = cur_path;
        for (int k = 1; cur_argv[k]; k++) {
            if (ai >= MAXARG - 1)
                return -E2BIG;
            state->av[level][ai++] = cur_argv[k];
        }
        state->av[level][ai] = 0;

        cur_argv = state->av[level];
        cur_path = state->interp[level];
    }
    return -ELOOP;
}

#ifdef RISCV
int execve(char *path, char **argv, char **envp) {
    char *s, *last;
    int i, off, ret = -1;
    uint64 envc, argc, sz = 0, sp, ustack[MAXARG], estack[MAXENV], stackbase;
    struct elfhdr elf;
    struct inode *ip;
    struct proghdr ph;
    char interp_buf[MAXPATH] = {0};
    uint64 interp_off = 0, interp_len = 0;
    uint64 interp_base = 0, interp_entry = 0, interp_end = 0;
    int has_interp = 0;
    pagetable_t pagetable = 0, oldpagetable;
    struct proc *p = myproc();
    int was_shared = p->pt_shared;
    int has_setuid = 0, has_setgid = 0;
    uint file_uid = 0, file_gid = 0;
    struct sb_state sb;
    char *sb_path;
    char **sb_argv;
    int hdr_n;

    // printf("VF2DBG: execve path=%s\n", path);

restart:
    /* v21.45: a "#!" script is detected from the ELF header read below.
     * The old code resolved every path with namei()+read() *before* the
     * ELF check, so each exec walked the path twice (three times for a
     * text file) only to discover it is not a script.  Reset the setuid
     * state so a script's inode cannot leak flags into the interpreter. */
    has_setuid = has_setgid = 0;
    if ((ip = namei(path)) == 0) {
        /* Linux distinguishes ENOENT from ENOTDIR (a non-directory in the
         * path prefix); ext4 namei() collapses both to ENOENT. */
        int slash = -1;
        for (int si = 0; path[si]; si++)
            if (path[si] == '/') slash = si;
        if (slash > 0 && slash < MAXPATH) {
            char prefix[MAXPATH];
            memmove(prefix, path, slash);
            prefix[slash] = 0;
            if (vfs_ext_is_dir(prefix) == -ENOTDIR)
                return -ENOTDIR;
        }
        return -ENOENT;
    }
    /* Linux exec permission: at least one execute bit is required, even
     * for root (execve03's 0444 file expects EACCES).  The VFS inode's
     * i_mode field is not populated, so ask the filesystem by path. */
    if (ip->i_mode != 0) {
        if ((ip->i_mode & 0111) == 0) {
            ret = -EACCES;
            goto bad;
        }
    } else {
        struct kstat eks;
        if (vfs_ext_stat(path, &eks, 0) == 0 && (eks.st_mode & 0111) == 0) {
            ret = -EACCES;
            goto bad;
        }
    }
    fanotify_exec_event(path);
    ip->i_op->lock(ip);

    // 检查文件的setuid/setgid位
    if (ip->i_mode & S_ISUID) {
        has_setuid = 1;
        file_uid = ip->i_uid;
    }
    if (ip->i_mode & S_ISGID) {
        has_setgid = 1;
        file_gid = ip->i_gid;
    }

    // Check ELF header
    hdr_n = ip->i_op->read(ip, 0, (uint64)&elf, 0, sizeof(elf));
    if (hdr_n != (int)sizeof(elf) || elf.magic != ELF_MAGIC) {
        /* Non-ELF.  Only a "#!" prefix needs exec_shebang(); a plain text
         * file is ENOEXEC (the caller's libc may retry with /bin/sh).
         * /tmp/hello, the file lmbench lat_proc exec execve()s, is such a
         * text file: this path used to open it twice (once here, once in
         * exec_shebang) and now opens it once. */
        if (hdr_n >= 2 && ((char *)&elf)[0] == '#' && ((char *)&elf)[1] == '!') {
            ip->i_op->unlock(ip);
            ip = 0;
            int sr = exec_shebang(path, argv, &sb, &sb_path, &sb_argv);
            if (sr < 0)
                return sr;
            if (sr > 0) {
                path = sb_path;
                argv = sb_argv;
                goto restart;
            }
        }
        ret = -ENOEXEC;  /* let musl/glibc know it's a script, not an ELF */
        goto bad;
    }

    if ((pagetable = proc_pagetable(p)) == 0) goto bad;

    /*
     * ET_DYN (PIE) binaries are linked with their first LOAD at vaddr 0.
     * Mapping them at 0 leaves the NULL page readable/writable, so
     * getrandom(NULL)/read(NULL) silently succeed instead of returning
     * EFAULT (LTP getrandom01 on RV).  Linux loads PIEs at a non-zero
     * random base; use a fixed 64 KiB bias (the dynamic linker gets the
     * adjusted AT_PHDR/AT_ENTRY and relocates the image).  ET_EXEC
     * binaries (native binaries, LA LTP) keep their link address.
     */
    uint64 load_bias = (elf.type == 3 /* ET_DYN */) ? 0x10000 : 0;
    uint64 elf_entry = load_bias + elf.entry;

    // printf("execve: Loading %s, ELF entry point: 0x%lx\n", path, elf_entry);

    // Load program into memory.  Map from the first segment base (not 0),
    // so the NULL page and the load-bias gap stay unmapped.
    uint64 first_load_vaddr = 0;
    uint64 start_vaddr = 0;
    int first_load_set = 0;
    int start_set = 0;
    for (i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)) {
        if (ip->i_op->read(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph)) goto bad;
        if (ph.type == ELF_PROG_INTERP) {
            if (ph.filesz < MAXPATH) {
                interp_off = ph.off;
                interp_len = ph.filesz;
            }
            continue;
        }
        if (ph.type != ELF_PROG_LOAD) continue;
        uint64 seg_va = load_bias + ph.vaddr;
        uint64 seg_end = seg_va + ph.memsz;
        if (!first_load_set || seg_va < first_load_vaddr) {
            first_load_vaddr = seg_va;
            first_load_set = 1;
        }
        if (ph.memsz < ph.filesz) goto bad;
        if (seg_end < seg_va) goto bad;
        if (!start_set || PGROUNDDOWN(seg_va) < start_vaddr) {
            start_vaddr = PGROUNDDOWN(seg_va);
            start_set = 1;
        }
        uint64 sz1;
        uint64 alloc_lo = start_vaddr;
        uint64 alloc_hi = PGROUNDUP(seg_end);
        if ((sz1 = uvmalloc_nz(pagetable, alloc_lo, alloc_hi,
                               PTE_W | PTE_X | PTE_R | PTE_U)) == 0)
            goto bad;
        start_vaddr = alloc_hi;
        sz = sz1;

        uint margin_size = 0;
        if ((seg_va % PGSIZE) != 0) {
            margin_size = seg_va % PGSIZE;
        }

        if (loadseg(pagetable, PGROUNDDOWN(seg_va), ip, PGROUNDDOWN(ph.off),
                    ph.filesz + margin_size) < 0) {
            goto bad;
        }
        /* loadseg wrote [PGROUNDDOWN(seg_va), seg_va+filesz); everything else
         * in the allocation must be zero. */
        exec_zero_range(pagetable, alloc_lo, PGROUNDDOWN(seg_va));
        exec_zero_range(pagetable, seg_va + ph.filesz, alloc_hi);
    }

    /* 读取 PT_INTERP 指定的动态链接器路径。 */
    if (interp_len > 0) {
        if (ip->i_op->read(ip, 0, (uint64)interp_buf, interp_off, interp_len) !=
            (int)interp_len)
            goto bad;
        interp_buf[interp_len] = '\0';
    }

    ip->i_op->unlock(ip);
    ip = 0;

    /* 动态链接：加载解释器，并把入口切到解释器。 */
    if (interp_len > 0) {
        struct inode *lip = exec_open_interp(interp_buf);
        if (lip == 0) {
            printf("execve: interpreter not found: %s\n", interp_buf);
            goto bad;
        }
        lip->i_op->lock(lip);
        interp_base = 0x40000000;
        if (exec_load_interp(pagetable, lip, interp_base, &interp_entry, &interp_end) < 0) {
            lip->i_op->unlock(lip);
            goto bad;
        }
        lip->i_op->unlock(lip);
        has_interp = 1;
    }

    p = myproc();
    uint64 oldsz = p->sz;

    // Allocate stack at fixed high address (separate from program segments)
    // Use USTACK definitions from memlayout.h for separated layout
    sz = PGROUNDUP(sz);  // Only program segments, no stack
    uint64 sz1;

    // v21.43: the 1 MiB user stack is mapped lazily on the first touch.
    // Eagerly allocating 256 zeroed pages cost ~0.4-0.8 ms on every execve.
    // The guard page (USTACK - PGSIZE) stays unmapped, as before.

    sp = USTACK_TOP;
    stackbase = USTACK;
    sp -= sizeof(uint64);

    for (envc = 0; envp[envc]; envc++) {
        if (envc >= MAXENV) {
            goto bad;
        }
        sp -= strlen(envp[envc]) + 1;
        sp -= sp % 16;
        if (sp < stackbase) {
            goto bad;
        }
        if (exec_stack_map(pagetable, sp, sp + strlen(envp[envc]) + 1) < 0) goto bad;
        if (copyout(pagetable, sp, envp[envc], strlen(envp[envc]) + 1) < 0) {
            goto bad;
        }
        estack[envc] = sp;
    }
    estack[envc] = 0;

    // Push argument strings, prepare rest of stack in ustack.
    for (argc = 0; argv[argc]; argc++) {
        if (argc >= MAXARG) goto bad;
        sp -= strlen(argv[argc]) + 1;
        sp -= sp % 16;  // riscv sp must be 16-byte aligned
        if (sp < stackbase) goto bad;
        if (exec_stack_map(pagetable, sp, sp + strlen(argv[argc]) + 1) < 0) goto bad;
        if (copyout(pagetable, sp, argv[argc], strlen(argv[argc]) + 1) < 0) goto bad;
        ustack[argc] = sp;
    }
    ustack[argc] = 0;

    // Build auxv first (we will lay out as: argc | argv[] | envp[] | auxv[])
    uint64 aux[MAX_AT * 2];
    int index = 0;
    AUXV(AT_HWCAP, 0);
    AUXV(AT_PAGESZ, PGSIZE);
    AUXV(AT_PHDR, first_load_vaddr + elf.phoff);
    AUXV(AT_PHENT, elf.phentsize);
    AUXV(AT_PHNUM, elf.phnum);
    AUXV(AT_BASE, has_interp ? interp_base : 0);
    AUXV(AT_ENTRY, elf_entry);
    AUXV(AT_UID, p->uid);
    AUXV(AT_EUID, has_setuid ? file_uid : p->euid);
    AUXV(AT_GID, p->gid);
    AUXV(AT_EGID, has_setgid ? file_gid : p->egid);
    AUXV(AT_SECURE, (has_setuid || has_setgid) ? 1 : 0);
    AUXV(AT_RANDOM, sp);
    AUXV(AT_NULL, 0);

    uint64 aux_bytes = (uint64)index * sizeof(uint64);
    uint64 argv_bytes = (argc + 1) * sizeof(uint64);
    uint64 env_bytes = (envc + 1) * sizeof(uint64);

    // Keep stack 16-byte aligned before laying out pointer tables
    sp -= sp % 16;

    // Place auxv (highest among the tables)
    sp -= aux_bytes;
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + aux_bytes) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)aux, aux_bytes) < 0) goto bad;

    // Place envp[] just below auxv
    sp -= env_bytes;
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + env_bytes) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)estack, env_bytes) < 0) goto bad;
    uint64 envp_ptr = sp;

    // Place argv[] below envp[]
    sp -= argv_bytes;
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + argv_bytes) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)ustack, argv_bytes) < 0) goto bad;
    uint64 argv_ptr = sp;

    // Finally place argc at the bottom
    sp -= sizeof(uint64);
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + sizeof(uint64)) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)&argc, sizeof(uint64)) < 0) goto bad;

    // Set registers to conventional values (argv/envp pointers)
    p->trapframe->a1 = argv_ptr;
    p->trapframe->a2 = envp_ptr;

    // Save program name for debugging.
    for (last = s = path; *s; s++)
        if (*s == '/') last = s + 1;
    safestrcpy(p->name, last, sizeof(p->name));
    p->is_shell = proc_name_is_shell(last);
    p->is_hackbench = (strcmp(last, "hackbench") == 0);
    p->is_cyclictest = (strcmp(last, "cyclictest") == 0);

    // 获取进程锁
    acquire(&p->lock);

    // 处理setuid/setgid
    if (has_setuid) {
        p->euid = file_uid;
        p->suid = file_uid;
    }
    if (has_setgid) {
        p->egid = file_gid;
        p->sgid = file_gid;
    }

    // Commit to the user image.
    oldpagetable = p->pagetable;
    uint64 old_interp_start = p->interp_start, old_interp_end = p->interp_end;
    p->pagetable = pagetable;
#ifdef RISCV
    /* v21.14 non-KPTI: traps no longer reload satp, so exec must install the
     * new image's page table here.  It maps the kernel; the old table is
     * released below only after this switch. */
    w_satp(MAKE_SATP(p->pagetable));
    /* v2269: QEMU flushes its TLB on satp writes; the old full sfence
     * here cost ~28 us per exec.  proc_use_pagetable() already relies on
     * this implicit flush for every context switch. */
#elif defined(LOONGARCH)
    /* v21.15 non-KPTI (LA): trap return no longer writes PGDL, so exec must
     * install the new image's page table here (DMW maps the kernel). */
    /* v2203: allocate the new ASID while the old one is still marked used
     * (so it cannot alias), switch PGDL/ASID, invalidate once, then release
     * the old id.  This removes two redundant full invtlb flushes per exec. */
    uint64 old_asid = p->asid;
    p->asid = proc_alloc_asid();
    w_csr_pgdl(VIRT2PHY((uint64)p->pagetable));
    w_csr_asid((uint32)p->asid);
    if (!was_shared) {
        if (old_asid >= 1 && old_asid < 1024) invtlb_asid((uint32)old_asid);
        else asm volatile("invtlb 0x0,$zero,$zero");
        proc_drop_asid(old_asid);
    }
#endif
    p->sz = sz;
    p->heap_start = sz;                     // Process size only includes program segments, not stack
    p->interp_start = has_interp ? interp_base : 0;
    p->interp_end = has_interp ? interp_end : 0;
    p->trapframe->epc = has_interp ? interp_entry : elf_entry;  // dynamic ELF starts in interpreter
    p->trapframe->sp = sp;          // initial stack pointer
    set_exec_path(path);  // for /proc/self/exe

    release(&p->lock);

    /*
     * exec-time mm unshare.  A CLONE_VM child (musl posix_spawn/vfork)
     * shares the parent's page table; the old table belongs to the peer,
     * not to this process.  Freeing it here freed the parent's page table
     * and made its wait4/userret run on a stale satp (silent trap loop,
     * the access02 hang).  Only free the old table when it was private.
     */
    /*
     * SysV shm: execve() replaces the address space, so every attachment of
     * the old mm is gone (Linux exit_mmap() -> shm_close()).  Unmap the shm
     * pages from the old table before it is freed, then drop the refs.
     * A CLONE_VM peer owns the old table; there the child has no shm refs.
     */
    {
        struct proc *vo = proc_vma_owner(p);
        if (vo == p) {
            if (!was_shared) {
                for (int vi = 0; vi < p->vma_n; vi++) {
                    struct vma *v = &p->vmas[vi];
                    if (v->valid && v->shm != 0)
                        vmaunmap(oldpagetable, v->addr, v->length, v);
                }
            }
            sysvshm_release_proc(p);
        }
    }
    if (!was_shared) {
        if (old_interp_end > old_interp_start)
            uvmunmap(oldpagetable, old_interp_start,
                     (old_interp_end - old_interp_start + PGSIZE - 1) / PGSIZE, 1);
        proc_freepagetable(oldpagetable, oldsz);
    }
    /* The new image is private now: reset the CLONE_VM/VMA/TID state. */
    p->pt_shared = 0;
    p->tg_shared = 0;
    p->leader = p;
    p->vma_n = 0;
    p->vma_lo = 0;
    p->vma_free_addr = 0;
    p->vma_free_len = 0;
    p->vma_holes = 0;
    p->vma_hint = -1;
    p->vma_hint2 = -1;
    p->vma_min = 0;
    p->vma_max = 0;
    p->clear_child_tid = 0;
    p->robust_list_head = 0;
    p->did_exec = 1;
    /* CLONE_VFORK: the parent may return to user space now that the
     * child has a private address space (Linux wait_for_vfork_done). */
    acquire(&wait_lock);
    p->vfork_done = 1;
    wakeup(p);
    release(&wait_lock);
    /* A freshly exec'd program (notably the cyclictest main process) needs
     * one scheduling turn to set SCHED_FIFO before 400 hackbench tasks can
     * bury it; fork() children (the hackbench workers) deliberately do not
     * get this boost, otherwise the fork loop starves its own parent. */
    sig_reset_on_exec(p);
    fp_reset(p);
    proc_fresh_set(p, 1);
    /* PTRACE_TRACEME: report a SIGTRAP stop after a successful exec,
     * before the new image gets to run (Linux post-exec ptrace stop). */
    if (p->ptraced)
        proc_ptrace_stop(p, SIGTRAP);
    return 0;  // this ends up in a0, the first argument to main(argc, argv)

bad:
    // printf("VF2DBG: execve failed for %s\n", path);
    /*
     * A failed exec used to return here without putting the inode named by
     * namei() (or freeing the partially built page table).  The lmbench
     * /tmp/hello text-file fallback fails exec thousands of times and leaked
     * one NINODE slot each, eventually exhausting the table in lmbench-musl.
     * ip is set to 0 after the success-path put, so this guard is safe.
     */
    if (pagetable) proc_freepagetable(pagetable, sz);
    if (ip) ip->i_op->unlock(ip);
    return ret;
}
#endif

#ifdef LOONGARCH
// For loognarch
uint64 user_push(pagetable_t pt, uint64 *ustack, char *str, uint64 sp) {
    uint64 argc = ++ustack[0];
    if (argc > MAXARG + 1) {
        return -1;
    }
    sp -= strlen(str) + 1;
    sp -= sp % 16;  // riscv sp must be 16-byte aligned

    if (copyout(pt, sp, str, strlen(str) + 1) < 0) {
        printf("copyout failed\n");
        return -1;
    }
    ustack[argc] = sp;

    ustack[argc + 1] = 0;
    return sp;
}

void alloc_aux(uint64 *aux, uint64 atid, uint64 value) {
    // printf("aux[%d] = %p\n",atid,value);
    uint64 argc = aux[0];
    aux[argc * 2 + 1] = atid;
    aux[argc * 2 + 2] = value;
    aux[argc * 2 + 3] = 0;
    aux[argc * 2 + 4] = 0;
    aux[0]++;
}

uint64 loadaux(pagetable_t pagetable, uint64 sp, uint64 *aux) {
    int argc = aux[0];
    if (!argc) return sp;
    sp -= (2 * argc + 2) * sizeof(uint64);
    aux[0] = 0;
    if (copyout(pagetable, sp, (char *)(aux + 1), (2 * argc + 2) * sizeof(uint64)) < 0) {
        return -1;
    }
    return sp;
}

enum redir {
    REDIR_OUT,
    REDIR_APPEND,
};

int execve(char *path, char **argv, char **envp) {
    char *s, *last;
    int i, off, ret = -1;
    uint64 argc, envc, sz = 0, sp, ustack[MAXARG], estack[MAXENV], stackbase;
    struct elfhdr elf;
    struct inode *ip;
    struct proghdr ph;
    char interp_buf[MAXPATH] = {0};
    uint64 interp_off = 0, interp_len = 0;
    uint64 interp_base = 0, interp_entry = 0, interp_end = 0;
    int has_interp = 0;
    pagetable_t pagetable = 0, oldpagetable;
    struct proc *p = myproc();
    int was_shared = p->pt_shared;
    int has_setuid = 0, has_setgid = 0;
    uint file_uid = 0, file_gid = 0;
    struct sb_state sb;
    char *sb_path;
    char **sb_argv;
    int hdr_n;
#ifdef LOONGARCH
    struct la_mm *newmm = 0;
    struct la_mm *old_lamm = 0;
#endif

restart:
    /* v21.45: detect a "#!" script from the ELF header read below instead
     * of resolving the path with namei()+read() before the ELF check (see
     * the RISC-V branch). */
    has_setuid = has_setgid = 0;
    if ((ip = namei(path)) == 0) {
        int slash = -1;
        for (int si = 0; path[si]; si++)
            if (path[si] == '/') slash = si;
        if (slash > 0 && slash < MAXPATH) {
            char prefix[MAXPATH];
            memmove(prefix, path, slash);
            prefix[slash] = 0;
            if (vfs_ext_is_dir(prefix) == -ENOTDIR)
                return -ENOTDIR;
        }
        return -ENOENT;
    }
    /* Linux exec permission: at least one execute bit is required, even
     * for root (execve03's 0444 file expects EACCES).  The VFS inode's
     * i_mode field is not populated, so ask the filesystem by path. */
    if (ip->i_mode != 0) {
        if ((ip->i_mode & 0111) == 0) {
            ret = -EACCES;
            goto bad;
        }
    } else {
        struct kstat eks;
        if (vfs_ext_stat(path, &eks, 0) == 0 && (eks.st_mode & 0111) == 0) {
            ret = -EACCES;
            goto bad;
        }
    }
    ip->i_op->lock(ip);

    // 检查文件的setuid/setgid位
    if (ip->i_mode & S_ISUID) {
        has_setuid = 1;
        file_uid = ip->i_uid;
    }
    if (ip->i_mode & S_ISGID) {
        has_setgid = 1;
        file_gid = ip->i_gid;
    }

    hdr_n = ip->i_op->read(ip, 0, (uint64)&elf, 0, sizeof(elf));
    if (hdr_n != (int)sizeof(elf) || elf.magic != ELF_MAGIC) {
        if (hdr_n >= 2 && ((char *)&elf)[0] == '#' && ((char *)&elf)[1] == '!') {
            ip->i_op->unlock(ip);
            ip = 0;
            int sr = exec_shebang(path, argv, &sb, &sb_path, &sb_argv);
            if (sr < 0)
                return sr;
            if (sr > 0) {
                path = sb_path;
                argv = sb_argv;
                goto restart;
            }
        }
        ret = -ENOEXEC;  // 非 ELF（脚本）：让 shell 回退到解释执行
        goto bad;
    }
    if ((pagetable = proc_pagetable(p)) == 0) goto bad;

    /* ET_DYN (PIE) images are linked with their first LOAD at vaddr 0.
     * Mapping them at 0 leaves the NULL page readable/writable (LTP
     * getrandom01/fstat03 glibc silently succeed).  Match the RV branch. */
    uint64 load_bias = (elf.type == 3 /* ET_DYN */) ? 0x10000 : 0;
    uint64 first_load_vaddr = 0;
    uint64 start_vaddr = 0;
    int first_load_set = 0;
    int start_set = 0;
    /* v2315: allocate LA address-space metadata and a contiguous code block
     * for the largest aligned R-X prefix of a non-PIE image. */
    newmm = la_mm_alloc();
    if (newmm == 0) goto bad;
    {
        struct la_image *im = la_image_alloc();
        if (im == 0) goto bad;
        newmm->img = im;
#ifndef LA2K1000
        if (load_bias == 0) {
            uint64 img_end = 0;
            for (int pi = 0; pi < (int)elf.phnum; pi++) {
                struct proghdr pph;
                uint64 poff = elf.phoff + (uint64)pi * sizeof(pph);
                if (ip->i_op->read(ip, 0, (uint64)&pph, poff, sizeof(pph)) != sizeof(pph))
                    goto bad;
                if (pph.type != ELF_PROG_LOAD) continue;
                uint64 e = pph.vaddr + pph.memsz;
                if (e > img_end) img_end = e;
            }
            uint64 dheap_est = PGROUNDUP(img_end) & ~(LA_DBLOCK_SIZE - 1);
            for (int pi = 0; pi < (int)elf.phnum && im->code_n == 0; pi++) {
                struct proghdr pph;
                uint64 poff = elf.phoff + (uint64)pi * sizeof(pph);
                if (ip->i_op->read(ip, 0, (uint64)&pph, poff, sizeof(pph)) != sizeof(pph))
                    goto bad;
                if (pph.type != ELF_PROG_LOAD) continue;
                if (!(pph.flags & ELF_PROG_FLAG_EXEC) || (pph.flags & ELF_PROG_FLAG_WRITE)) continue;
                if (pph.filesz < 65536) continue;
                uint64 cur = pph.vaddr;
                uint64 end = pph.vaddr + pph.filesz;
                if (end > dheap_est) end = dheap_est;
                uint64 base = cur;
                while (im->code_n < LA_MAX_CODE_WIN) {
                    uint64 cs = 1048576;
                    while (cs >= 65536) {
                        if ((cur & (cs - 1)) == 0 && cur + cs <= end) break;
                        cs >>= 1;
                    }
                    if (cs < 65536) break;
                    uint64 mem = (uint64)kmalloc_nz(cs);
                    if (mem == 0) goto bad;
                    page_ref_set_block((void *)mem, (int)(cs / PGSIZE));
                    int wi = im->code_n;
                    im->code_size[wi] = cs;
                    im->code_mem[wi] = mem;
                    uint64 psz = cs / 2;
                    im->code_ps[wi] = (psz == 524288) ? 19 : (psz == 262144) ? 18 :
                                      (psz == 131072) ? 17 : (psz == 65536) ? 16 :
                                      (psz == 32768) ? 15 : 14;
                    im->code_elo0[wi] = PA2PTE(mem) | PTE_V | PTE_PLV | PTE_MAT | PTE_G;
                    im->code_elo1[wi] = PA2PTE(mem + psz) | PTE_V | PTE_PLV | PTE_MAT | PTE_G;
                    im->code_n++;
                    cur += cs;
                }
                if (im->code_n > 0) {
                    im->code_ok = 1;
                    im->code_va = base;
                    im->code_span = cur - base;
                }
            }
        }
#endif
    }
    for (i = 0, off = elf.phoff; i < elf.phnum; i++, off += sizeof(ph)) {
        if (ip->i_op->read(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph)) goto bad;
        if (ph.type == ELF_PROG_INTERP) {
            if (ph.filesz < MAXPATH) {
                interp_off = ph.off;
                interp_len = ph.filesz;
            }
            continue;
        }
        if (ph.type == ELF_PROG_LOAD) {
            uint64 seg_va = load_bias + ph.vaddr;
            if (!first_load_set || seg_va < first_load_vaddr) {
                first_load_vaddr = seg_va;
                first_load_set = 1;
            }
            if (ph.memsz < ph.filesz) goto bad;
            if (seg_va + ph.memsz < seg_va) goto bad;
            if (!start_set) {
                start_vaddr = seg_va;
                start_set = 1;
            }

            uint64 sz1;
            uint64 alloc_lo = PGROUNDDOWN(start_vaddr);
            uint64 alloc_hi = PGROUNDUP(seg_va + ph.memsz);
            struct la_image *cim = newmm->img;
            int code_window = cim && cim->code_ok && cim->code_n > 0 &&
                              cim->code_va == seg_va &&
                              cim->code_span <= ph.filesz;
            if (code_window) {
                uint64 win_end = seg_va;
#ifndef LA2K1000
                uint64 cperm = PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D;
                for (int wi = 0; wi < cim->code_n; wi++) {
                    uint64 wa = cim->code_va;
                    for (int wj = 0; wj < wi; wj++) wa += cim->code_size[wj];
                    uint64 wend = wa + cim->code_size[wi];
                    for (uint64 ca = wa; ca < wend; ca += PGSIZE) {
                        if (mappages(pagetable, ca, PGSIZE,
                                     cim->code_mem[wi] + (ca - wa), cperm) < 0)
                            goto bad;
                    }
                    win_end = wend;
                }
#endif
                if (win_end < alloc_hi) {
                    if ((sz1 = uvmalloc_nz(pagetable, win_end, alloc_hi,
                                           PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D)) == 0)
                        goto bad;
                    sz = sz1;
                } else {
                    sz = alloc_hi;
                }
            } else {
#ifdef LA2K1000
                if ((sz1 = uvmalloc_nz(pagetable, alloc_lo, alloc_hi,
                                       PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D | PTE_U)) == 0)
#else
                if ((sz1 = uvmalloc_nz(pagetable, alloc_lo, alloc_hi,
                                       PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D)) == 0)
#endif
                    goto bad;
                sz = sz1;
            }
            start_vaddr = alloc_hi;

            uint margin_size = 0;
            if ((seg_va % PGSIZE) != 0) margin_size = seg_va % PGSIZE;

            if (loadseg(pagetable, PGROUNDDOWN(seg_va), ip, PGROUNDDOWN(ph.off),
                        ph.filesz + margin_size) < 0)
                goto bad;
            exec_zero_range(pagetable, alloc_lo, PGROUNDDOWN(seg_va));
            exec_zero_range(pagetable, seg_va + ph.filesz, alloc_hi);
        }
    }

    /* 读取 PT_INTERP 指定的动态链接器路径。 */
    if (interp_len > 0) {
        if (ip->i_op->read(ip, 0, (uint64)interp_buf, interp_off, interp_len) !=
            (int)interp_len)
            goto bad;
        interp_buf[interp_len] = '\0';
    }

    ip->i_op->unlock(ip);
    ip = 0;

    /* 动态链接：加载解释器，并把入口切到解释器。 */
    if (interp_len > 0) {
        struct inode *lip = exec_open_interp(interp_buf);
        if (lip == 0) {
            printf("execve: interpreter not found: %s\n", interp_buf);
            ret = -ENOENT;
            goto bad;
        }
        lip->i_op->lock(lip);
        interp_base = 0x40000000;
        if (exec_load_interp(pagetable, lip, interp_base, &interp_entry, &interp_end) < 0) {
            lip->i_op->unlock(lip);
            ret = -ENOEXEC;
            goto bad;
        }
        lip->i_op->unlock(lip);
        has_interp = 1;
    }

    p = myproc();
    uint64 oldsz = p->sz;
    sz = PGROUNDUP(sz);
    newmm->dheap_va = sz & ~(LA_DBLOCK_SIZE - 1);
    if (newmm->img && newmm->img->code_ok) {
        uint64 c0 = newmm->img->code_va;
        uint64 c1 = c0 + newmm->img->code_span;
        uint64 h0 = newmm->dheap_va;
        uint64 h1 = h0 + LA_DBLOCK_SIZE;
        if (c0 < h1 && c1 > h0)
            newmm->img->code_ok = 0;
    }

    sp = USTACK_TOP;
    stackbase = USTACK;
    uint64 sz1;
#ifdef LA2K1000
    if ((sz1 = uvmalloc(pagetable, USTACK, USTACK + USTACK_PAGE * PGSIZE,
                        PTE_P | PTE_W | PTE_PLV | PTE_MAT | PTE_D | PTE_U)) == 0)
#else
#endif
    /* v21.43: lazy 1 MiB stack; mapped on the first touch (see vmatrylazytouch).
     * The guard page below USTACK stays unmapped. */

    // 预留8字节，与 RISC-V 分支保持一致，有助于最终 sp 对齐
    sp -= sizeof(uint64);

    // 推送环境变量字符串
    for (envc = 0; envp && envp[envc]; envc++) {
        if (envc >= MAXENV) goto bad;
        sp -= strlen(envp[envc]) + 1;
        sp -= sp % 16;
        if (sp < stackbase) goto bad;
        if (exec_stack_map(pagetable, sp, sp + strlen(envp[envc]) + 1) < 0) goto bad;
        if (copyout(pagetable, sp, envp[envc], strlen(envp[envc]) + 1) < 0) goto bad;
        estack[envc] = sp;
    }
    estack[envc] = 0;

    // 推送参数字符串
    for (argc = 0; argv[argc]; argc++) {
        if (argc >= MAXARG) goto bad;
        sp -= strlen(argv[argc]) + 1;
        sp -= sp % 16;
        if (sp < stackbase) goto bad;
        if (exec_stack_map(pagetable, sp, sp + strlen(argv[argc]) + 1) < 0) goto bad;
        if (copyout(pagetable, sp, argv[argc], strlen(argv[argc]) + 1) < 0) goto bad;
        ustack[argc] = sp;
    }
    ustack[argc] = 0;

    sp -= sp % 16;

    // 准备辅助向量，提供常见项并包含 AT_RANDOM 指向16字节缓冲
    uint64 aux[MAX_AT * 2];
    aux[0] = 0;
    aux[1] = 0;
    aux[2] = 0;  // 初始化
    alloc_aux(aux, AT_HWCAP, 0);
    alloc_aux(aux, AT_PAGESZ, PGSIZE);
    alloc_aux(aux, AT_PHDR, first_load_vaddr + elf.phoff);
    alloc_aux(aux, AT_PHENT, elf.phentsize);
    alloc_aux(aux, AT_PHNUM, elf.phnum);
    alloc_aux(aux, AT_BASE, has_interp ? interp_base : 0);
    alloc_aux(aux, AT_ENTRY, load_bias + elf.entry);
    alloc_aux(aux, AT_UID, p->uid);
    alloc_aux(aux, AT_EUID, has_setuid ? file_uid : p->euid);
    alloc_aux(aux, AT_GID, p->gid);
    alloc_aux(aux, AT_EGID, has_setgid ? file_gid : p->egid);
    alloc_aux(aux, AT_SECURE, (has_setuid || has_setgid) ? 1 : 0);
    // 为 AT_RANDOM 预留16字节
    {
        uint8 randbuf[16];
        // 简化：填零，不影响大多数程序（如需真随机可接入时钟）
        memset(randbuf, 0, sizeof(randbuf));
        sp -= sizeof(randbuf);
        if (sp < stackbase) goto bad;
        if (exec_stack_map(pagetable, sp, sp + sizeof(randbuf)) < 0) goto bad;
        if (copyout(pagetable, sp, (char *)randbuf, sizeof(randbuf)) < 0) goto bad;
        alloc_aux(aux, AT_RANDOM, sp);
    }
    // 标准终止项
    alloc_aux(aux, AT_NULL, 0);
    // 先保持 16 字节对齐，然后顺序布局为：auxv -> envp[] -> argv[] -> argc
    // 为保证最终 sp 仍保持 16 字节对齐，预先插入必要的 8 字节填充
    sp -= sp % 16;
    {
        int argc_aux = aux[0];
        uint64 aux_bytes = (uint64)(argc_aux * 2) * sizeof(uint64) + 2 * sizeof(uint64);
        uint64 env_bytes = (envc + 1) * sizeof(uint64);
        uint64 argv_bytes = (argc + 1) * sizeof(uint64);
        uint64 total_tables = aux_bytes + env_bytes + argv_bytes + sizeof(uint64);  // +argc
        if (((sp - total_tables) & 0xf) != 0) {
            sp -= sizeof(uint64);  // 插入 8 字节填充
        }
        // 放置 auxv
        sp -= aux_bytes;
        if (sp < stackbase) goto bad;
        if (exec_stack_map(pagetable, sp, sp + aux_bytes) < 0) goto bad;
        if (copyout(pagetable, sp, (char *)(aux + 1), aux_bytes) < 0) goto bad;
    }

    // 推送环境变量指针表（紧随 argv[] 的 NULL 之后，不再额外对齐以保证紧邻）
    sp -= (envc + 1) * sizeof(uint64);
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + (envc + 1) * sizeof(uint64)) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)estack, (envc + 1) * sizeof(uint64)) < 0) goto bad;
    uint64 envp_ptr = sp;

    // 推送参数指针
    sp -= (argc + 1) * sizeof(uint64);
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + (argc + 1) * sizeof(uint64)) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)ustack, (argc + 1) * sizeof(uint64)) < 0) goto bad;
    uint64 argv_ptr = sp;

    // 推送argc（栈最低地址处）：形成 [argc][argv[]][NULL][envp[]][NULL][auxv[]] 的顺序
    sp -= sizeof(uint64);
    if (sp < stackbase) goto bad;
    if (exec_stack_map(pagetable, sp, sp + sizeof(uint64)) < 0) goto bad;
    if (copyout(pagetable, sp, (char *)&argc, sizeof(uint64)) < 0) goto bad;

    uint64 final_sp = sp;


    // 保存程序名
    for (last = s = path; *s; s++)
        if (*s == '/') last = s + 1;
    safestrcpy(p->name, last, sizeof(p->name));
    p->is_shell = proc_name_is_shell(last);
    p->is_hackbench = (strcmp(last, "hackbench") == 0);
    p->is_cyclictest = (strcmp(last, "cyclictest") == 0);

    // 获取进程锁
    acquire(&p->lock);

    // 处理setuid/setgid
    if (has_setuid) {
        p->euid = file_uid;
        p->suid = file_uid;
    }
    if (has_setgid) {
        p->egid = file_gid;
        p->sgid = file_gid;
    }

    oldpagetable = p->pagetable;
    uint64 old_interp_start = p->interp_start, old_interp_end = p->interp_end;
    p->pagetable = pagetable;
#ifdef RISCV
    /* v21.14 non-KPTI: install the new image's table before the old one is
     * freed; traps no longer reload satp. */
    w_satp(MAKE_SATP(p->pagetable));
    /* v2269: QEMU flushes its TLB on satp writes; the old full sfence
     * here cost ~28 us per exec.  proc_use_pagetable() already relies on
     * this implicit flush for every context switch. */
#elif defined(LOONGARCH)
    /* v21.15 non-KPTI (LA): install the new image's table before the old one
     * is freed; traps no longer reload PGDL. */
    /* v2203: allocate the new ASID while the old one is still marked used
     * (so it cannot alias), switch PGDL/ASID, invalidate once, then release
     * the old id.  This removes two redundant full invtlb flushes per exec. */
    uint64 old_asid = p->asid;
    p->asid = proc_alloc_asid();
    w_csr_pgdl(VIRT2PHY((uint64)p->pagetable));
    w_csr_asid((uint32)p->asid);
    if (!was_shared) {
        if (old_asid >= 1 && old_asid < 1024) invtlb_asid((uint32)old_asid);
        else asm volatile("invtlb 0x0,$zero,$zero");
        proc_drop_asid(old_asid);
    }
    old_lamm = p->lamm;
    p->lamm = newmm;
    newmm = 0;
#endif
    p->sz = sz;
    p->heap_start = sz;
#ifdef LOONGARCH
    la_mm_sync(p);
#endif
    p->interp_start = has_interp ? interp_base : 0;
    p->interp_end = has_interp ? interp_end : 0;

    // 设置寄存器：动态 ELF 从解释器入口开始执行
    p->trapframe->era = has_interp ? interp_entry : (load_bias + elf.entry);
    p->trapframe->sp = final_sp;
    p->trapframe->a0 = argc;
    p->trapframe->a1 = argv_ptr;
    p->trapframe->a2 = envp_ptr;

    set_exec_path(path);

    release(&p->lock);

    /*
     * exec-time mm unshare.  A CLONE_VM child (musl posix_spawn/vfork)
     * shares the parent's page table; the old table belongs to the peer,
     * not to this process.  Freeing it here freed the parent's page table
     * and made its wait4/userret run on a stale satp (silent trap loop,
     * the access02 hang).  Only free the old table when it was private.
     */
    /*
     * SysV shm: execve() replaces the address space, so every attachment of
     * the old mm is gone (Linux exit_mmap() -> shm_close()).  Unmap the shm
     * pages from the old table before it is freed, then drop the refs.
     * A CLONE_VM peer owns the old table; there the child has no shm refs.
     */
    {
        struct proc *vo = proc_vma_owner(p);
        if (vo == p) {
            if (!was_shared) {
                for (int vi = 0; vi < p->vma_n; vi++) {
                    struct vma *v = &p->vmas[vi];
                    if (v->valid && v->shm != 0)
                        vmaunmap(oldpagetable, v->addr, v->length, v);
                }
            }
            sysvshm_release_proc(p);
        }
    }
    if (!was_shared) {
        if (old_interp_end > old_interp_start)
            uvmunmap(oldpagetable, old_interp_start,
                     (old_interp_end - old_interp_start + PGSIZE - 1) / PGSIZE, 1);
        proc_freepagetable(oldpagetable, oldsz);
    }
#ifdef LOONGARCH
    if (old_lamm) la_mm_put(old_lamm);
#endif
    /* The new image is private now: reset the CLONE_VM/VMA/TID state. */
    p->pt_shared = 0;
    p->tg_shared = 0;
    p->leader = p;
    p->vma_n = 0;
    p->vma_lo = 0;
    p->vma_free_addr = 0;
    p->vma_free_len = 0;
    p->vma_holes = 0;
    p->vma_hint = -1;
    p->vma_hint2 = -1;
    p->vma_min = 0;
    p->vma_max = 0;
    p->clear_child_tid = 0;
    p->robust_list_head = 0;
    p->did_exec = 1;
    /* CLONE_VFORK: the parent may return to user space now that the
     * child has a private address space (Linux wait_for_vfork_done). */
    acquire(&wait_lock);
    p->vfork_done = 1;
    wakeup(p);
    release(&wait_lock);
    /* A freshly exec'd program (notably the cyclictest main process) needs
     * one scheduling turn to set SCHED_FIFO before 400 hackbench tasks can
     * bury it; fork() children (the hackbench workers) deliberately do not
     * get this boost, otherwise the fork loop starves its own parent. */
    sig_reset_on_exec(p);
    fp_reset(p);
    proc_fresh_set(p, 1);
    /* PTRACE_TRACEME: report a SIGTRAP stop after a successful exec,
     * before the new image gets to run (Linux post-exec ptrace stop). */
    if (p->ptraced)
        proc_ptrace_stop(p, SIGTRAP);
    return 0;

bad:
    if (ret != -ENOEXEC)
        printf("execve: Failed for path %s ret=%d\n", path, ret);
#ifdef LOONGARCH
    if (newmm) la_mm_put(newmm);
#endif
    if (pagetable) proc_freepagetable(pagetable, sz);
    if (ip) ip->i_op->unlock(ip);
    return ret;
}

#endif

// Load a program segment into pagetable at virtual address va.
// va must be page-aligned
// and the pages from va to va+sz must already be mapped.
// Returns 0 on success, -1 on failure.
static int loadseg_buf(pagetable_t pagetable, uint64 va, struct inode *ip,
                       uint offset, uint sz, char *kbuf, uint bufsz) {
    uint i, done;
    uint n, chunk, intra;
    uint64 pa, cur;

    for (i = 0; i < sz; i += n) {
        n = sz - i;
        if (n > bufsz)
            n = bufsz;
        if (ip->i_op->read(ip, 0, (uint64)kbuf, offset + i, n) != (int)n)
            return -1;
        for (done = 0; done < n; ) {
            cur = va + i + done;
            pa = walkaddr(pagetable, PGROUNDDOWN(cur));
            if (pa == 0) panic("loadseg: address should exist");
            intra = (uint)(cur & (PGSIZE - 1));
            chunk = PGSIZE - intra;
            if (chunk > n - done)
                chunk = n - done;
            memmove((void *)(pa + intra), kbuf + done, chunk);
            done += chunk;
        }
    }
    return 0;
}

/* Reusable 64 KiB exec bounce buffer.  It is only used when the try-lock
 * succeeds; a concurrent exec falls back to a private allocation, so the
 * buffer never needs to be held across a sleep or a spinlock. */
static char exec_bounce[64 * 1024] __attribute__((aligned(PGSIZE)));
static volatile int exec_bounce_busy;

static int loadseg(pagetable_t pagetable, uint64 va, struct inode *ip, uint offset, uint sz) {
    /*
     * Read the segment in 64 KiB chunks instead of one read() per 4 KiB
     * page.  Every i_op->read() of an ext4 inode currently opens the file
     * by name (path walk + inode ref), so a 1 MiB static binary paid ~250
     * open/close cycles during execve().  A 64 KiB bounce buffer cuts that
     * by 16x; the per-page copy into the already-mapped user pages is a
     * plain memmove.  Fall back to one page when the bigger allocation is
     * not available, then to failure (the caller reports ENOMEM).
     *
     * The buffer is fully overwritten by i_op->read() before it is copied
     * out, so use non-zeroing memory (kmalloc zeroed 64 KiB on every
     * segment) and reuse one static buffer when it is free.
     */
    char *kbuf;
    uint bufsz = 64 * 1024;
    int r;
    int from_static = 0;

    if (sz == 0)
        return 0;
    if (__sync_lock_test_and_set(&exec_bounce_busy, 1) == 0) {
        kbuf = exec_bounce;
        from_static = 1;
    } else {
        kbuf = kmalloc_nz(bufsz);
        if (kbuf == 0) {
            bufsz = PGSIZE;
            kbuf = kmalloc_nz(bufsz);
            if (kbuf == 0)
                return -1;
        }
    }
    r = loadseg_buf(pagetable, va, ip, offset, sz, kbuf, bufsz);
    if (from_static)
        __sync_lock_release(&exec_bounce_busy);
    else
        kfree(kbuf);
    return r;
}
