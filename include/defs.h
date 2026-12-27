#ifndef _DEFS_H
#define _DEFS_H

struct buf;
struct context;
struct trapframe;
struct trapfast_ret { uint64 tf; uint64 next; };
struct file;
struct inode;
struct pipe;
struct proc;
uint64 proc_alloc_asid(void);
int rt_throttle_compute(void);
void proc_free_asid(uint64 a);
void proc_drop_asid(uint64 a);
struct spinlock;
struct sleeplock;
struct stat;
struct superblock;
struct vma;

// bio.c
void binit(void);
struct buf *bread(uint, uint);
void brelse(struct buf *);
void bwrite(struct buf *);
void bpin(struct buf *);
void bunpin(struct buf *);

// console.c
void consoleinit(void);
void consoleintr(int);
void consputc(int);
void console_flush(struct proc*);

// exec.c
int exec(char *, char **);

// file.c
struct file *filealloc(void);
void fileclose(struct file *);
struct file *filedup(struct file *);
int filevalid(struct file *f);
void fileinit(void);
void file_rename_update_paths(const char *oldp, const char *newp);
int fileread(struct file *, uint64, int n);
const char *synthetic_file_content(const char *path);
int proc_pid_stat_path(const char *path);
int filestat(struct file *, uint64 addr);
int filewrite(struct file *, uint64, int n);

// fs.c
void fsinit(int);
void futex_init(void);
void sysvsem_init(void);
void keyring_init(void);
void fanotify_init(void);
char filewriteable(struct file *f);
int sysvsem_is_waiting(int pid);
int sysvsem_proc_text(char *b, int cap);
int sysvsem_sysctl_text(char *b, int cap);
void sysvsem_set_sysctl(int semmsl, int semmns, int semopm, int semmni);
void sysvsem_set_next_id(int id);
int sysvsem_get_next_id(void);
void sysvsem_undo_exit(int pid);
int dirlink(struct inode *, char *, uint);
struct inode *dirlookup(struct inode *, char *, uint *);
struct inode *ialloc(uint, short);
struct inode *idup(struct inode *);
void iinit();
void ilock(struct inode *);
void iput(struct inode *);
void iunlock(struct inode *);
void iunlockput(struct inode *);
void iupdate(struct inode *);
int namecmp(const char *, const char *);
struct inode *namei(char *);
struct inode *nameiparent(char *, char *);
int readi(struct inode *, int, uint64, uint, uint);
void stati(struct inode *, struct stat *);
int writei(struct inode *, int, uint64, uint, uint);
void itrunc(struct inode *);

// kalloc.c
void *kalloc(void);
int kalloc_batch(int n, void **out);
void kfree_phys_many(uint64 *pas, int n);
void *kalloc_nz(void);
uint64 uvmalloc_nz(pagetable_t, uint64, uint64, int);
void kfree(void *);
void kinit(void);
void sysvmsg_init(void);
int sysvmsg_proc_text(char *b, int cap);
int sysvmsg_sysctl_text(char *b, int cap);
void sysvmsg_set_mni(int n);
int sysvmsg_get_mni(void);
void sysvmsg_set_next_id(int id);
int sysvmsg_get_next_id(void);
void sysvshm_set_next_id(int id);
int sysvshm_get_next_id(void);
/* SysV shm lifetime: inherited attachment counts and address-space teardown. */
void sysvshm_fork(struct proc *child, struct proc *parent, int shared_vm);
void sysvshm_release_proc(struct proc *p);

// pipe.c
int pipealloc(struct file **, struct file **);
void pipeclose(struct pipe *, int);
int piperead(struct pipe *, uint64, int, int);
void sleep_direct(void *, struct spinlock *);
void wakeup_direct(struct proc *, void *);
int pipewrite(struct pipe *, uint64, int, int);

// printf.c
int printf(char *, ...) __attribute__((format(printf, 1, 2)));
void panic(char *) __attribute__((noreturn));
void trap_kernelvec_arm(void);
void printfinit(void);
void set_text_color(const char *color);
void reset_text_color(void);
int printf_color(const char *color, char *fmt, ...);
int printf_bold(char *fmt, ...);
int printf_highlight(const char *color, char *fmt, ...);
void backtrace(void);

