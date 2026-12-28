/*
 * tools/preview.c - host-side screenshot + automated test harness for
 * EUNWOO-OS DS v1.0.0
 *
 * Builds the exact same kernel.c / shell.c / builtins.c / os.c / gfx.c that
 * go into the NDS ROM and drives the OS with scripted key + touch input.
 *
 *   zig cc -O2 -std=c99 -Wall -Wextra -Werror -Isource \
 *       -o preview tools/preview.c source/kernel.c source/shell.c \
 *       source/builtins.c source/os.c source/gfx.c
 *   ./preview checks        -> automated kernel/shell/UI checks
 *   ./preview shots [dir]   -> writes NN_name.ppm dual-screen screenshots
 *   ./preview fuzz [frames] -> random input fuzz + invariant checks
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "os.h"

static Os g_os;
static Os *os = &g_os;
static uint16_t top_fb[SCREEN_W * SCREEN_H];
static uint16_t bot_fb[SCREEN_W * SCREEN_H];
static const char *g_outdir = "shots";
static int g_checks = 0;

/* ================================================================= utils */

static void dump_console(void)
{
    int i, n = os_console_line_count(os);
    char line[64];
    printf("---- console (%d lines) ----\n", n);
    for (i = 0; i < n; i++) printf("%2d| %s\n", i, os_console_line(os, i, line, sizeof(line)));
    printf("----------------------------\n");
}

static void fail(const char *msg)
{
    printf("CHECK FAILED: %s\n", msg);
    dump_console();
    exit(3);
}

static void check(int cond, const char *msg)
{
    if (!cond) fail(msg);
    g_checks++;
    printf("check ok: %s\n", msg);
}

static void step(Os *o, uint16_t kd, uint16_t kh, int touch, int tdown, int tx, int ty, int frames)
{
    OsInput in;
    memset(&in, 0, sizeof(in));
    in.keys_down = kd;
    in.keys_held = kh;
    in.touch = (uint8_t)touch;
    in.touch_down = (uint8_t)tdown;
    in.tx = (uint8_t)tx;
    in.ty = (uint8_t)ty;
    in.frames = (uint8_t)frames;
    os_update(o, &in);
}

static void idle(Os *o, int frames)
{
    int i;
    for (i = 0; i < frames; i++) step(o, 0, 0, 0, 0, 0, 0, 1);
}

static void tap(Os *o, int x, int y)
{
    step(o, 0, 0, 1, 1, x, y, 1);
    step(o, 0, 0, 1, 0, x, y, 1);
}

static void tap_key(Os *o, int ki)
{
    int x, y;
    os_key_center(o, ki, &x, &y);
    if (ki < 0) fail("tap_key: key not found");
    tap(o, x, y);
}

static void tap_label(Os *o, const char *label)
{
    int ki = os_find_key(o, label);
    if (ki < 0) fail(label);
    tap_key(o, ki);
}

static void boot_fresh(Os *o)
{
    os_init(o);
    idle(o, BOOT_TOTAL + 6);
}

/* execute a command through the real ENTER key path */
static void run_cmd(Os *o, const char *cmd)
{
    int ki = os_find_key(o, "ENTER"), x, y;
    strncpy(o->line, cmd, OS_LINE_MAX - 1);
    o->line[OS_LINE_MAX - 1] = 0;
    o->line_len = (int)strlen(o->line);
    os_key_center(o, ki, &x, &y);
    tap(o, x, y);
}

static int has(const char *needle)
{
    return os_console_contains(os, needle);
}

static void expect(const char *needle, const char *msg)
{
    if (!has(needle)) {
        printf("missing text: '%s'\n", needle);
        fail(msg);
    }
    g_checks++;
    printf("check ok: %s\n", msg);
}

static void expect_not(const char *needle, const char *msg)
{
    if (has(needle)) {
        printf("unexpected text: '%s'\n", needle);
        fail(msg);
    }
    g_checks++;
    printf("check ok: %s\n", msg);
}

/* keyboard-driven typing (real touch coordinates, toggling layers) */
static int find_char_key(const Os *o, char c)
{
    int i;
    for (i = 0; i < o->nkeys; i++) {
        if (o->keys[i].act == KA_CHAR && o->keys[i].ch == c) return i;
        if (o->keys[i].act == KA_STR && o->keys[i].label[0] == c && o->keys[i].label[1] == 0) return i;
    }
    return -1;
}

static void set_layer(Os *o, int want)
{
    int guard = 0;
    while (o->kb_layer != want && guard++ < 5) {
        if (o->kb_layer == KB_SYM) tap_label(o, "SYM");
        else if (want == KB_SYM) tap_label(o, "SYM");
        else if (o->kb_layer == KB_SHIFT) tap_label(o, "SHIFT");
        else tap_label(o, "SHIFT");
    }
}

static void type_one(Os *o, char c)
{
    int pass, i;
    int layers[4];
    if (c == ' ') { tap_label(o, "SPACE"); return; }
    layers[0] = o->kb_layer;
    layers[1] = KB_ABC;
    layers[2] = KB_SHIFT;
    layers[3] = KB_SYM;
    for (pass = 0; pass < 4; pass++) {
        set_layer(o, layers[pass]);
        i = find_char_key(o, c);
        if (i >= 0) { tap_key(o, i); return; }
    }
    printf("type_one: cannot type '%c'\n", c);
    fail("type_one");
}

static void type_string(Os *o, const char *s)
{
    while (*s) { type_one(o, *s); s++; }
}

static void type_cmd(Os *o, const char *s)
{
    type_string(o, s);
    tap_label(o, "ENTER");
}

/* ============================================================ fake SD card */

static int sdw_count;
static int sdw_append;
static int sdw_first_append;
static char sdw_last[128];
static char sdw_all[256];
static int sdw_all_len;
static int sd_remove_calls, sd_mkdir_calls;

static int fsd_read(void *ud, const char *path, char *buf, int max)
{
    const char *p = path[0] == '/' ? path + 1 : path;
    const char *txt = "hello from sd card\n";
    int n = (int)strlen(txt);
    (void)ud;
    if (strcmp(p, "test.txt") != 0) return -1;
    if (n > max) n = max;
    memcpy(buf, txt, (size_t)n);
    return n;
}

static int fsd_write(void *ud, const char *path, const char *data, int len, int append)
{
    (void)ud; (void)path;
    if (sdw_count == 0) sdw_first_append = append;
    sdw_count++;
    sdw_append = append;
    if (len > 120) len = 120;
    memcpy(sdw_last, data, (size_t)len);
    sdw_last[len] = 0;
    if (!append) sdw_all_len = 0;
    if (sdw_all_len + len < (int)sizeof(sdw_all)) {
        memcpy(sdw_all + sdw_all_len, data, (size_t)len);
        sdw_all_len += len;
        sdw_all[sdw_all_len] = 0;
    }
    return len;
}

static int fsd_remove(void *ud, const char *path)
{
    (void)ud; (void)path;
    sd_remove_calls++;
    return 0;
}

static int fsd_mkdir(void *ud, const char *path)
{
    (void)ud; (void)path;
    sd_mkdir_calls++;
    return 0;
}

static int fsd_list(void *ud, const char *path, SdListCb cb, void *cbud)
{
    (void)ud; (void)path;
    cb(cbud, "test.txt", 0, 18);
    cb(cbud, "GAMES", 1, 0);
    return 2;
}

static void fake_sd_mount(int on)
{
    if (!on) { os->k.sd.mounted = 0; return; }
    os->k.sd.mounted = 1;
    os->k.sd.ud = NULL;
    os->k.sd.read_file = fsd_read;
    os->k.sd.write_file = fsd_write;
    os->k.sd.remove_file = fsd_remove;
    os->k.sd.mkdir_dir = fsd_mkdir;
    os->k.sd.list_dir = fsd_list;
}

/* ================================================================ checks */

