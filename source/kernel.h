/*
 * kernel.h - EUNWOO-OS DS miniature kernel (Fuzix / xv6 inspired)
 *
 * EUNWOO-OS DS is NOT a port of upstream FUZIX (EtchedPixels/FUZIX) or xv6.
 * It is a 100% custom, no-MMU C micro-kernel written for the 67 MHz
 * ARM946E-S inside the Nintendo DSi, which borrows the classic
 * Fuzix / xv6 ideas and models them visibly:
 *
 *   - proc[] process table + cooperative round-robin scheduler
 *     (pid, ppid, state UNUSED/RUNNING/RUNNABLE/SLEEPING, ticks, mem_bytes)
 *   - numbered syscall ABI (SYS_OPEN, SYS_READ, SYS_WRITE, ... SYS_BEEP)
 *     with live per-syscall counters in /proc/syscalls + strace ring
 *   - inode table (mode bits, nlink link count, ino) + fd table + pipes
 *   - ramfs (48 KB kernel heap), dynamic procfs, devfs
 *     (/dev/null, /dev/random, /dev/speaker -> DS PSG buzzer)
 *   - best-effort libfat bridge for /sd (hardware lives in main.c)
 *
 * No DS hardware register is touched here, so the host preview tool
 * compiles and tests the exact same code that ships in the .nds ROM.
 */
#ifndef EUNWOO_KERNEL_H
#define EUNWOO_KERNEL_H

#include <stdint.h>

#define OS_NAME           "EUNWOO-OS"
#define OS_FULL_NAME      "EUNWOO-OS DS"
#define OS_VERSION_STR    "1.0.0"
#define OS_RELEASE        "1.0.0-eunwoo"
#define OS_MACHINE        "armv5te"
#define OS_ARCH_TEXT      "ARM946E-S @ 67MHz"
#define OS_USER_NAME      "eunwoo"
#define OS_HOST_NAME      "dsi"
#define OS_SHELL_PATH     "/bin/ewsh"
#define OS_HOME_DIR       "/home/eunwoo"

#define VFS_MAX_NODES     128
#define VFS_HEAP_SIZE     (48 * 1024)
#define VFS_NAME_LEN      22
#define VFS_PATH_LEN      128
#define PROC_MAX          12
#define BEEP_MAX          8
#define KFD_MAX           32
#define KPIPE_MAX         8
#define KPIPE_SIZE        2048
#define STRACE_MAX        32

/* node kinds */
#define VK_DIR   1
#define VK_FILE  2
#define VK_DEV   3

/* special (virtual) node behaviour */
#define SP_NONE       0
#define SP_CPUINFO    1
#define SP_MEMINFO    2
#define SP_UPTIME     3
#define SP_VERSION    4
#define SP_TASKS      5
#define SP_SYSCALLS   6
#define SP_INODES     7
#define SP_DEVNULL    8
#define SP_DEVRANDOM  9
#define SP_DEVSPEAKER 10

/* permission bits (unix style) */
#define P_IRUSR 0400
#define P_IWUSR 0200
#define P_IXUSR 0100
#define P_IRGRP 0040
#define P_IWGRP 0020
#define P_IXGRP 0010
#define P_IROTH 0004
#define P_IWOTH 0002
#define P_IXOTH 0001
#define P_MODE_FILE  0644
#define P_MODE_EXEC  0755
#define P_MODE_DIR   0755
#define P_MODE_DEV   0666

/* proc states (xv6-like, without time slicing) */
#define PROC_UNUSED   0
#define PROC_RUNNING  1
#define PROC_RUNNABLE 2
#define PROC_SLEEPING 3

/* open() flags */
#define O_RDONLY 0x00
#define O_WRONLY 0x01
#define O_RDWR   0x02
#define O_CREAT  0x10
#define O_TRUNC  0x20
#define O_APPEND 0x40

/* fd kinds */
#define FD_NONE   0
#define FD_INODE  1
#define FD_SD     2
#define FD_PIPE_R 3
#define FD_PIPE_W 4