// proc.c
void exit(int);
int fork(void);
int growproc(int);
void proc_mapstacks(pagetable_t);
pagetable_t proc_pagetable(struct proc *);
void proc_freepagetable(pagetable_t, uint64);
int kill(int);
void check_alarms(void);
void proc_alarm_set(struct proc *, int);
void uart_use_kernel_alias(void);
void sleepq_add(struct proc *);
void sleepq_del(struct proc *);
int killed(struct proc *);
void setkilled(struct proc *);
struct cpu *getmycpu(void);
/* myproc(): static inline in include/proc/proc.h */
void procinit(void);
void scheduler(void) __attribute__((noreturn));
void sched(void);
void sleep(void *, struct spinlock *);
void userinit(void);
int wait(uint64);
void wakeup(void *);
void poll_notify(void);
void poll_sleep_direct(struct proc *);
extern int pollwait_chan;
extern int pollwait_n;
void wakeup_one(struct proc *, void *);
void proc_set_runnable(struct proc *);        /* requires p->lock */
void proc_set_runnable_nolock(struct proc *); /* requires interrupts off */
void proc_set_running(struct proc *);
int sched_other_runnable(void);         /* requires p->lock */
void proc_not_runnable(struct proc *);        /* RUNNABLE -> ZOMBIE */
void proc_set_stopped(struct proc *);         /* -> STOPPED */
void proc_set_unused(struct proc *);          /* freeproc() */
void proc_rt_update(struct proc *);
void proc_fresh_set(struct proc *, int);
int proc_name_is_shell(const char *);
void yield(void);
int either_copyout(int user_dst, uint64 dst, void *src, uint64 len);
int either_copyin(void *dst, int user_src, uint64 src, uint64 len);
void procdump(void);
uint64 countprocs(void);

// swtch.S
void swtch(struct context *, struct context *);

// spinlock.c
void acquire(struct spinlock *);
int holding(struct spinlock *);
void initlock(struct spinlock *, char *);
void release(struct spinlock *);
void push_off(void);
void pop_off(void);

// sleeplock.c
void acquiresleep(struct sleeplock *);
void releasesleep(struct sleeplock *);
int holdingsleep(struct sleeplock *);
void initsleeplock(struct sleeplock *, char *);

// string.c
int memcmp(const void *, const void *, uint);
int mem_is_zero(const void *, uint64);
void *memmove(void *, const void *, uint);
void *memset(void *, int, uint);
int memcpy(void *, const void *, uint);
char *strcpy(char *, const char *);
int strlen(const char *);
size_t strnlen(const char *s, size_t count);
int strncmp(const char *, const char *, uint);
int strcmp(const char *, const char *);
char *strncpy(char *, const char *, int);
char *strchr(const char *, int);
int str_split(const char *, char, char *, char *);
char *strcat(char *dest, const char *src);
char *safestrcpy(char *dest, const char *src, int n);
int snprintf(char *str, size_t size, const char *fmt, ...);

// syscall.c
int argstr(int, char *, int);
int fetchstr(uint64, char *, int);
int fetchaddr(uint64, uint64 *);
void syscall(struct proc *p);

// sysfile.c
int argfd(int, int *, struct file **);
int fdalloc(struct file *);
int fdalloc2(struct file *, int);
int copyfd(struct file *, struct file *);

// trap.c
extern uint ticks;
void trapinit(void);
void trapinithart(void);
extern struct spinlock tickslock;
extern struct spinlock interrupt;
void usertrapret(struct proc *p);
struct trapfast_ret usertrap_fast(struct trapframe *tf);
struct trapfast_ret usertrap_fast_finish(struct trapframe *tf);
struct trapfast_ret usertrap_fast_post_slow(struct trapframe *tf);
uint64 get_clock(void);
uint64 get_virtio(void);
uint64 get_uart(void);

// uart.c
void uartinit(void);
void uartintr(void);
void uartputc(int);
void uartputc_sync(int);
int uartgetc(void);