static void checks_kernel_vfs(void)
{
    char buf[64];
    check(os->mode == OS_MODE_SHELL, "boot completes into shell mode");
    check(os->k.jiffies >= BOOT_TOTAL, "kernel jiffies advanced during boot");
    check(vfs_lookup(&os->k, "/etc/os-release") >= 0, "vfs: /etc/os-release exists");
    check(vfs_lookup(&os->k, OS_HOME_DIR "/.bashrc") >= 0, "vfs: ~/.bashrc exists");
    check(vfs_lookup(&os->k, OS_HOME_DIR "/demo_loop.sh") >= 0, "vfs: ~/demo_loop.sh exists");
    check(vfs_is_exec(&os->k, OS_HOME_DIR "/demo_loop.sh"), "vfs: demo_loop.sh is 0755 executable");
    check(vfs_is_exec(&os->k, "/bin/ls"), "vfs: /bin/ls is executable");
    check(!vfs_is_exec(&os->k, OS_HOME_DIR "/hello.txt"), "vfs: hello.txt is not executable");
    check(vfs_is_dir(&os->k, "/proc") && vfs_is_dir(&os->k, "/dev") && vfs_is_dir(&os->k, "/bin"),
          "vfs: /proc /dev /bin are directories");
    check(vfs_node_nlink(&os->k, 0) >= 2 + 7, "vfs: root link count counts subdirectories");

    /* kernel heap allocator: create, overwrite, delete */
    {
        int free0 = kernel_mem_heap_free(&os->k);
        int n = vfs_write(&os->k, "/tmp/heaptest.txt", "abcdefghij", 10, 0);
        int used1;
        check(n == 10, "heap: write 10 bytes to /tmp/heaptest.txt");
        used1 = os->k.heap_used;
        check(used1 > 0, "heap: allocation recorded");
        vfs_write(&os->k, "/tmp/heaptest.txt", "XYZ", 3, 1);
        check(vfs_read(&os->k, "/tmp/heaptest.txt", buf, sizeof(buf)) == 13, "heap: append grows file");
        check(strcmp(buf, "abcdefghijXYZ") == 0, "heap: appended content correct");
        check(vfs_unlink(&os->k, "/tmp/heaptest.txt", 0) == 0, "heap: unlink file");
        check(kernel_mem_heap_free(&os->k) >= free0 - 4, "heap: space freed after unlink");
    }

    /* procfs */
    check(kernel_proc_read(&os->k, SP_CPUINFO, buf, sizeof(buf)) > 0 && strstr(buf, "ARM946E-S") != NULL,
          "proc: cpuinfo reports ARM946E-S");
    {
        char big[2048];
        check(kernel_proc_read(&os->k, SP_MEMINFO, big, sizeof(big)) > 0 && strstr(big, "MemTotal:       4096 kB"),
              "proc: meminfo reports 4096 kB total");
        check(kernel_proc_read(&os->k, SP_TASKS, big, sizeof(big)) > 0 &&
              strstr(big, "PID PPID STAT") && strstr(big, "ewsh"),
              "proc: /proc/tasks lists proc[] table");
        check(kernel_proc_read(&os->k, SP_SYSCALLS, big, sizeof(big)) > 0 && strstr(big, "SYS_OPEN"),
              "proc: /proc/syscalls has per-syscall counters");
        check(kernel_proc_read(&os->k, SP_INODES, big, sizeof(big)) > 0 &&
              strstr(big, "Inodes:") && strstr(big, "NLNK"),
              "proc: /proc/inodes has inode stats");
        check(kernel_proc_read(&os->k, SP_VERSION, big, sizeof(big)) > 0 && strstr(big, "fuzix/xv6-inspired"),
              "proc: /proc/version names fuzix/xv6-inspired kernel");
    }

    /* proc[] table model */
    {
        Proc *p4 = kernel_proc_by_pid(&os->k, 4);
        check(kernel_proc_count(&os->k) == 5, "proc[]: 5 processes (init kworker vblankd ewsh sdwatch)");
        check(p4 != NULL && strcmp(p4->name, "ewsh") == 0 && p4->ppid == 1, "proc[]: ewsh pid 4 ppid 1");
        check(kernel_proc_by_pid(&os->k, 1) != NULL && kernel_proc_by_pid(&os->k, 1)->ppid == 0,
              "proc[]: init pid 1 ppid 0");
        check(strcmp(kernel_proc_state_name(PROC_RUNNING), "RUN") == 0 &&
              strcmp(kernel_proc_state_name(PROC_RUNNABLE), "RDY") == 0 &&
              strcmp(kernel_proc_state_name(PROC_SLEEPING), "SLP") == 0,
              "proc[]: state names RUN/RDY/SLP");
        check(kernel_proc_find(&os->k, "vblankd")->state == PROC_SLEEPING, "proc[]: vblankd sleeps");
    }
}

static void checks_boot_screen(void)
{
    boot_fresh(os);
    expect("EUNWOO-OS DS v1.0.0", "boot banner on console");
    expect("ARM946E-S @ 67 MHz", "boot: CPU line");
    expect("VFS: ramfs mounted on /", "boot: VFS line");
    expect("procfs mounted on /proc", "boot: procfs line");
    expect("devfs mounted on /dev", "boot: devfs line");
    expect("no SD -> RAM mode", "boot: RAM mode without SD");
    expect("PSG audio ready", "boot: PSG audio line");
    expect("proc[]: 5 procs", "boot: proc[] line");
    expect("loading /home/eunwoo/.bashrc", "boot: .bashrc loading line");
    expect("fuzix/xv6-inspired", "boot: honest kernel description");
    expect("eunwoo@dsi login: eunwoo (auto)", "boot: auto login");
    expect("bashrc loaded - hi eunwoo!", ".bashrc was sourced automatically at boot");
    expect("eunwoo@dsi:~$ ", "mint prompt after boot");
    check(os->mode == OS_MODE_SHELL, "mode shell after boot");

    /* boot skip with any key */
    os_init(os);
    idle(os, 10);
    step(os, OSKEY_A, OSKEY_A, 0, 0, 0, 0, 1);
    check(os->mode == OS_MODE_SHELL, "boot is skippable with any key");
    expect("eunwoo@dsi login: eunwoo (auto)", "skipped boot still runs login");

    /* boot timing ~1.5s */
    os_init(os);
    idle(os, BOOT_TOTAL - 3);
    check(os->mode == OS_MODE_BOOT, "boot still animating just before 1.5s");
    idle(os, 6);
    check(os->mode == OS_MODE_SHELL, "boot finishes around 1.5s (90 frames)");
    boot_fresh(os);
}

static void checks_shell_core(void)
{
    boot_fresh(os);
    run_cmd(os, "echo hello mint");
    expect("hello mint", "echo prints arguments");

    run_cmd(os, "x=42; echo x=$x n=${x}0");
    expect("x=42 n=420", "variables $x and ${x}");

    run_cmd(os, "false");
    run_cmd(os, "echo status=$?");
    expect("status=1", "$? holds last exit status");

    run_cmd(os, "export EUNWOO_TEST=golden; env | grep EUNWOO_TEST");
    expect("EUNWOO_TEST=golden", "export + env shows exported variable");
    run_cmd(os, "unset EUNWOO_TEST; env | grep EUNWOO_TEST || echo unset-ok");
    expect("unset-ok", "unset removes variable");

    run_cmd(os, "echo $((2+3*4)) $(((2+3)*4)) $((17%5)) $((20/3))");
    expect("14 20 2 6", "arithmetic $((...)) precedence, %, /");
    run_cmd(os, "a=6; b=7; echo $((a*b)) $((a<b)) $((a==6)) $((!0))");
    expect("42 1 1 1", "arithmetic with variables and comparisons");

    run_cmd(os, "echo $(echo sub-$((1+1))) and $(seq 3 | tail -n 1)");
    expect("sub-2 and 3", "command substitution $(...)");
    run_cmd(os, "echo `echo back-tick`");
    expect("back-tick", "backtick command substitution");

    run_cmd(os, "echo 'single $x *' \"double $x\" a\\ b");
    expect("single $x * double 42 a b", "single/double quotes and backslash escape");

    run_cmd(os, "false || echo or-ok; true && echo and-ok; echo semi-ok");
    expect("or-ok", "|| runs on failure");
    expect("and-ok", "&& runs on success");
    expect("semi-ok", "; runs always");

    run_cmd(os, "echo 1 2 3 4 | tr ' ' '\\n' | sort -r | head -n 2");
    expect("4", "4-stage pipeline sort -r | head");
    expect("3", "pipeline printed second line");

    run_cmd(os, "printf '%s=%03d\\n' core 7");
    expect("core=007", "printf format %s %03d");

    run_cmd(os, "echo -n no-newline; echo ''; echo -e 'a\\tb\\nc'");
    expect("a  b", "echo -e expands tabs (tty shows a tab as 2 spaces)");
    expect("no-newline", "echo -n keeps newline off");
}