/* numbered syscalls (the ABI table) */
enum SyscallNo {
    SYS_OPEN = 1,
    SYS_READ,
    SYS_WRITE,
    SYS_CLOSE,
    SYS_STAT,
    SYS_MKDIR,
    SYS_UNLINK,
    SYS_PIPE,
    SYS_CHDIR,
    SYS_GETPID,
    SYS_PS,
    SYS_SLEEP,
    SYS_BEEP,
    SYS_GETTIME,
    SYS_RENAME,
    SYS_LIST,
    SYS_COUNT_
};
#define SYSCALL_MAX 24

struct Vnode;
typedef void (*VfsListCb)(void *ud, const char *name, struct Vnode *node, int is_dir, int is_exec, int size);

typedef struct SysRegs {
    uintptr_t a0, a1, a2, a3;
} SysRegs;

/* VfsListCb forward-declared above (struct Vnode) */

typedef struct Vnode {
    uint8_t  used;
    uint8_t  kind;       /* VK_DIR / VK_FILE / VK_DEV */
    uint8_t  special;    /* SP_* virtual handler (0 = plain) */
    uint16_t perm;       /* unix mode bits */
    int      parent;     /* node index or -1 */
    int      child;      /* first child index or -1 */
    int      sibling;    /* next sibling index or -1 */
    int      size;       /* content bytes (dirs: 32 * (children + 1)) */
    int      cap;        /* bytes allocated in heap */
    int      data;       /* heap offset of content or -1 */
    uint32_t mtime;      /* kernel uptime ms when last modified */
    char     name[VFS_NAME_LEN];
} Vnode;

typedef struct Proc {
    uint8_t  used;
    uint8_t  state;      /* PROC_* */
    uint8_t  prio;
    uint16_t pid;
    uint16_t ppid;
    uint32_t mem_bytes;
    uint32_t ticks;      /* CPU time in 60 Hz ticks */
    uint32_t loops;
    char     name[12];
    char     desc[24];
} Proc;

typedef struct BeepReq {
    uint16_t freq;
    uint16_t ms;
    uint8_t  vol;
    uint8_t  duty;       /* 0=12% 1=25% 2=50% 3=75% */
} BeepReq;

typedef struct KStat {
    uint32_t ino;
    uint16_t mode;
    uint16_t nlink;
    uint32_t size;
    uint32_t mtime;
    uint8_t  is_dir;
    uint8_t  is_exec;
    uint8_t  is_dev;
    uint8_t  pad;
} KStat;

typedef struct KFile {
    uint8_t  used;
    uint8_t  kind;       /* FD_* */
    uint8_t  flags;
    uint8_t  wrote;      /* for SD append state */
    int      inode;      /* ramfs node index */
    int      offset;
    int      pipe_id;
    char     path[VFS_PATH_LEN];
} KFile;

typedef struct KPipe {
    uint8_t used;
    uint16_t len;
    uint16_t rpos;
    uint8_t readers, writers;
    char buf[KPIPE_SIZE];
} KPipe;

typedef struct SysTrace {
    uint16_t nr;
    uint16_t pid;
    int32_t  ret;
} SysTrace;

/* SD card bridge (main.c implements it with libfat; host tests fake it) */
typedef void (*SdListCb)(void *ud, const char *name, int is_dir, int size);
typedef struct SdOps {
    int mounted;
    void *ud;
    int (*read_file)(void *ud, const char *path, char *buf, int max);
    int (*write_file)(void *ud, const char *path, const char *data, int len, int append);
    int (*remove_file)(void *ud, const char *path);
    int (*mkdir_dir)(void *ud, const char *path);
    int (*list_dir)(void *ud, const char *path, SdListCb cb, void *cbud);
} SdOps;

typedef struct Kernel {
    Vnode nodes[VFS_MAX_NODES];
    uint8_t heap[VFS_HEAP_SIZE];
    int heap_head;
    int heap_used;

    /* proc[] table + cooperative scheduler */
    Proc procs[PROC_MAX];
    int proc_next_pid;
    int current_pid;
    int sched_cursor;
    int run_idx;

    /* numbered syscall layer */
    uint32_t sc_calls[SYSCALL_MAX];
    uint32_t sc_errors[SYSCALL_MAX];
    uint32_t sc_total;
    int strace_on;
    SysTrace trace[STRACE_MAX];
    int trace_head, trace_count;

    /* fd layer + pipes */
    KFile fds[KFD_MAX];
    KPipe pipes[KPIPE_MAX];
    int pipe_seq;

    /* cwd (process 4 = ewsh) */
    char cwd[VFS_PATH_LEN];

    BeepReq beeps[BEEP_MAX];
    int beep_head, beep_count;

    uint32_t jiffies;        /* 60 Hz scheduler ticks */
    uint32_t uptime_ms;      /* derived: jiffies * 1000 / 60 */
    uint32_t rng_state;
    int gold_mode;           /* 420 easter egg: gold terminal theme */

    SdOps sd;

    void (*idle_hook)(void *ud, int ms);
    void *idle_ud;
} Kernel;