// vm.c
extern pagetable_t kernel_pagetable;
void kvminit(void);
void kvminithart(void);
void kvmmap(pagetable_t, uint64, uint64, uint64, uint64);
int mappages(pagetable_t, uint64, uint64, uint64, uint64);
int mappages_try(pagetable_t, uint64, uint64, uint64, uint64);
int map_anon_batch(pagetable_t, uint64, int, int);
int map_anon_batch_alloc(pagetable_t, uint64, int, int);
void map_zero_window(pagetable_t, uint64, uint64, uint64);
pagetable_t uvmcreate(void);
void uvmfirst(pagetable_t, uchar *, uint);
uint64 uvmalloc(pagetable_t, uint64, uint64, int);
uint64 uvmdealloc(pagetable_t, uint64, uint64);
int uvmcopy(pagetable_t, pagetable_t, uint64);
void uvmfree(pagetable_t, uint64);
void uvmunmap(pagetable_t, uint64, uint64, int);
void uvmclear(pagetable_t, uint64);
pte_t *walk(pagetable_t, uint64, int);
uint64 walkaddr(pagetable_t, uint64);
int uva_shadowed(uint64, uint64);
int copyout(pagetable_t, uint64, char *, uint64);
int copyin_faulted(pagetable_t, char *, uint64, uint64);
int copyin_resident(pagetable_t, char *, uint64, uint);
int copyout_resident(pagetable_t, uint64, const char *, uint);
int user_all_zero_resident(pagetable_t, uint64, int);
void *uvm_quick_userptr_slow(pagetable_t, uint64, uint64, int);
int copyout_faulted(pagetable_t, uint64, char *, uint64);
int user_pin_range(pagetable_t, uint64, uint32, struct zc_seg *, int);
void zc_release_pages(struct zc_seg *, int);
int user_zc_check_replace(pagetable_t, uint64);
int user_zc_do_replace(pagetable_t, uint64, uint64);
int user_zc_check_replace_range(pagetable_t, uint64, uint64);
int user_zc_do_replace_range(pagetable_t, uint64, int, const uint64 *);
int user_copyout_check(pagetable_t, uint64, uint32);
int zeroout_faulted(pagetable_t, uint64, uint64);
int copyin(pagetable_t, char *, uint64, uint64);
int copyinstr(pagetable_t, char *, uint64, uint64);
uint64 kwalkaddr(uint64 va);
void pci_map(int bus, int dev, int func, void *pages);
int vmaunmap(pagetable_t, uint64, uint64, struct vma *);
void vma_note_mapped(struct vma *, uint64, uint64);
void vma_mapped_clamp(struct vma *);
void vma_cache_put(struct proc *, int);
int vma_cache_find(struct proc *, uint64);
uint64 uvm_hole_end(pagetable_t, uint64);
/*
 * a65: two-entry leaf-table cache for the hot user-copy paths.
 *
 * Keyed by (pagetable root, 2MB chunk base).  Entries hold pointers to the
 * level-0 page-table page (the 512-PTE page covering one 2MB chunk), not
 * PTEs, so PTE permission/COW/present changes are always observed.  The
 * only operation that can invalidate the pointer itself is freeing a
 * page-table page; all such frees go through freewalk(), which clears both
 * entries before kfree().  Single-hart configuration (cpuid() == 0), so no
 * cross-CPU invalidation is needed.
 */
struct uvm_pt_cache_entry {
    pagetable_t pg;
    uint64 base;
    pte_t *pt;
};
extern struct uvm_pt_cache_entry uvm_pt_cache[2];
pte_t *uvm_2m_pt_walk(pagetable_t, uint64);
#define UVM_CHUNK_MASK ((1UL << 21) - 1)
static inline __attribute__((always_inline)) pte_t *
uvm_2m_pt_cached(pagetable_t pagetable, uint64 va) {
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    struct uvm_pt_cache_entry *e = uvm_pt_cache;
    if (e[0].pg == pagetable && e[0].base == base)
        return e[0].pt;
    if (e[1].pg == pagetable && e[1].base == base)
        return e[1].pt;
    pte_t *pt = uvm_2m_pt_walk(pagetable, base);
    if (pt) {
        e[1] = e[0];
        e[0].pg = pagetable;
        e[0].base = base;
        e[0].pt = pt;
    }
    return pt;
}
/* a80: common aligned 4/8-byte user pointer resolution, inlined at hot
 * callers (pthread create/join/exit/sigprocmask paths call it ~6-8 times per
 * thread).  Unaligned, cross-page, larger and unusual cases fall back to the
 * original vm.c implementation. */