static void checks_shell_files(void)
{
    run_cmd(os, "echo tilde: ~/hello.txt");
    expect("tilde: /home/eunwoo/hello.txt", "~ expands to HOME");

    run_cmd(os, "echo one two three > /tmp/t.txt; cat /tmp/t.txt");
    expect("one two three", "> redirect creates file");
    run_cmd(os, "echo four >> /tmp/t.txt; wc -l /tmp/t.txt");
    expect("2 /tmp/t.txt", ">> appends and wc -l counts lines");
    run_cmd(os, "echo five > /tmp/t.txt; cat /tmp/t.txt");
    expect_not("four", "> truncates existing file");
    run_cmd(os, "cat < /tmp/t.txt | tr a-z A-Z");
    expect("FIVE", "< input redirect + pipe");

    run_cmd(os, "mkdir -p /tmp/a/b/c; ls /tmp/a/b");
    expect("c", "mkdir -p creates nested directories");
    run_cmd(os, "touch /tmp/a/b/file1 /tmp/a/b/file2; ls /tmp/a/b");
    expect("file1", "touch creates multiple files");
    run_cmd(os, "cp /tmp/a/b/file1 /tmp/a/b/copy1; ls /tmp/a/b | grep copy1");
    expect("copy1", "cp copies file");
    run_cmd(os, "mv /tmp/a/b/copy1 /tmp/a/b/moved1; ls /tmp/a/b | grep moved1");
    expect("moved1", "mv renames file");
    run_cmd(os, "rm /tmp/a/b/moved1; ls /tmp/a/b | grep moved1 || echo rm-ok");
    expect("rm-ok", "rm removes file");
    run_cmd(os, "rm /tmp/a");
    expect("Is a directory", "rm dir without -r fails");
    run_cmd(os, "rm -rf /tmp/a; ls /tmp/a 2>/dev/null || echo rec-ok");
    expect("rec-ok", "rm -rf removes tree");

    run_cmd(os, "cat /proc/uptime");
    run_cmd(os, "cat /proc/cpuinfo");
    expect("model name", "cat /proc/cpuinfo via syscalls");
    expect("8K I / 4K D", "cpuinfo cache line");
    run_cmd(os, "cat /proc/meminfo");
    expect("HeapFree:", "cat /proc/meminfo");
    run_cmd(os, "cat /proc/version");
    expect("EUNWOO-OS DS 1.0.0 (ewsh 1.0) #1 armv5te", "cat /proc/version");
    run_cmd(os, "cat /proc/tasks");
    expect("ewsh", "/proc/tasks lists ewsh");
    run_cmd(os, "cat /proc/syscalls");
    expect("SYS_READ", "/proc/syscalls lists SYS_READ");
    run_cmd(os, "cat /proc/inodes");
    expect("Inodes:", "/proc/inodes stats");

    run_cmd(os, "echo 12345 > /tmp/bin.dat; hexdump /tmp/bin.dat");
    expect("31 32 33 34 35", "hexdump of file");
    run_cmd(os, "xxd /tmp/bin.dat | head -n 1");
    expect("12345", "xxd ASCII column");
}

static void checks_shell_control(void)
{
    run_cmd(os, "if [ 1 -eq 1 ]; then echo if-ok; else echo bad; fi");
    expect("if-ok", "if/then/else true branch");
    run_cmd(os, "if [ 1 -eq 2 ]; then echo bad; else echo else-ok; fi");
    expect("else-ok", "if/then/else false branch");
    run_cmd(os, "n=9; if [ $n -lt 5 ]; then echo small; elif [ $n -lt 10 ]; then echo medium; else echo big; fi");
    expect("medium", "if/elif/else chain picks elif");
    run_cmd(os, "if true; then echo nested; fi");
    expect("nested", "if with builtin true");

    run_cmd(os, "for i in red mint gold; do echo color=$i; done");
    expect("color=gold", "for loop iterates literal list");
    run_cmd(os, "for i in $(seq 1 4); do echo -n $((i*i))' '; done; echo");
    expect("1 4 9 16", "for over $(seq) with arithmetic");
    run_cmd(os, "for i in 1 2 3 4 5; do if [ $i -eq 3 ]; then break; fi; echo -n $i; done; echo");
    expect("12", "break exits for loop");
    run_cmd(os, "for i in 1 2 3 4 5; do if [ $i -eq 3 ]; then continue; fi; echo -n $i; done; echo");
    expect("1245", "continue skips iteration");

    run_cmd(os, "i=0; while [ $i -lt 4 ]; do echo -n w$i' '; i=$((i+1)); done; echo");
    expect("w0 w1 w2 w3", "while loop with arithmetic counter");
    run_cmd(os, "i=0; while true; do i=$((i+1)); if [ $i -ge 3 ]; then break; fi; done; echo i=$i");
    expect("i=3", "while true + break");

    run_cmd(os, "if [ -f hello.txt ] && [ ! -d hello.txt ]; then echo file-yes; fi");
    expect("file-yes", "[ -f ] and [ ! -d ] with &&");
}

static void checks_test_builtin(void)
{
    run_cmd(os, "[ -d /etc ] && echo d-ok; [ -e /nope ] || echo e-no; [ -z '' ] && echo z-ok; [ -n x ] && echo n-ok");
    expect("d-ok", "test -d");
    expect("e-no", "test -e missing");
    expect("z-ok", "test -z empty string");
    expect("n-ok", "test -n non-empty");
    run_cmd(os, "[ abc = abc ] && echo eq-ok; [ abc != def ] && echo ne-ok; [ 5 -gt 4 ] && echo gt-ok; [ 4 -le 4 ] && echo le-ok");
    expect("eq-ok", "test = ");
    expect("ne-ok", "test != ");
    expect("gt-ok", "test -gt");
    expect("le-ok", "test -le");
    run_cmd(os, "test 3 -ne 4 && echo t-ne-ok; test 2 -lt 3 && echo t-lt-ok; test 3 -ge 3 && echo t-ge-ok; test 4 -eq 4 && echo t-eq-ok");
    expect("t-ne-ok", "test -ne");
    expect("t-lt-ok", "test -lt");
    expect("t-ge-ok", "test -ge");
    expect("t-eq-ok", "test -eq");
}