/* ---------------------------------------------------------------- core */
void kernel_init(Kernel *k);
void kernel_tick(Kernel *k, int frames);
void kernel_sleep_ms(Kernel *k, int ms);
void kernel_set_idle_hook(Kernel *k, void (*fn)(void *ud, int ms), void *ud);
uint32_t kernel_uptime_s(Kernel *k);

int  kernel_beep(Kernel *k, int freq, int ms);
int  kernel_beep_note(Kernel *k, const char *note, int ms);
int  kernel_pop_beep(Kernel *k, BeepReq *out);

int  kernel_mem_heap_free(const Kernel *k);
int  kernel_mem_free_kb(const Kernel *k);
int  kernel_proc_count(const Kernel *k);
Proc *kernel_proc_by_pid(Kernel *k, int pid);
Proc *kernel_proc_find(Kernel *k, const char *name);
void kernel_proc_work(Kernel *k, int pid, int ticks);
const char *kernel_proc_state_name(int state);

/* numbered syscall entry: returns >= 0 or negative -errno */
int  kernel_syscall(Kernel *k, int nr, SysRegs *r);
const char *kernel_syscall_name(int nr);
int  kernel_syscall_count_for(int nr);

/* friendly C wrappers that go through the syscall dispatcher */
int  ksys_open(Kernel *k, const char *path, int flags);
int  ksys_read(Kernel *k, int fd, char *buf, int len);
int  ksys_write(Kernel *k, int fd, const char *buf, int len);
int  ksys_close(Kernel *k, int fd);
int  ksys_stat(Kernel *k, const char *path, KStat *st);
int  ksys_mkdir(Kernel *k, const char *path, int parents);
int  ksys_unlink(Kernel *k, const char *path, int recursive);
int  ksys_pipe(Kernel *k, int fds[2]);
int  ksys_chdir(Kernel *k, const char *path);
int  ksys_getpid(Kernel *k);
int  ksys_ps(Kernel *k, char *buf, int cap);
int  ksys_sleep(Kernel *k, int ms);
int  ksys_beep(Kernel *k, int freq, int ms);
int  ksys_gettime(Kernel *k);
int  ksys_rename(Kernel *k, const char *src, const char *dst);
int  ksys_list(Kernel *k, const char *path, VfsListCb cb, void *ud);

/* ----------------------------------------------------------------- VFS */
void vfs_mode_str(const Vnode *n, char *out11);
const char *vfs_basename(const char *path);
int  vfs_is_sd(const char *path);
int  vfs_norm(const char *cwd, const char *arg, char *out, int cap);
int  vfs_lookup(Kernel *k, const char *path);
Vnode *vfs_node(Kernel *k, int idx);
int  vfs_node_path(Kernel *k, int idx, char *out, int cap);
int  vfs_mkdir(Kernel *k, const char *path, int parents);
int  vfs_touch(Kernel *k, const char *path);
int  vfs_write(Kernel *k, const char *path, const char *data, int len, int append);
int  vfs_read(Kernel *k, const char *path, char *buf, int cap);
int  vfs_unlink(Kernel *k, const char *path, int recursive);
int  vfs_copy(Kernel *k, const char *src, const char *dst);
int  vfs_rename(Kernel *k, const char *src, const char *dst);
int  vfs_is_dir(Kernel *k, const char *path);
int  vfs_is_exec(Kernel *k, const char *path);
int  vfs_list(Kernel *k, const char *path, VfsListCb cb, void *ud);
int  vfs_node_nlink(Kernel *k, int idx);

/* dynamic /proc + /dev virtual content */
int  kernel_proc_read(Kernel *k, int special, char *buf, int cap);
int  kernel_dev_write(Kernel *k, int special, const char *data, int len);

#endif /* EUNWOO_KERNEL_H */