extern uint64 zero_page_phys;
extern uint64 gt_now_last;
void trap_uservec_arm(void);
void *kalloc_fault(void);
int sched_other_runnable(void);
static inline __attribute__((always_inline)) void *
uvm_quick_userptr(pagetable_t pagetable, uint64 va, uint64 len, int write) {
    if (len == 0 || len > PGSIZE || va >= MAXVA) return 0;
    uint64 end = va + len;
    if (end < va || end > MAXVA) return 0;
#ifdef RISCV
    /* uva_shadowed(va, len) for the reserved [KERNBASE, KDEV_TOP) window;
     * keep literals so this header stays independent of memlayout.h. */
#ifdef VF2
    if (va < 0xE0000000ULL && end > 0x80400000ULL) return 0;
#else
    if (va < 0xE0000000ULL && end > 0x80000000ULL) return 0;
#endif
#endif
    uint64 va0 = va & ~(uint64)(PGSIZE - 1);
    if (PGROUNDDOWN(end - 1) != va0) return 0;
    uint64 base = va & ~(uint64)UVM_CHUNK_MASK;
    pte_t *pt = uvm_2m_pt_cached(pagetable, base);
    if (!pt) return 0;
    pte_t pte = pt[(va & UVM_CHUNK_MASK) >> PGSHIFT];
    if (!(pte & PTE_V) || !(pte & PTE_U)) return 0;
    if (write) {
        if (!(pte & PTE_W) || (pte & PTE_COW)) return 0;
        if (zero_page_phys != 0 && ((PTE2PA(pte) & ~(uint64)4095) == zero_page_phys))
            return 0;
    }
    uint64 pa = PTE2PA(pte);
#ifdef LOONGARCH
    pa |= 0x9000000000000000ULL; /* DMWIN_MASK (memlayout.h) */
#endif
    return (void *)(pa + (va & (PGSIZE - 1)));
}
pte_t *uvm_2m_pt(pagetable_t, uint64);

// plic.c
void plicinit(void);
void plicinithart(void);
int plic_claim(void);
void plic_complete(int);

// virtio_disk.c
void virtio_disk_init(void);
void virtio_disk_rw(struct buf *, int);
void virtio_disk_intr(void);

// start.c
void start(unsigned long hartid);

// qsort.c
void qsort(void *, size_t, size_t, int (*)(const void *, const void *));

// buddy.c
void buddy_init(void);
void *buddy_kalloc(uint64 size);
void *buddy_kalloc_nz(uint64 size);
#ifdef LOONGARCH
struct la_mm; struct la_image; struct la_dblock; struct proc; struct exec_img;
void page_ref_set_block(void *base, int npages);
void page_ref_clear_block(void *base, int npages);
struct la_mm *la_mm_alloc(void);
void la_mm_put(struct la_mm *m);
struct la_mm *la_mm_fork(struct la_mm *old);
void la_mm_sync(struct proc *p);
int la_dblock_make_private(struct proc *p);
int la_dblock_ensure(struct proc *p, uint64 va);
void la_huge_touch_range(struct proc *p, uint64 va, uint64 len);
void la_mm_after_sz(struct proc *p);
void la_dblock_zero_range(struct proc *p, uint64 lo, uint64 hi);
void la_code_disable(struct proc *p);
void la_fork_heap_fixup(struct proc *p, struct proc *np);
struct la_image *la_image_alloc(void);
void la_image_put(struct la_image *img);
#endif
void *kmalloc_nz(uint64);
void buddy_kfree(void *ptr);
void buddy_kfree_many(void **ptrs, int n);
int buddy_alloc_pages(int n, void **out);
void buddy_free_leaf(void *ptr);
void buddy_free_leaf_many(void **ptrs, int n);
uint64 buddy_get_size(void *ptr);

// sysext4.c
uint64 sys_mount_ext4fs(void);
uint64 sys_iozstat(void);

// number of elements in fixed-size array
#define NELEM(x) (sizeof(x) / sizeof((x)[0]))

// trap.c
struct vma *findvma(struct proc *p, uint64 va);
int vmatrylazytouch(uint64 va);
void timer_arm(uint64 deadline);
void sleepq_add(struct proc *p);
void sleepq_del(struct proc *p);
int user_prefault(pagetable_t pagetable, uint64 va, uint64 len);

// add
int waitpid(int pid, uint64 wstatus_addr, int options);
int wait4(int pid, uint64 wstatus_addr, int options);
int waitid(int idtype, int id, uint64 infop, int options);
int clone(unsigned long flags, void *stack, uint64 ptid, unsigned long tls, uint64 ctid);