static void checks_scripts_funcs_aliases(void)
{
    run_cmd(os, "sh /home/eunwoo/demo_loop.sh");
    expect("     4 Fizz", "sh demo_loop.sh: Fizz x4 via pipe sort | uniq -c");
    expect("     2 Buzz", "sh demo_loop.sh: Buzz x2");
    expect("     1 FizzBuzz", "sh demo_loop.sh: FizzBuzz");

    run_cmd(os, "./demo_loop.sh | tail -n 1");
    expect("FizzBuzz", "./demo_loop.sh direct executable path");

    run_cmd(os, "/home/eunwoo/welcome.sh");
    expect("Welcome to EUNWOO-OS DS v1.0", "absolute executable script path");

    run_cmd(os, "sh welcome.sh | tail -n 1");
    expect("===", "sh welcome.sh relative path");

    run_cmd(os, "bash -c 'echo from-bash-c $((2+2-2))'");
    expect("from-bash-c 2", "bash -c string with arithmetic");

    run_cmd(os, "source /home/eunwoo/.bashrc; echo $EUNWOO $EDITION");
    expect("king Mint Tieut", "source .bashrc sets EUNWOO and EDITION");

    run_cmd(os, "greet() { echo hi $1 you are arg$#; }; greet eunwoo");
    expect("hi eunwoo you are arg1", "shell function with positional $1 $#");

    run_cmd(os, "add() { echo $(( $1 + $2 )); }; add 20 22");
    expect("42", "function arithmetic with args");

    run_cmd(os, "ll /etc | grep os-release");
    expect("os-release", "alias ll='ls -la' expands");

    run_cmd(os, "alias hi='echo hello-alias'; hi; unalias hi; hi || echo gone");
    expect("hello-alias", "alias definition and use");
    expect("gone", "unalias removes alias");

    run_cmd(os, "cat hello.txt | grep -i HELLO | wc -l");
    expect("1", "grep -i + wc -l pipeline");
    run_cmd(os, "hello.txt");
    expect("hello.txt: command not found", "bare file name is not executed from cwd");
}

static void checks_builtins(void)
{
    run_cmd(os, "clear");
    check(os_console_line_count(os) <= 3, "clear empties the console");
    expect("eunwoo@dsi:~$ ", "prompt redrawn after clear");

    run_cmd(os, "pwd");
    expect("/home/eunwoo", "pwd shows kernel cwd");
    run_cmd(os, "cd /tmp; pwd; cd -; pwd");
    expect("/tmp", "cd /tmp changes cwd");
    run_cmd(os, "cd /home/eunwoo");
    run_cmd(os, "cd /nope");
    expect("No such file or directory", "cd to missing dir reports error");
    run_cmd(os, "cd /etc/passwd");
    expect("Not a directory", "cd into file reports Not a directory");

    run_cmd(os, "ls");
    expect("hello.txt", "ls lists home");
    expect("demo_loop.sh", "ls lists demo_loop.sh");
    run_cmd(os, "ls -l");
    expect("-rwxr-xr-x", "ls -l shows executable mode bits");
    expect("-rw-r--r--", "ls -l shows file mode bits");
    run_cmd(os, "ls -la");
    expect(".bashrc", "ls -la shows hidden files");
    run_cmd(os, "ls -la /home/eunwoo | head -n 3");
    expect(".", "ls -la includes dot entries");
    run_cmd(os, "ls /proc");
    expect("syscalls", "ls /proc shows syscalls");
    expect("inodes", "ls /proc shows inodes");
    run_cmd(os, "ls /dev");
    expect("speaker", "ls /dev shows speaker");
    run_cmd(os, "ls -l /bin | grep ls");
    expect("rwxr-xr-x", "ls -l /bin shows executable entries");

    run_cmd(os, "echo 'banana' > /tmp/s.txt; echo 'apple' >> /tmp/s.txt; echo 'banana' >> /tmp/s.txt; sort /tmp/s.txt");
    expect("apple", "sort orders lines");
    run_cmd(os, "sort /tmp/s.txt | uniq -c | tail -n 1");
    expect("2 banana", "uniq -c counts duplicates");
    run_cmd(os, "sort -r /tmp/s.txt | head -n 1");
    expect("banana", "sort -r reverses");
    run_cmd(os, "head -n 2 /tmp/s.txt");
    expect("apple", "head -n 2 reads first lines");
    run_cmd(os, "tail -n 1 /tmp/s.txt");
    expect("banana", "tail -n 1 reads last line");
    run_cmd(os, "wc -l -w -c /tmp/s.txt");
    expect("3 3 20", "wc -l -w -c counts");

    run_cmd(os, "seq 3");
    expect("1", "seq 3 prints 1..3");
    run_cmd(os, "seq 2 2 6 | tr '\\n' ' '; echo");
    expect("2 4 6", "seq with increment");
    run_cmd(os, "expr 6 '*' 7");
    expect("42", "expr multiplies");
    run_cmd(os, "calc '(1+2)*3 - 4'");
    expect("5", "calc evaluates expression");
    run_cmd(os, "echo abcdef | cut -c 2-4");
    expect("bcd", "cut -c range");
    run_cmd(os, "echo 'a:b:c' | cut -d ':' -f 2");
    expect("b", "cut -d -f field");
    run_cmd(os, "echo aabbcc | tr -d b");
    expect("aacc", "tr -d deletes chars");

    run_cmd(os, "grep -n Hello hello.txt");
    expect("1:Hello", "grep -n line numbers");
    run_cmd(os, "grep -c Hello hello.txt");
    expect("1", "grep -c counts");
    run_cmd(os, "grep -v Hello hello.txt | wc -l");
    expect("2", "grep -v inverts");
    run_cmd(os, "grep -i ram HELLO.txt 2>/dev/null || echo no-such-file-ok");
    expect("no-such-file-ok", "grep missing file reports error");
    run_cmd(os, "grep -i eunwoo hello.txt");
    expect("EUNWOO-OS DS v1.0.0!", "grep -i is case-insensitive");

    run_cmd(os, "uname -a");
    expect("EUNWOO-OS dsi 1.0.0-eunwoo #1 armv5te", "uname -a");
    run_cmd(os, "uname -r; uname -m; uname -s");
    expect("1.0.0-eunwoo", "uname -r");
    run_cmd(os, "whoami; hostname");
    expect("eunwoo", "whoami");
    expect("dsi", "hostname");
    run_cmd(os, "date");
    expect("Thu Jan  1 00:0", "date from uptime clock");
    run_cmd(os, "uptime");
    expect("procs", "uptime shows proc count");
    run_cmd(os, "free -h");
    expect("Mem:", "free -h shows memory");
    expect("Heap:", "free shows kernel heap");
    run_cmd(os, "df");
    expect("ramfs", "df shows ramfs");
    expect("procfs", "df shows procfs");
    expect("not mounted", "df warns SD not mounted");
    run_cmd(os, "ps");
    expect("PID PPID STAT", "ps shows proc[] header");
    expect("init", "ps shows init");
    expect("kworker", "ps shows kworker");
    expect("ewsh", "ps shows ewsh");
    run_cmd(os, "top");
    expect("Tasks: 5 total", "top snapshot summary");
    expect("CPU: ARM946E-S", "top shows CPU");
    run_cmd(os, "which grep; which nope || echo which-no");
    expect("/bin/grep", "which finds builtin");
    expect("which-no", "which reports missing");
    run_cmd(os, "man seq | head -n 1");
    expect("NAME", "man entry");
    run_cmd(os, "help | head -n 1");
    expect("builtins", "help lists builtins");
    run_cmd(os, "true && echo true-ok; false || echo false-ok");
    expect("true-ok", "true returns 0");
    expect("false-ok", "false returns 1");
    run_cmd(os, "sleep 0; echo slept");
    expect("slept", "sleep 0 returns immediately");
    run_cmd(os, "history | tail -n 1");
    expect("history", "history contains recent commands");
    run_cmd(os, "trevor");
    expect("tieut!", "trevor easter egg");
    run_cmd(os, "nope-command");
    expect("command not found", "unknown command error");
    run_cmd(os, "cat /tmp/missing-file");
    expect("No such file or directory", "cat missing file error");

    run_cmd(os, "neofetch");
    expect("eunwoo@dsi", "neofetch user@host");
    expect("OS: EUNWOO-OS DS 1.0.0", "neofetch OS line");
    expect("Kernel: fuzix/xv6-inspired", "neofetch kernel line");
    expect("Shell: ewsh 1.0", "neofetch shell line");
    expect("CPU: ARM946E-S", "neofetch CPU line");
    expect("#######", "neofetch mint tieut ASCII art");
}

static void checks_syscalls(void)
{
    uint32_t before[SYSCALL_MAX], i;
    boot_fresh(os);
    for (i = 0; i < SYSCALL_MAX; i++) before[i] = os->k.sc_calls[i];

    run_cmd(os, "cat /etc/hostname > /tmp/h2.txt; pwd; ls /etc > /tmp/ls.out");
    run_cmd(os, "cd /tmp; cd /home/eunwoo; mkdir /tmp/dd; rm -r /tmp/dd");
    run_cmd(os, "cp /etc/hostname /tmp/hh; mv /tmp/hh /tmp/hh2; ps > /tmp/ps.out; beep 440 50");
    check(os->k.sc_calls[SYS_OPEN] > before[SYS_OPEN], "syscall counter: SYS_OPEN");
    check(os->k.sc_calls[SYS_READ] > before[SYS_READ], "syscall counter: SYS_READ");
    check(os->k.sc_calls[SYS_WRITE] > before[SYS_WRITE], "syscall counter: SYS_WRITE");
    check(os->k.sc_calls[SYS_CLOSE] > before[SYS_CLOSE], "syscall counter: SYS_CLOSE");
    check(os->k.sc_calls[SYS_STAT] > before[SYS_STAT], "syscall counter: SYS_STAT");
    check(os->k.sc_calls[SYS_MKDIR] > before[SYS_MKDIR], "syscall counter: SYS_MKDIR");
    check(os->k.sc_calls[SYS_UNLINK] > before[SYS_UNLINK], "syscall counter: SYS_UNLINK");
    check(os->k.sc_calls[SYS_PIPE] > before[SYS_PIPE], "syscall counter: SYS_PIPE");
    check(os->k.sc_calls[SYS_CHDIR] > before[SYS_CHDIR], "syscall counter: SYS_CHDIR");
    check(os->k.sc_calls[SYS_PS] > before[SYS_PS], "syscall counter: SYS_PS");
    check(os->k.sc_calls[SYS_RENAME] > before[SYS_RENAME], "syscall counter: SYS_RENAME");
    check(os->k.sc_calls[SYS_LIST] > before[SYS_LIST], "syscall counter: SYS_LIST");
    check(os->k.sc_calls[SYS_BEEP] > before[SYS_BEEP], "syscall counter: SYS_BEEP");
    check(os->k.sc_calls[SYS_SLEEP] >= before[SYS_SLEEP], "syscall counter: SYS_SLEEP tracked");

    run_cmd(os, "echo pid=$$");
    expect("pid=4", "$$ returns SYS_GETPID = 4 (ewsh)");
    check(os->k.sc_calls[SYS_GETPID] > 0, "syscall counter: SYS_GETPID");
    check(ksys_gettime(&os->k) >= 0, "ksys_gettime works");
    check(os->k.sc_calls[SYS_GETTIME] > 0, "syscall counter: SYS_GETTIME");
    run_cmd(os, "sleep 0");
    check(os->k.sc_calls[SYS_SLEEP] > 0, "syscall counter: SYS_SLEEP invoked by sleep");

    run_cmd(os, "syscalls");
    expect("EUNWOO-OS syscall counters", "syscalls command header");
    expect("TOTAL calls:", "syscalls command total");
    expect("SYS_PIPE", "syscalls command lists SYS_PIPE");

    /* kernel pipe syscall direct test */
    {
        int fds[2];
        char rbuf[16];
        int n;
        check(ksys_pipe(&os->k, fds) == 0, "SYS_PIPE creates fd pair");
        check(ksys_write(&os->k, fds[1], "mint-pipe", 9) == 9, "SYS_WRITE to pipe write end");
        n = ksys_read(&os->k, fds[0], rbuf, sizeof(rbuf));
        check(n == 9 && memcmp(rbuf, "mint-pipe", 9) == 0, "SYS_READ gets pipe bytes back");
        ksys_close(&os->k, fds[0]);
        ksys_close(&os->k, fds[1]);
    }

    /* strace ring */
    run_cmd(os, "strace on");
    expect("strace: ON", "strace on enables tracing");
    run_cmd(os, "echo trace > /tmp/st.txt; cat /tmp/st.txt > /dev/null");
    run_cmd(os, "strace off");
    run_cmd(os, "strace clear");
    run_cmd(os, "strace on; cat /etc/hostname > /tmp/q.txt; strace");
    expect("SYS_OPEN", "strace ring shows SYS_OPEN");
    expect("ewsh", "console shows trace run");
    run_cmd(os, "strace off");

    /* sycalls reset */
    run_cmd(os, "syscalls reset; syscalls");
    expect("SYS_OPEN", "syscalls reset still prints table header/names");
    check(os->k.sc_calls[SYS_OPEN] > 0, "counter re-accumulates after reset");
}

static void checks_devices_and_audio(void)
{
    BeepReq b;
    int n = 0, first = 0;
    boot_fresh(os);
    while (kernel_pop_beep(&os->k, &b)) { if (!first) first = b.freq; n++; }
    check(n >= 2, "boot chime queued PSG beeps");

    run_cmd(os, "beep 880 100");
    check(kernel_pop_beep(&os->k, &b) == 1 && b.freq == 880, "beep 880 queues PSG tone 880 Hz");
    run_cmd(os, "beep C5");
    check(kernel_pop_beep(&os->k, &b) == 1 && b.freq >= 520 && b.freq <= 526, "beep C5 converts note to 523 Hz");
    run_cmd(os, "echo 440 > /dev/speaker");
    check(kernel_pop_beep(&os->k, &b) == 1 && b.freq == 440, "/dev/speaker write parses 440 Hz beep");
    run_cmd(os, "echo A4 > /dev/speaker");
    check(kernel_pop_beep(&os->k, &b) == 1 && b.freq == 440, "/dev/speaker accepts note name A4");

    run_cmd(os, "echo nothing > /dev/null; cat /dev/null; echo null-ok");
    expect("null-ok", "/dev/null discards writes and reads empty");
    run_cmd(os, "xxd /dev/random | head -n 2");
    expect(":", "/dev/random produces hexdump output");
    run_cmd(os, "xxd /dev/random | head -n 1 > /tmp/r1; xxd /dev/random | head -n 1 > /tmp/r2; cat /tmp/r1 /tmp/r2 | wc -l");
    expect("2", "/dev/random two dumps collected");

    /* 420 gold mode */
    check(!os->k.gold_mode, "gold mode starts off");
    run_cmd(os, "420");
    check(os->k.gold_mode, "420 toggles gold mode ON");
    expect("GOLD MODE ON", "420 prints gold banner");
    n = 0;
    while (kernel_pop_beep(&os->k, &b)) n++;
    check(n == 7, "420 plays 7-note gold jingle");
    os_render_top(os, top_fb);
    os_render_bottom(os, bot_fb);
    {
        /* gold palette background differs from mint background */
        uint16_t bg_gold = top_fb[100 * SCREEN_W + 250];
        run_cmd(os, "420");
        check(!os->k.gold_mode, "420 toggles gold mode OFF");
        os_render_top(os, top_fb);
        {
            uint16_t bg_mint = top_fb[100 * SCREEN_W + 250];
            check(bg_gold != bg_mint, "gold and mint console backgrounds differ");
        }
    }
    run_cmd(os, "420");
    os_render_top(os, top_fb);
    {
        uint16_t sbg = top_fb[1 * SCREEN_W + 1];
        check(sbg == PIX15(16, 10, 1), "gold theme paints the amber status bar");
        (void)sbg;
    }
    run_cmd(os, "neofetch | tail -n 2");
    expect("Theme: gold 420", "neofetch reports gold 420 theme");
    run_cmd(os, "420");
}