#define CLONE_VM 0x00000100
#define CLONE_FS 0x00000200
#define CLONE_FILES 0x00000400
#define CLONE_SIGHAND 0x00000800
#define CLONE_PIDFD 0x00001000
#define CLONE_PTRACE 0x00002000
#define CLONE_VFORK 0x00004000
#define CLONE_PARENT 0x00008000
#define CLONE_THREAD 0x00010000
#define CLONE_NEWNS 0x00020000
#define CLONE_SYSVSEM 0x00040000
#define CLONE_SETTLS 0x00080000
#define CLONE_PARENT_SETTID 0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED 0x00400000
#define CLONE_UNTRACED 0x00800000
#define CLONE_CHILD_SETTID 0x01000000
#define CLONE_NEWCGROUP 0x02000000
#define CLONE_NEWUTS 0x04000000
#define CLONE_NEWIPC 0x08000000
#define CLONE_NEWUSER 0x10000000
#define CLONE_NEWPID 0x20000000
#define CLONE_NEWNET 0x40000000
#define CLONE_IO 0x80000000

// waitpid options (Linux asm-generic)
#define WNOHANG 1
#define WUNTRACED 2
#define WCONTINUED 8
#define __WNOTHREAD 0x20000000
#define __WALL 0x40000000
#define __WCLONE 0x80000000
#define WEXITED 4
#define WSTOPPED 2
#define WCONTINUED 8
#define WNOWAIT 0x01000000
/* waitid idtype */
#define P_ALL 0
#define P_PID 1
#define P_PGID 2
extern struct spinlock wait_lock;
void proc_stop(struct proc *p, int sig);
void proc_ptrace_stop(struct proc *p, int sig);
void proc_wake_parent(struct proc *p);

uint64 getppid();

// LoongArch specific functions
#ifdef LOONGARCH
void virtio_probe(void);
void apic_init(void);
void extioi_init(void);
#endif

// VF2 / 2K1000 RAMDisk functions
#if defined(VF2) || defined(LA2K1000)
void ramdisk_init(void);
void ramdisk_rw(struct buf *b, int write);
#endif

extern uint64 zero_page_phys;
static inline int is_zero_page(uint64 pa) {
    return zero_page_phys != 0 && ((pa & ~(uint64)4095) == zero_page_phys);
}

#endif
void timer_arm(uint64);

int cow_break(pagetable_t, uint64);
void page_ref_inc(uint64);
void page_ref_inc_many(uint64 *, int);
void zero_page_init(void);
uint64 zero_page_pa(void);
int vma_zero_backed(struct vma *v);
int zero_page_unshare(pagetable_t pagetable, uint64 va);
int zero_page_break_writable(pagetable_t pagetable, uint64 va);
int zero_map_anon_read(pagetable_t pagetable, uint64 addr, uint64 len);
int ramfs_file_is_zero(struct file *f);
int page_ref_dec(uint64);
void page_ref_pin_file(uint64);
int ramfs_file_direct_pa(struct file *f, uint64 off, uint64 *pa_out);
int ramfs_try_map_file(struct proc *p, struct vma *v, uint64 va, int perm);
int page_ref_get(uint64);

/* kernel/syscall/sysmq.c: POSIX message queues */
void mq_release(void *q);
int mq_poll(void *q, short events);
int mq_sysctl_text(const char *path, char *buf, int cap);
int mq_sysctl_write(const char *path, const char *val);

void mq_exit_cleanup(int tgid);

int vma_ensure(struct proc *p, int need);

void fp_save(struct proc *);
void fp_restore(struct proc *);
void fp_copy_current(struct proc *);
void fp_reset(struct proc *);
void fp_enable_lazy(struct proc *);

extern volatile uint64 cur_satp, cur_pgdl, cur_asid;

void la_tlb_update_pair(uint64 pair, uint64 pte0, uint64 pte1);
void la_tlb_inv_va(uint64 va);
void la_tlb_reload_va(pagetable_t pt, uint64 va);

/* v2321: lazy ELF exec image helpers (kernel/proc/exec.c) */
struct exec_img *exec_img_alloc(void);
struct exec_img *exec_img_ref(struct exec_img *im);
void exec_img_put(struct exec_img *im);
int exec_img_touch(struct proc *p, uint64 va);
void exec_img_prepare_range(struct proc *p, uint64 va, uint64 len);
void exec_img_trim_range(struct proc *p, uint64 va, uint64 len);