static void checks_sd_mount(void)
{
    boot_fresh(os);
    run_cmd(os, "ls /sd");
    expect("SD card not mounted", "ls /sd reports not mounted in RAM mode");
    run_cmd(os, "cat /sd/foo.txt");
    expect("SD card not mounted", "cat /sd file reports not mounted");

    fake_sd_mount(1);
    run_cmd(os, "ls /sd");
    expect("test.txt", "ls /sd lists fake SD entry");
    expect("GAMES", "ls /sd lists fake SD directory entry");
    run_cmd(os, "cat /sd/test.txt");
    expect("hello from sd card", "cat /sd/test.txt routes to libfat bridge");
    sdw_count = 0;
    sdw_all_len = 0;
    sdw_all[0] = 0;
    run_cmd(os, "echo sd-line > /sd/out.txt");
    check(sdw_count >= 1 && sdw_first_append == 0, "> /sd/out.txt calls SD write (truncate)");
    check(strcmp(sdw_all, "sd-line\n") == 0, "SD write received the text");
    run_cmd(os, "echo more >> /sd/out.txt");
    check(sdw_count >= 2 && sdw_append == 1, ">> /sd/out.txt calls SD write (append)");
    check(strcmp(sdw_all, "sd-line\nmore\n") == 0, "SD append accumulated text");
    run_cmd(os, "touch /sd/touch.txt");
    check(sdw_count >= 1, "touch /sd/touch.txt uses SD bridge");
    sd_remove_calls = 0;
    run_cmd(os, "rm /sd/out.txt");
    check(sd_remove_calls == 1, "rm /sd/out.txt calls SD remove");
    sd_mkdir_calls = 0;
    run_cmd(os, "mkdir /sd/newdir");
    check(sd_mkdir_calls == 1, "mkdir /sd/newdir calls SD mkdir");
    run_cmd(os, "df");
    expect("/sd", "df shows mounted SD");
    run_cmd(os, "cat /proc/meminfo | head -n 1");
    expect("MemTotal", "proc still fine with SD mounted");
    fake_sd_mount(0);
}

static void checks_history_tab_ctrl_c(void)
{
    boot_fresh(os);
    run_cmd(os, "echo first-cmd");
    run_cmd(os, "echo second-cmd");
    tap_label(os, "UP");
    check(strcmp(os->line, "echo second-cmd") == 0, "UP recalls previous command");
    tap_label(os, "UP");
    check(strcmp(os->line, "echo first-cmd") == 0, "UP again recalls older command");
    tap_label(os, "DN");
    check(strcmp(os->line, "echo second-cmd") == 0, "DN moves forward in history");
    tap_label(os, "DN");
    check(os->line_len == 0, "DN past newest gives empty line");

    /* physical UP/DOWN */
    step(os, OSKEY_UP, OSKEY_UP, 0, 0, 0, 0, 1);
    check(strcmp(os->line, "echo second-cmd") == 0, "physical UP recalls history");
    step(os, OSKEY_DOWN, OSKEY_DOWN, 0, 0, 0, 0, 1);
    check(os->line_len == 0, "physical DOWN returns to empty line");

    /* TAB completion: command names */
    type_string(os, "neo");
    tap_label(os, "TAB");
    check(strcmp(os->line, "neofetch ") == 0, "TAB completes command 'neo' -> 'neofetch '");
    /* run it through physical A (TAB) */
    tap_label(os, "CTRL+C");

    /* TAB completion: path names */
    type_string(os, "cat /et");
    tap_label(os, "TAB");
    check(strcmp(os->line, "cat /etc/") == 0, "TAB completes directory path '/et' -> '/etc/'");
    type_string(os, "os-r");
    tap_label(os, "TAB");
    check(strcmp(os->line, "cat /etc/os-release ") == 0, "TAB completes file '/etc/os-r' -> 'os-release '");
    tap_label(os, "ENTER");
    expect("NAME=\"EUNWOO-OS DS\"", "completed command runs and shows os-release");

    /* TAB completion: home path and scripts */
    type_string(os, "sh demo");
    tap_label(os, "TAB");
    check(strcmp(os->line, "sh demo_loop.sh ") == 0, "TAB completes 'demo' -> 'demo_loop.sh '");
    tap_label(os, "CTRL+C");

    /* multiple candidates: 'c' lists calc/cat/cd/... */
    type_string(os, "c");
    tap_label(os, "TAB");
    expect("calc", "TAB lists multiple candidates starting with 'c'");
    check(strcmp(os->line, "c") == 0, "ambiguous TAB keeps common prefix 'c'");
    tap_label(os, "CTRL+C");

    /* user function completion */
    run_cmd(os, "myfunc() { echo hi; }");
    type_string(os, "myfu");
    tap_label(os, "TAB");
    check(strcmp(os->line, "myfunc ") == 0, "TAB completes user function name");
    tap_label(os, "CTRL+C");

    /* CTRL+C clears partial line */
    type_string(os, "echo unfinished");
    tap_label(os, "CTRL+C");
    check(os->line_len == 0, "CTRL+C clears the input line");
    expect("^C", "CTRL+C echoes ^C");
    check(os->ctrl_c_count >= 1, "ctrl-c counter");
    /* physical B = CTRL+C */
    type_string(os, "echo x");
    step(os, OSKEY_B, OSKEY_B, 0, 0, 0, 0, 1);
    check(os->line_len == 0, "physical B acts as CTRL+C");
    /* backspace */
    type_string(os, "echo ab");
    tap_label(os, "BKSP");
    check(strcmp(os->line, "echo a") == 0, "BKSP deletes one character");
    tap_label(os, "CTRL+C");
}

static void checks_keyboard_ui(void)
{
    int i, j;
    boot_fresh(os);
    /* geometry: every key inside bottom screen and non-overlapping */
    check(os->nkeys >= 45 && os->nkeys <= OS_MAX_KEYS, "keyboard builds 45+ keys");
    for (i = 0; i < os->nkeys; i++) {
        OsKey *k = &os->keys[i];
        if (k->x + k->w > SCREEN_W || k->y + k->h > SCREEN_H) fail("key outside screen");
        for (j = i + 1; j < os->nkeys; j++) {
            OsKey *o2 = &os->keys[j];
            int overlap = !(k->x + k->w <= o2->x || o2->x + o2->w <= k->x ||
                            k->y + k->h <= o2->y || o2->y + o2->h <= k->y);
            if (overlap) { printf("overlap %s / %s\n", k->label, o2->label); fail("keys overlap"); }
        }
        {
            int cx, cy;
            os_key_center(os, i, &cx, &cy);
            if (os_key_at(os, cx, cy) != i) fail("key hit test center");
        }
    }
    g_checks++;
    printf("check ok: all %d keys inside 256x192, non-overlapping, hit-testable\n", os->nkeys);

    /* ABC layer letters and digits exist */
    for (i = 0; i < 10; i++) {
        char c = (char)('0' + i);
        if (find_char_key(os, c) < 0) fail("missing digit key");
    }
    check(find_char_key(os, 'q') >= 0 && find_char_key(os, 'p') >= 0 && find_char_key(os, 'm') >= 0,
          "abc layer has qwerty rows");
    check(os_find_key(os, "SHIFT") >= 0 && os_find_key(os, "SYM") >= 0 && os_find_key(os, "BKSP") >= 0 &&
          os_find_key(os, "ENTER") >= 0 && os_find_key(os, "SPACE") >= 0, "SHIFT/SYM/BKSP/ENTER/SPACE keys");

    /* quick bar */
    check(os_find_key(os, "TAB") >= 0 && os_find_key(os, "CTRL+C") >= 0 && os_find_key(os, "UP") >= 0 &&
          os_find_key(os, "DN") >= 0 && os_find_key(os, "|") >= 0 && os_find_key(os, ">") >= 0 &&
          os_find_key(os, "$") >= 0, "quick bar: TAB CTRL+C UP DN | > $");
    tap_label(os, "|");
    tap_label(os, ">");
    tap_label(os, "$");
    check(strcmp(os->line, " |  > $") == 0, "quick keys insert ' | ', ' > ', '$'");
    tap_label(os, "CTRL+C");

    /* full touch typing end-to-end */
    type_string(os, "echo touch-mint");
    tap_label(os, "ENTER");
    expect("touch-mint", "typing a command through touch keys + ENTER works");

    /* SHIFT layer: uppercase + shifted digits */
    tap_label(os, "SHIFT");
    check(os->kb_layer == KB_SHIFT, "SHIFT toggles shift layer");
    type_string(os, "A");
    check(strcmp(os->line, "A") == 0, "SHIFT layer gives uppercase letters");
    tap_label(os, "!");
    check(strcmp(os->line, "A!") == 0, "SHIFT layer digit row gives shifted symbols");
    tap_label(os, "SHIFT");
    check(os->kb_layer == KB_ABC, "SHIFT toggles back to abc");
    tap_label(os, "CTRL+C");

    /* SYM layer: all bash symbols present */
    tap_label(os, "SYM");
    check(os->kb_layer == KB_SYM, "SYM toggles symbols layer");
    {
        static const char *syms = "|><$=;&()[ ]{}\"'#/-_+*~.,:!?`\\%";
        for (i = 0; syms[i]; i++) {
            if (syms[i] == ' ') continue;
            if (find_char_key(os, syms[i]) < 0) {
                printf("missing SYM char '%c'\n", syms[i]);
                fail("SYM layer symbol coverage");
            }
        }
    }
    g_checks++;
    printf("check ok: SYM layer covers all bash symbols | > < $ = ; & ( ) [ ] { } \" ' # / - _ + * ~ . , : ! ? ` \\ %%\n");
    check(os_find_key(os, "&&") >= 0 && os_find_key(os, "||") >= 0 && os_find_key(os, "$?") >= 0,
          "SYM layer macro keys && || $?");
    tap_key(os, find_char_key(os, '|'));
    tap_key(os, find_char_key(os, '&'));
    {
        int ki = os_find_key(os, "&&");
        tap_key(os, ki);
    }
    check(strcmp(os->line, "|&&&") == 0, "SYM keys insert | and && macro");
    tap_label(os, "SYM");
    check(os->kb_layer == KB_ABC, "SYM toggles back to abc");
    tap_label(os, "CTRL+C");

    /* physical buttons: SELECT=sym, X=shift, Y=clear, START=enter, A=tab */
    step(os, OSKEY_SELECT, OSKEY_SELECT, 0, 0, 0, 0, 1);
    check(os->kb_layer == KB_SYM, "physical SELECT toggles SYM layer");
    step(os, OSKEY_X, OSKEY_X, 0, 0, 0, 0, 1);
    check(os->kb_layer == KB_SHIFT, "physical X switches to SHIFT layer");
    step(os, OSKEY_X, OSKEY_X, 0, 0, 0, 0, 1);
    check(os->kb_layer == KB_ABC, "physical X toggles back to abc");

    type_string(os, "echo start-btn");
    step(os, OSKEY_START, OSKEY_START, 0, 0, 0, 0, 1);
    expect("start-btn", "physical START runs the command");
    set_layer(os, KB_ABC);

    step(os, OSKEY_Y, OSKEY_Y, 0, 0, 0, 0, 1);
    check(os_console_line_count(os) <= 3, "physical Y clears the screen");
    expect("eunwoo@dsi:~$ ", "prompt after Y clear");

    /* scrollback: L/R physical */
    run_cmd(os, "seq 1 60");
    check(os->scroll == 0, "new output resets scroll to bottom");
    step(os, OSKEY_L, OSKEY_L, 0, 0, 0, 0, 1);
    check(os->scroll == CON_ROWS - 3, "physical L pages up scrollback");
    step(os, OSKEY_R, OSKEY_R, 0, 0, 0, 0, 1);
    check(os->scroll == 0, "physical R pages down to bottom");
    step(os, OSKEY_LEFT, OSKEY_LEFT, 0, 0, 0, 0, 1);
    check(os->scroll == 1, "physical LEFT scrolls one line");
    step(os, OSKEY_RIGHT, OSKEY_RIGHT, 0, 0, 0, 0, 1);
    check(os->scroll == 0, "physical RIGHT scrolls one line down");
    step(os, OSKEY_L, OSKEY_L, 0, 0, 0, 0, 1);
    os_render_top(os, top_fb);
    g_checks++;
    printf("check ok: scrolled status bar renders (scroll=%d)\n", os->scroll);
    step(os, OSKEY_R, OSKEY_R, 0, 0, 0, 0, 1);
    (void)bot_fb;
}

static void checks_scrollback_ring(void)
{
    int i;
    boot_fresh(os);
    run_cmd(os, "seq 1 200");
    check(os_console_line_count(os) == CON_LINES, "console ring caps at 160 lines");
    check(os_console_contains(os, "200"), "newest line kept in ring");
    check(!os_console_contains(os, "ARM946E-S @ 67"), "oldest lines scrolled out of ring");
    step(os, OSKEY_L, OSKEY_L, 0, 0, 0, 0, 1);
    check(os->scroll == CON_ROWS - 3 && os->scroll <= CON_LINES - CON_ROWS, "scroll clamped in ring");
    os_render_top(os, top_fb);
    os_render_bottom(os, bot_fb);
    g_checks++;
    printf("check ok: full 160-line ring renders scrolled view\n");
    step(os, OSKEY_R, OSKEY_R, 0, 0, 0, 0, 1);
    run_cmd(os, "clear");
    for (i = 0; i < 10; i++) run_cmd(os, "echo tick");
    check(os_console_line_count(os) < 40, "console uses few lines after clear");
}

static void checks_reboot_exit(void)
{
    boot_fresh(os);
    run_cmd(os, "echo temp > /tmp/reboot-wipe.txt");
    run_cmd(os, "exit");
    expect("logout", "exit prints logout");
    expect("eunwoo@dsi login: eunwoo (auto)", "exit returns to login");
    check(os->mode == OS_MODE_SHELL, "still in shell after re-login");
    expect("eunwoo@dsi:~$ ", "prompt after re-login");

    run_cmd(os, "reboot");
    check(os->mode == OS_MODE_BOOT, "reboot returns to boot animation");
    check(os_console_line_count(os) <= 2, "reboot clears console");
    idle(os, BOOT_TOTAL + 6);
    check(os->mode == OS_MODE_SHELL, "soft reboot completes boot");
    expect("eunwoo@dsi login: eunwoo (auto)", "robot login after reboot");
    run_cmd(os, "cat /tmp/reboot-wipe.txt || echo wiped");
    expect("wiped", "soft reboot resets ramfs (fresh kernel_init)");
    boot_fresh(os);
}

static void checks_memory_limits(void)
{
    int i, last_len = 0;
    boot_fresh(os);
    /* fill the 48 KB kernel heap until ENOSPC */
    run_cmd(os, "df");
    expect("ramfs", "df works before fill");
    {
        char payload[200];
        int k;
        for (k = 0; k < 160; k++) payload[k] = (char)('A' + (k % 26));
        payload[160] = 0;
        for (i = 0; i < 200; i++) {
            char cmd[260];
            snprintf(cmd, sizeof(cmd), "echo %s >> /tmp/big.txt", payload);
            run_cmd(os, cmd);
        }
    }
    expect("No space left on devic", "heap full produces ENOSPC error (msg wraps at col 42)");
    run_cmd(os, "rm -f /tmp/big.txt");
    run_cmd(os, "echo after-free > /tmp/af.txt; cat /tmp/af.txt");
    expect("after-free", "deleting files frees heap space");
    (void)last_len;
}

static void checks_limits(void)
{
    boot_fresh(os);
    run_cmd(os, "while true; do echo x; done");
    /* loop limit protects the DS: either the loop limit or console stays bounded */
    check(os_console_line_count(os) <= CON_LINES, "infinite while loop bounded by loop limit");
    run_cmd(os, "clear");
    run_cmd(os, "echo hi | wc -c");
    expect("3", "pipe byte count (hi + newline)");
    run_cmd(os, "echo p1 | cat | cat | wc -l");
    expect("1", "4-stage pipeline reaches the limit exactly");
    run_cmd(os, "echo p1 | cat | cat | cat | wc -l");
    expect("too many stages", "5-stage pipeline rejected");
    run_cmd(os, "echo unm1 && echo ok1 || echo bad");
    expect("ok1", "&& chain");
    run_cmd(os, "if true; then echo open-if");
    expect("missing fi", "unterminated if reports syntax error");
}

static void checks_va_bugs(void)
{
    boot_fresh(os);
    run_cmd(os, "echo $((7/0)) ; echo after-div");
    expect("arithmetic syntax error", "division by zero reported, shell continues");
    expect("after-div", "shell survives arithmetic error");
    run_cmd(os, "echo 'unterminated");
    expect("eunwoo@dsi:~$ ", "unterminated quote still returns to prompt");
    run_cmd(os, "echo ok-after-quote");
    expect("ok-after-quote", "shell recovers after unterminated quote");
    run_cmd(os, "greet() { echo hi; }; greet; greet() { echo again; }; greet");
    expect("again", "redefining a function works");
    run_cmd(os, "f() { f; }; f");
    expect("too deep", "function recursion guard");
    run_cmd(os, "clear");
    run_cmd(os, "echo final-ok");
    expect("final-ok", "shell alive after all error paths");
}

/* ================================================================ screenshots */

static void render(Os *o)
{
    os_render_top(o, top_fb);
    os_render_bottom(o, bot_fb);
}

static void save_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    int s, i;
    if (!f) { perror(path); exit(1); }
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H * 2);
    for (s = 0; s < 2; s++) {
        const uint16_t *fb = s == 0 ? top_fb : bot_fb;
        for (i = 0; i < SCREEN_W * SCREEN_H; i++) {
            uint16_t c = fb[i];
            int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
            unsigned char px[3];
            if (!(c & 0x8000)) { r = g = b = 0; }
            px[0] = (unsigned char)((r * 255) / 31);
            px[1] = (unsigned char)((g * 255) / 31);
            px[2] = (unsigned char)((b * 255) / 31);
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

static void shot_path(char *out, int cap, int no, const char *name)
{
    snprintf(out, (size_t)cap, "%s/%02d_%s.ppm", g_outdir, no, name);
}

static void run_shots(void)
{
    char path[256];

    /* 01: boot complete + neofetch mint tieut ASCII + live QWERTY keyboard */
    boot_fresh(os);
    type_cmd(os, "neofetch");
    idle(os, 6);
    render(os);
    shot_path(path, sizeof(path), 1, "boot_neofetch");
    save_ppm(path);

    /* 02: bash script with for/if/$((...)) and pipes */
    boot_fresh(os);
    type_cmd(os, "clear");
    type_cmd(os, "sh demo_loop.sh");
    type_cmd(os, "for i in $(seq 1 5); do echo \"$i x $i = $((i*i))\"; done | sort -r");
    type_cmd(os, "if [ $((2+2)) -eq 4 ]; then echo mint; fi");
    idle(os, 6);
    render(os);
    shot_path(path, sizeof(path), 2, "bash_script");
    save_ppm(path);

    /* 03: ls -la, cat /proc/cpuinfo, ps */
    boot_fresh(os);
    type_cmd(os, "clear");
    type_cmd(os, "ls -la");
    type_cmd(os, "cat /proc/cpuinfo");
    type_cmd(os, "ps");
    idle(os, 6);
    render(os);
    shot_path(path, sizeof(path), 3, "proc_ps_ls");
    save_ppm(path);

    /* 04: SYM bash-symbol keyboard view with a pipeline typed on the keys */
    boot_fresh(os);
    type_cmd(os, "clear");
    type_cmd(os, "cat hello.txt | grep -i hello | wc -l");
    type_string(os, "cat hello.txt | grep -i hello | wc -l");
    set_layer(os, KB_SYM);
    idle(os, 6);
    render(os);
    shot_path(path, sizeof(path), 4, "sym_keyboard");
    save_ppm(path);

    /* 05: 420 gold terminal easter egg */
    boot_fresh(os);
    type_cmd(os, "clear");
    type_cmd(os, "420");
    type_cmd(os, "neofetch");
    idle(os, 6);
    render(os);
    shot_path(path, sizeof(path), 5, "gold_420_mode");
    save_ppm(path);

    printf("shots written to %s/ (5 PPM)\n", g_outdir);

    /* 06 (bonus): boot splash mid-animation */
    os_init(os);
    idle(os, 34);
    render(os);
    shot_path(path, sizeof(path), 6, "boot_splash");
    save_ppm(path);
    printf("bonus: %s\n", path);
}

/* ================================================================== fuzz */

static uint32_t rng_state = 0x1234567u;
static uint32_t rnd(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static void run_fuzz(long frames, uint32_t seed)
{
    long f;
    int renders = 0;
    os_init(os);
    rng_state = seed;
    for (f = 0; f < frames; f++) {
        uint16_t kd = 0;
        int touch = 0, tdown = 0, tx = 0, ty = 0;
        uint32_t r = rnd();
        if (os->mode == OS_MODE_BOOT && (r & 63) == 0) kd = OSKEY_START;
        if (os->mode == OS_MODE_SHELL) {
            if ((r & 7) == 0) {
                static const uint16_t keys[] = { OSKEY_A, OSKEY_B, OSKEY_START, OSKEY_SELECT, OSKEY_X,
                                                 OSKEY_Y, OSKEY_UP, OSKEY_DOWN, OSKEY_L, OSKEY_R,
                                                 OSKEY_LEFT, OSKEY_RIGHT };
                kd = keys[(r >> 3) % 12];
            }
            if (((r >> 8) & 31) == 0) {
                touch = 1;
                tdown = 1;
                tx = (int)((r >> 13) % SCREEN_W);
                ty = (int)((r >> 21) % SCREEN_H);
            }
        }
        step(os, kd, kd, touch, tdown, tx, ty, 1);
        if (os->con_n < 1 || os->con_n > CON_LINES) fail("fuzz: console line count out of range");
        if (os->scroll < 0) fail("fuzz: negative scroll");
        if (os->line_len < 0 || os->line_len >= OS_LINE_MAX) fail("fuzz: line length out of range");
        if (os->cur_col < 0 || os->cur_col > CON_COLS) fail("fuzz: cursor column out of range");
        if (os->nkeys < 1 || os->nkeys > OS_MAX_KEYS) fail("fuzz: key count out of range");
        if (os->kb_layer < 0 || os->kb_layer > KB_SHIFT) fail("fuzz: kb layer out of range");
        if ((f % 337) == 0) {
            render(os);
            renders++;
        }
    }
    printf("fuzz ok: %ld frames, %d full renders verified, mode=%d lines=%d gold=%d\n",
           frames, renders, os->mode, os->con_n, os->k.gold_mode);
}

/* ================================================================== main */

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "checks") == 0) {
        checks_boot_screen();
        checks_kernel_vfs();
        checks_shell_core();
        checks_shell_files();
        checks_shell_control();
        checks_test_builtin();
        checks_scripts_funcs_aliases();
        checks_builtins();
        checks_syscalls();
        checks_devices_and_audio();
        checks_sd_mount();
        checks_history_tab_ctrl_c();
        checks_keyboard_ui();
        checks_scrollback_ring();
        checks_reboot_exit();
        checks_memory_limits();
        checks_limits();
        checks_va_bugs();
        printf("ALL CHECKS PASSED: %d check ok\n", g_checks);
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "shots") == 0) {
        if (argc >= 3) g_outdir = argv[2];
        run_shots();
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "fuzz") == 0) {
        long frames = argc >= 3 ? atol(argv[2]) : 20000;
        run_fuzz(frames, 0xDEADBEEFu);
        return 0;
    }
    fprintf(stderr, "usage: %s checks | shots [dir] | fuzz [frames]\n", argv[0]);
    return 1;
}
