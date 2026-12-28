/*
 * builtins.c - the ewsh 1.0 command set (45+ UNIX-like builtins)
 */
#include "shell_int.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char bi_buf[4096];

/* bounded string copy that always NUL-terminates (avoids strncpy truncation warnings) */
static void copy_cstr(char *dst, size_t cap, const char *src)
{
    size_t n;
    if (cap == 0) return;
    n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* =============================================================== helpers */

void sh_errno_msg(Shell *s, const char *cmd, const char *arg, int rc)
{
    const char *msg;
    switch (rc) {
        case -2:  msg = "No such file or directory"; break;
        case -21: msg = "Is a directory"; break;
        case -20: msg = "Not a directory"; break;
        case -17: msg = "File exists"; break;
        case -39: msg = "Is a directory (use -r)"; break;
        case -19: msg = "SD card not mounted (RAM mode)"; break;
        case -13: msg = "Permission denied"; break;
        case -28: msg = "No space left on device"; break;
        case -22: msg = "Invalid argument"; break;
        case -24: msg = "Too many open files"; break;
        case -9:  msg = "Bad file descriptor"; break;
        case -32: msg = "Broken pipe"; break;
        case -36: msg = "File name too long"; break;
        case -12: msg = "Out of memory"; break;
        case -4:  msg = "File exists"; break;
        case -1:  msg = "Operation not permitted"; break;
        case -5:  msg = "No such device"; break;
        default:  msg = "error"; break;
    }
    if (arg && arg[0]) sh_emitf(s, SH_COL_RED, "%s: %s: %s\n", cmd, arg, msg);
    else sh_emitf(s, SH_COL_RED, "%s: %s\n", cmd, msg);
}

static const char *basename_of(const char *p)
{
    const char *b = p;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return b;
}

static void join_path(char *out, int cap, const char *dir, const char *name)
{
    int dl = (int)strlen(dir);
    if (dl > 0 && dir[dl - 1] == '/') snprintf(out, (size_t)cap, "%s%s", dir, name);
    else snprintf(out, (size_t)cap, "%s/%s", dir, name);
}

/* input sources: file list or stdin */
static int load_source(Shell *s, const char *path, char **out)
{
    if (path) {
        int n = sh_read_file(s, path, bi_buf, (int)sizeof(bi_buf));
        if (n < 0) return n;
        *out = bi_buf;
        return n;
    }
    {
        int n = s->in.len - s->in.pos;
        if (n < 0) n = 0;
        if (n > (int)sizeof(bi_buf) - 1) n = (int)sizeof(bi_buf) - 1;
        if (n > 0) memcpy(bi_buf, s->in.data + s->in.pos, (size_t)n);
        bi_buf[n] = 0;
        s->in.pos = s->in.len;
        *out = bi_buf;
        return n;
    }
}

/* =================================================================== ls */

typedef struct LsEnt {
    char name[VFS_NAME_LEN + 4];
    uint8_t is_dir, is_exec, is_sd;
    int size;
    uint32_t nlink, mtime;
    uint16_t mode;
} LsEnt;

static LsEnt ls_ents[100];
static int ls_n, ls_show_a;

static void ls_cb(void *ud, const char *name, Vnode *node, int is_dir, int is_exec, int size)
{
    LsEnt *e;
    (void)ud;
    if (ls_n >= 100) return;
    if (name[0] == '.' && !ls_show_a) return;
    e = &ls_ents[ls_n++];
    memset(e, 0, sizeof(*e));
    copy_cstr(e->name, sizeof(e->name), name);
    e->is_dir = (uint8_t)is_dir;
    e->is_exec = (uint8_t)is_exec;
    e->is_sd = node == NULL;
    e->size = size;
}

static void ls_add_ent(const char *name, int is_dir)
{
    LsEnt *e;
    if (ls_n >= 100) return;
    e = &ls_ents[ls_n++];
    memset(e, 0, sizeof(*e));
    copy_cstr(e->name, sizeof(e->name), name);
    e->is_dir = (uint8_t)is_dir;
}

static void stat_mode_str(const KStat *st, char *out)
{
    int perm = st->mode;
    out[0] = st->is_dir ? 'd' : (st->is_dev ? 'c' : '-');
    out[1] = (perm & P_IRUSR) ? 'r' : '-';
    out[2] = (perm & P_IWUSR) ? 'w' : '-';
    out[3] = (perm & P_IXUSR) ? 'x' : '-';
    out[4] = (perm & P_IRGRP) ? 'r' : '-';
    out[5] = (perm & P_IWGRP) ? 'w' : '-';
    out[6] = (perm & P_IXGRP) ? 'x' : '-';
    out[7] = (perm & P_IROTH) ? 'r' : '-';
    out[8] = (perm & P_IWOTH) ? 'w' : '-';
    out[9] = (perm & P_IXOTH) ? 'x' : '-';
    out[10] = 0;
}

static int ls_one(Shell *s, const char *arg, int lng, int show_a)
{
    char abs[VFS_PATH_LEN];
    KStat st;
    int rc, i;

    if (vfs_norm(s->k->cwd, arg, abs, (int)sizeof(abs)) < 0) {
        sh_emitf(s, SH_COL_RED, "ls: cannot access '%s': path too long\n", arg);
        return 1;
    }
    rc = ksys_stat(s->k, abs, &st);
    if (rc < 0) {
        sh_emitf(s, SH_COL_RED, "ls: cannot access '%s': No such file or directory\n", arg);
        return 1;
    }
    if (!st.is_dir) {
        if (lng) {
            char mode[12];
            stat_mode_str(&st, mode);
            sh_emitf(s, SH_COL_DEFAULT, "%s %2u %5lu %02lu:%02lu ", mode, (unsigned)st.nlink,
                     (unsigned long)st.size, (unsigned long)(st.mtime / 60000), (unsigned long)((st.mtime / 1000) % 60));
            sh_emit(s, arg, (int)strlen(arg), st.is_exec ? SH_COL_MINT : SH_COL_DEFAULT);
            sh_emit(s, "\n", 1, SH_COL_DEFAULT);
        } else {
            sh_line(s, arg, st.is_exec ? SH_COL_MINT : SH_COL_DEFAULT);
        }
        return 0;
    }

    ls_n = 0;
    ls_show_a = show_a;
    if (show_a) {
        ls_add_ent(".", 1);
        ls_add_ent("..", 1);
    }
    rc = ksys_list(s->k, abs, ls_cb, NULL);
    if (rc == -2) {
        sh_emitf(s, SH_COL_RED, "ls: %s: SD card not mounted (RAM mode)\n", arg);
        return 1;
    }
    if (rc < 0) {
        sh_emitf(s, SH_COL_RED, "ls: cannot open '%s'\n", arg);
        return 1;
    }
    if (!show_a || 1) {
        /* sort only the real entries; keep . and .. at the front */
        int start = show_a ? 2 : 0;
        int j;
        for (i = start + 1; i < ls_n; i++) {
            LsEnt key = ls_ents[i];
            j = i - 1;
            while (j >= start && strcmp(ls_ents[j].name, key.name) > 0) {
                ls_ents[j + 1] = ls_ents[j];
                j--;
            }
            ls_ents[j + 1] = key;
        }
    }
    if (ls_n == 0) return 0;

    if (lng) {
        for (i = 0; i < ls_n; i++) {
            LsEnt *e = &ls_ents[i];
            KStat es;
            char full[VFS_PATH_LEN], mode[12];
            int ok;
            memset(&es, 0, sizeof(es));
            join_path(full, sizeof(full), abs, e->name);
            ok = ksys_stat(s->k, full, &es);
            if (ok < 0 || e->is_sd) {
                memset(&es, 0, sizeof(es));
                es.mode = (uint16_t)(e->is_dir ? (P_IRUSR | P_IWUSR | P_IXUSR | P_IRGRP | P_IXGRP | P_IROTH | P_IXOTH)
                                               : (P_IRUSR | P_IWUSR | P_IRGRP | P_IROTH));
                es.nlink = e->is_dir ? 2 : 1;
                es.size = (uint32_t)e->size;
                es.mtime = s->k->uptime_ms;
                es.is_dir = e->is_dir;
            }
            if (e->is_sd) es.size = (uint32_t)e->size;
            stat_mode_str(&es, mode);
            sh_emitf(s, SH_COL_DEFAULT, "%s %2u %5lu %02lu:%02lu ", mode, (unsigned)es.nlink,
                     (unsigned long)es.size, (unsigned long)(es.mtime / 60000), (unsigned long)((es.mtime / 1000) % 60));
            sh_emit(s, e->name, (int)strlen(e->name),
                    e->is_dir ? SH_COL_CYAN : (e->is_exec ? SH_COL_MINT : SH_COL_DEFAULT));
            sh_emit(s, "\n", 1, SH_COL_DEFAULT);
        }
        return 0;
    }
    /* columns */
    {
        int maxw = 0, cols, idx;
        for (i = 0; i < ls_n; i++) {
            int l = (int)strlen(ls_ents[i].name) + 2;
            if (l > maxw) maxw = l;
        }
        cols = 42 / maxw;
        if (cols < 1) cols = 1;
        for (idx = 0; idx < ls_n; idx++) {
            LsEnt *e = &ls_ents[idx];
            int l = (int)strlen(e->name);
            int col = idx % cols;
            int pad = maxw - l;
            int k;
            sh_emit(s, e->name, l, e->is_dir ? SH_COL_CYAN : (e->is_exec ? SH_COL_MINT : SH_COL_DEFAULT));
            if (col == cols - 1 || idx == ls_n - 1) {
                sh_emit(s, "\n", 1, SH_COL_DEFAULT);
            } else {
                for (k = 0; k < pad; k++) sh_emit(s, " ", 1, SH_COL_DEFAULT);
            }
        }
    }
    return 0;
}

static int bi_ls(Shell *s, int argc, char **argv)
{
    int lng = 0, show_a = 0, i, status = 0, npaths = 0, pidx[8], k;
    for (i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            const char *p = argv[i] + 1;
            while (*p) {
                if (*p == 'l') lng = 1;
                else if (*p == 'a') show_a = 1;
                else if (*p == '1') { /* accepted */ }
                else { sh_emitf(s, SH_COL_RED, "ls: invalid option -- '%c'\n", *p); return 2; }
                p++;
            }
        } else if (npaths < 8) {
            pidx[npaths++] = i;
        }
    }
    if (npaths == 0) return ls_one(s, ".", lng, show_a);
    for (k = 0; k < npaths; k++) {
        if (npaths > 1) sh_emitf(s, SH_COL_DIM, "%s:\n", argv[pidx[k]]);
        status |= ls_one(s, argv[pidx[k]], lng, show_a);
    }
    return status;
}

/* =============================================================== cd/pwd */

static int bi_cd(Shell *s, int argc, char **argv)
{
    char oldbuf[VFS_PATH_LEN];
    const char *target;
    const char *old = sh_getvar(s, "PWD");
    int rc;

    copy_cstr(oldbuf, sizeof(oldbuf), old ? old : OS_HOME_DIR);

    if (argc > 1 && strcmp(argv[1], "-") == 0) {
        target = sh_getvar(s, "OLDPWD");
        if (!target) target = OS_HOME_DIR;
    } else if (argc > 1) {
        target = argv[1];
    } else {
        target = sh_getvar(s, "HOME");
        if (!target) target = OS_HOME_DIR;
    }
    rc = ksys_chdir(s->k, target);
    if (rc < 0) {
        sh_errno_msg(s, "cd", target, rc);
        return 1;
    }
    sh_setvar(s, "OLDPWD", oldbuf, 0);
    sh_setvar(s, "PWD", s->k->cwd, 0);
    if (argc > 1 && strcmp(argv[1], "-") == 0) sh_emitf(s, SH_COL_DEFAULT, "%s\n", s->k->cwd);
    return 0;
}

static int bi_pwd(Shell *s, int argc, char **argv)
{
    (void)argc; (void)argv;
    sh_emitf(s, SH_COL_DEFAULT, "%s\n", s->k->cwd);
    return 0;
}

/* =================================================== file manipulation */

static int bi_mkdir(Shell *s, int argc, char **argv)
{
    int parents = 0, i, status = 0;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0) { parents = 1; continue; }
        if (argv[i][0] == '-' && argv[i][1]) { sh_emitf(s, SH_COL_RED, "mkdir: invalid option %s\n", argv[i]); return 2; }
        {
            int rc = ksys_mkdir(s->k, argv[i], parents);
            if (rc < 0) {
                if (rc == -17) sh_emitf(s, SH_COL_RED, "mkdir: cannot create directory '%s': File exists\n", argv[i]);
                else { sh_errno_msg(s, "mkdir", argv[i], rc); }
                status = 1;
            }
        }
    }
    return status;
}

static int bi_touch(Shell *s, int argc, char **argv)
{
    int i, status = 0;
    if (argc < 2) { sh_emit(s, "touch: missing file operand\n", 28, SH_COL_RED); return 1; }
    for (i = 1; i < argc; i++) {
        int fd = ksys_open(s->k, argv[i], O_WRONLY | O_CREAT | O_APPEND);
        if (fd < 0) { sh_errno_msg(s, "touch", argv[i], fd); status = 1; }
        else ksys_close(s->k, fd);
    }
    return status;
}

static int bi_rm(Shell *s, int argc, char **argv)
{
    int rec = 0, force = 0, i, status = 0;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { i++; break; }
        if (argv[i][0] == '-' && argv[i][1]) {
            const char *p = argv[i] + 1;
            while (*p) {
                if (*p == 'r' || *p == 'R') rec = 1;
                else if (*p == 'f') force = 1;
                else { sh_emitf(s, SH_COL_RED, "rm: invalid option -- '%c'\n", *p); return 2; }
                p++;
            }
            continue;
        }
        break;
    }
    for (; i < argc; i++) {
        int rc = ksys_unlink(s->k, argv[i], rec);
        if (rc < 0) {
            if (force && (rc == -2)) continue;
            if (rc == -39) sh_emitf(s, SH_COL_RED, "rm: cannot remove '%s': Is a directory (try rm -r)\n", argv[i]);
            else if (rc == -4) sh_emitf(s, SH_COL_RED, "rm: refusing to remove '/'\n");
            else sh_errno_msg(s, "rm", argv[i], rc);
            status = 1;
        }
    }
    return status;
}

static int bi_cp(Shell *s, int argc, char **argv)
{
    char dst[VFS_PATH_LEN];
    KStat ss, ds;
    int n;
    if (argc != 3) { sh_emit(s, "cp: usage: cp SRC DST\n", 23, SH_COL_RED); return 1; }
    if (ksys_stat(s->k, argv[1], &ss) < 0) {
        sh_emitf(s, SH_COL_RED, "cp: cannot stat '%s': No such file or directory\n", argv[1]);
        return 1;
    }
    if (ss.is_dir) { sh_emitf(s, SH_COL_RED, "cp: -r not supported: '%s' is a directory\n", argv[1]); return 1; }
    copy_cstr(dst, sizeof(dst), argv[2]);
    if (ksys_stat(s->k, dst, &ds) == 0 && ds.is_dir) {
        join_path(dst, sizeof(dst), argv[2], basename_of(argv[1]));
    }
    n = sh_read_file(s, argv[1], bi_buf, (int)sizeof(bi_buf));
    if (n < 0) { sh_errno_msg(s, "cp", argv[1], n); return 1; }
    n = sh_write_file(s, dst, bi_buf, n, 0);
    if (n < 0) { sh_errno_msg(s, "cp", dst, n); return 1; }
    return 0;
}

static int bi_mv(Shell *s, int argc, char **argv)
{
    char dst[VFS_PATH_LEN];
    KStat ss, ds;
    int rc;
    if (argc != 3) { sh_emit(s, "mv: usage: mv SRC DST\n", 23, SH_COL_RED); return 1; }
    if (ksys_stat(s->k, argv[1], &ss) < 0) {
        sh_emitf(s, SH_COL_RED, "mv: cannot stat '%s': No such file or directory\n", argv[1]);
        return 1;
    }
    if (ss.is_dir) { sh_emitf(s, SH_COL_RED, "mv: cannot move directory '%s'\n", argv[1]); return 1; }
    copy_cstr(dst, sizeof(dst), argv[2]);
    if (ksys_stat(s->k, dst, &ds) == 0 && ds.is_dir) {
        join_path(dst, sizeof(dst), argv[2], basename_of(argv[1]));
    }
    rc = ksys_rename(s->k, argv[1], dst);
    if (rc < 0) { sh_errno_msg(s, "mv", argv[1], rc); return 1; }
    return 0;
}

static int bi_cat(Shell *s, int argc, char **argv)
{
    int i, status = 0;
    if (argc < 2) {
        int rem = s->in.len - s->in.pos;
        if (rem > 0) sh_emit(s, s->in.data + s->in.pos, rem, SH_COL_DEFAULT);
        s->in.pos = s->in.len;
        return 0;
    }
    for (i = 1; i < argc; i++) {
        int fd, n;
        char chunk[128];
        if (strcmp(argv[i], "-") == 0) {
            int rem = s->in.len - s->in.pos;
            if (rem > 0) sh_emit(s, s->in.data + s->in.pos, rem, SH_COL_DEFAULT);
            s->in.pos = s->in.len;
            continue;
        }
        fd = ksys_open(s->k, argv[i], O_RDONLY);
        if (fd < 0) {
            if (fd == -21) sh_emitf(s, SH_COL_RED, "cat: %s: Is a directory\n", argv[i]);
            else sh_errno_msg(s, "cat", argv[i], fd);
            status = 1;
            continue;
        }
        while ((n = ksys_read(s->k, fd, chunk, (int)sizeof(chunk))) > 0)
            sh_emit(s, chunk, n, SH_COL_DEFAULT);
        ksys_close(s->k, fd);
    }
    return status;
}

/* ============================================================ echo/printf */

static int bi_echo(Shell *s, int argc, char **argv)
{
    int no_nl = 0, esc = 0, i = 1, first = 1;
    while (i < argc && argv[i][0] == '-' && argv[i][1]) {
        const char *p = argv[i] + 1;
        int ok = 1;
        while (*p) { if (*p != 'n' && *p != 'e' && *p != 'E') { ok = 0; break; } p++; }
        if (!ok) break;
        p = argv[i] + 1;
        while (*p) { if (*p == 'n') no_nl = 1; else if (*p == 'e') esc = 1; else if (*p == 'E') esc = 0; p++; }
        i++;
    }
    for (; i < argc; i++) {
        const char *p = argv[i];
        if (!first) sh_emit(s, " ", 1, SH_COL_DEFAULT);
        first = 0;
        if (!esc) {
            sh_emit(s, p, (int)strlen(p), SH_COL_DEFAULT);
            continue;
        }
        while (*p) {
            if (*p == '\\' && p[1]) {
                p++;
                switch (*p) {
                    case 'n': sh_emit(s, "\n", 1, SH_COL_DEFAULT); p++; break;
                    case 't': sh_emit(s, "\t", 1, SH_COL_DEFAULT); p++; break;
                    case 'r': sh_emit(s, "\r", 1, SH_COL_DEFAULT); p++; break;
                    case 'a': sh_emit(s, "\a", 1, SH_COL_DEFAULT); p++; break;
                    case 'e': sh_emit(s, "\x1b", 1, SH_COL_DEFAULT); p++; break;
                    case '\\': sh_emit(s, "\\", 1, SH_COL_DEFAULT); p++; break;
                    case 'c': no_nl = 1; p = ""; break;
                    case 'x': {
                        int v = 0, k = 0;
                        p++;
                        while (k < 2 && ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
                            char h = *p;
                            v = v * 16 + ((h >= '0' && h <= '9') ? h - '0' : ((h >= 'a' && h <= 'f') ? h - 'a' + 10 : h - 'A' + 10));
                            p++; k++;
                        }
                        if (k > 0) { char c = (char)v; sh_emit(s, &c, 1, SH_COL_DEFAULT); }
                        break;
                    }
                    default: sh_emit(s, "\\", 1, SH_COL_DEFAULT); break;
                }
                continue;
            }
            sh_emit(s, p, 1, SH_COL_DEFAULT);
            p++;
        }
    }
    if (!no_nl) sh_emit(s, "\n", 1, SH_COL_DEFAULT);
    return 0;
}

static int bi_printf(Shell *s, int argc, char **argv)
{
    const char *fmt;
    int argi = 2, repeat = 1;
    if (argc < 2) { sh_emit(s, "printf: missing format\n", 23, SH_COL_RED); return 1; }
    fmt = argv[1];
    while (repeat) {
        const char *p = fmt;
        int used_any = 0;
        while (*p) {
            if (*p == '\\' && p[1]) {
                p++;
                if (*p == 'n') { sh_emit(s, "\n", 1, SH_COL_DEFAULT); p++; }
                else if (*p == 't') { sh_emit(s, "\t", 1, SH_COL_DEFAULT); p++; }
                else if (*p == 'r') { sh_emit(s, "\r", 1, SH_COL_DEFAULT); p++; }
                else if (*p == '\\') { sh_emit(s, "\\", 1, SH_COL_DEFAULT); p++; }
                else if (*p == 'x') {
                    int v = 0, k = 0;
                    char c;
                    p++;
                    while (k < 2 && ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
                        char h = *p;
                        v = v * 16 + ((h >= '0' && h <= '9') ? h - '0' : ((h >= 'a' && h <= 'f') ? h - 'a' + 10 : h - 'A' + 10));
                        p++; k++;
                    }
                    c = (char)v;
                    if (k > 0) sh_emit(s, &c, 1, SH_COL_DEFAULT);
                } else { sh_emit(s, "\\", 1, SH_COL_DEFAULT); }
                continue;
            }
            if (*p == '%') {
                char spec[16], out[140];
                int sl = 0, n;
                const char *arg;
                char conv;
                p++;
                if (*p == '%') { sh_emit(s, "%", 1, SH_COL_DEFAULT); p++; continue; }
                spec[sl++] = '%';
                while (*p && sl < 10 && strchr("0123456789.-+ #", *p)) spec[sl++] = *p++;
                conv = *p ? *p : 's';
                if (*p) p++;
                spec[sl++] = conv;
                spec[sl] = 0;
                arg = (argi < argc) ? argv[argi++] : "";
                used_any = 1;
                if (conv == 's') n = snprintf(out, sizeof(out), spec, arg);
                else if (conv == 'c') n = snprintf(out, sizeof(out), "%c", arg[0] ? arg[0] : ' ');
                else if (conv == 'd' || conv == 'i') n = snprintf(out, sizeof(out), spec, atoi(arg));
                else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o')
                    n = snprintf(out, sizeof(out), spec, (unsigned int)strtoul(arg, NULL, 0));
                else n = snprintf(out, sizeof(out), "%%%c", conv);
                if (n > 0) sh_emit(s, out, n < (int)sizeof(out) ? n : (int)sizeof(out) - 1, SH_COL_DEFAULT);
                continue;
            }
            sh_emit(s, p, 1, SH_COL_DEFAULT);
            p++;
        }
        if (argi >= argc || !used_any) repeat = 0;
    }
    return 0;
}

/* ================================================================ grep */

static int str_contains_ci(const char *hay, const char *needle, int ci)
{
    int nl = (int)strlen(needle), i;
    if (nl == 0) return 1;
    for (i = 0; hay[i]; i++) {
        int j = 0;
        while (j < nl && hay[i + j]) {
            char a = hay[i + j], b = needle[j];
            if (ci) {
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            }
            if (a != b) break;
            j++;
        }
        if (j == nl) return 1;
    }
    return 0;
}

static int bi_grep(Shell *s, int argc, char **argv)
{
    int f_i = 0, f_n = 0, f_v = 0, f_c = 0, i = 1;
    const char *pat;
    int nfiles, fi, any = 0, status = 1;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            const char *p = argv[i] + 1;
            while (*p) {
                if (*p == 'i') f_i = 1;
                else if (*p == 'n') f_n = 1;
                else if (*p == 'v') f_v = 1;
                else if (*p == 'c') f_c = 1;
                else { sh_emitf(s, SH_COL_RED, "grep: invalid option -- '%c'\n", *p); return 2; }
                p++;
            }
        } else break;
    }
    if (i >= argc) { sh_emit(s, "grep: missing pattern\n", 22, SH_COL_RED); return 2; }
    pat = argv[i++];
    nfiles = argc - i;
    for (fi = 0; fi < (nfiles ? nfiles : 1); fi++) {
        const char *path = nfiles ? argv[i + fi] : NULL;
        char *data;
        int len = load_source(s, path, &data);
        int ln = 0, hits = 0;
        const char *p = data;
        const char *end;
        if (len < 0) { sh_errno_msg(s, "grep", path, len); status = 2; continue; }
        end = data + len;
        while (p < end) {
            const char *nl = p;
            char line[SH_LINE_MAX];
            int ll;
            int match;
            while (nl < end && *nl != '\n') nl++;
            ll = (int)(nl - p);
            if (ll > SH_LINE_MAX - 1) ll = SH_LINE_MAX - 1;
            memcpy(line, p, (size_t)ll);
            line[ll] = 0;
            if (ll > 0 && line[ll - 1] == '\r') line[ll - 1] = 0;
            ln++;
            match = str_contains_ci(line, pat, f_i);
            if (f_v) match = !match;
            if (match) {
                hits++;
                any = 1;
                status = 0;
                if (!f_c) {
                    if (nfiles > 1) sh_emitf(s, SH_COL_DIM, "%s:", path);
                    if (f_n) sh_emitf(s, SH_COL_DIM, "%d:", ln);
                    sh_emit(s, line, (int)strlen(line), SH_COL_DEFAULT);
                    sh_emit(s, "\n", 1, SH_COL_DEFAULT);
                }
            }
            p = nl;
            if (p < end && *p == '\n') p++;
        }
        if (f_c) {
            if (nfiles > 1) sh_emitf(s, SH_COL_DEFAULT, "%s:%d\n", path, hits);
            else sh_emitf(s, SH_COL_DEFAULT, "%d\n", hits);
            if (hits > 0) status = 0;
        }
    }
    return any || status == 2 ? status : 1;
}

/* ======================================================= head / tail / wc */

static int read_lines_arg(Shell *s, int argc, char **argv, int *nlines, int *file_idx)
{
    int i = 1;
    (void)s;
    *nlines = 10;
    *file_idx = -1;
    while (i < argc) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) { *nlines = atoi(argv[i + 1]); i += 2; continue; }
        if (argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9') { *nlines = atoi(argv[i] + 1); i++; continue; }
        *file_idx = i;
        break;
    }
    if (*nlines < 0) *nlines = 0;
    if (*nlines > 200) *nlines = 200;
    return i;
}

static int bi_head(Shell *s, int argc, char **argv)
{
    int n, fidx, len, count = 0;
    char *data;
    const char *p, *end;
    read_lines_arg(s, argc, argv, &n, &fidx);
    len = load_source(s, fidx >= 0 ? argv[fidx] : NULL, &data);
    if (len < 0) { sh_errno_msg(s, "head", argv[fidx], len); return 1; }
    p = data;
    end = data + len;
    while (p < end && count < n) {
        const char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        sh_emit(s, p, (int)(nl - p), SH_COL_DEFAULT);
        sh_emit(s, "\n", 1, SH_COL_DEFAULT);
        count++;
        p = (nl < end) ? nl + 1 : end;
    }
    return 0;
}

static int bi_tail(Shell *s, int argc, char **argv)
{
    int n, fidx, len, total = 0, skip;
    char *data;
    const char *p, *end;
    read_lines_arg(s, argc, argv, &n, &fidx);
    len = load_source(s, fidx >= 0 ? argv[fidx] : NULL, &data);
    if (len < 0) { sh_errno_msg(s, "tail", argv[fidx], len); return 1; }
    p = data;
    end = data + len;
    while (p < end) {
        const char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        total++;
        p = (nl < end) ? nl + 1 : end;
    }
    skip = total - n;
    if (skip < 0) skip = 0;
    total = 0;
    p = data;
    while (p < end) {
        const char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        if (total >= skip) {
            sh_emit(s, p, (int)(nl - p), SH_COL_DEFAULT);
            sh_emit(s, "\n", 1, SH_COL_DEFAULT);
        }
        total++;
        p = (nl < end) ? nl + 1 : end;
    }
    return 0;
}

static int bi_wc(Shell *s, int argc, char **argv)
{
    int f_l = 0, f_w = 0, f_c = 0, i = 1, status = 0;
    for (; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1]) {
            const char *p = argv[i] + 1;
            while (*p) {
                if (*p == 'l') f_l = 1;
                else if (*p == 'w') f_w = 1;
                else if (*p == 'c') f_c = 1;
                else { sh_emitf(s, SH_COL_RED, "wc: invalid option -- '%c'\n", *p); return 2; }
                p++;
            }
        } else break;
    }
    if (!f_l && !f_w && !f_c) { f_l = f_w = f_c = 1; }
    for (;;) {
        const char *path = (i < argc) ? argv[i] : NULL;
        char *data;
        int len = load_source(s, path, &data);
        int l = 0, w = 0, c, inw = 0, k;
        if (len < 0) { sh_errno_msg(s, "wc", path, len); status = 1; }
        else {
            for (k = 0; k < len; k++) {
                char ch = data[k];
                if (ch == '\n') l++;
                if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') inw = 0;
                else if (!inw) { inw = 1; w++; }
            }
            c = len;
            if (f_l) sh_emitf(s, SH_COL_DEFAULT, "%d", l);
            if (f_w) sh_emitf(s, SH_COL_DEFAULT, "%s%d", f_l ? " " : "", w);
            if (f_c) sh_emitf(s, SH_COL_DEFAULT, "%s%d", (f_l || f_w) ? " " : "", c);
            if (path) sh_emitf(s, SH_COL_DIM, " %s", path);
            sh_emit(s, "\n", 1, SH_COL_DEFAULT);
        }
        if (i >= argc) break;
        i++;
    }
    return status;
}

/* ========================================================== sort / uniq */

static const char *slines[96];
static int slens[96];

static int split_lines(char *data, int len)
{
    int n = 0, i = 0;
    while (i < len && n < 96) {
        int start = i;
        while (i < len && data[i] != '\n') i++;
        data[i] = 0;
        slines[n] = data + start;
        slens[n] = i - start;
        n++;
        i++;
    }
    return n;
}

static int bi_sort(Shell *s, int argc, char **argv)
{
    int rev = 0, num = 0, i = 1, n, a, b;
    const char *path = NULL;
    char *data;
    int len;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) rev = 1;
        else if (strcmp(argv[i], "-n") == 0) num = 1;
        else if (argv[i][0] == '-' && argv[i][1]) { sh_emitf(s, SH_COL_RED, "sort: invalid option %s\n", argv[i]); return 2; }
        else { path = argv[i]; break; }
    }
    len = load_source(s, path, &data);
    if (len < 0) { sh_errno_msg(s, "sort", path, len); return 1; }
    n = split_lines(data, len);
    for (a = 1; a < n; a++) {
        const char *key = slines[a];
        for (b = a - 1; b >= 0; b--) {
            int cmp;
            if (num) cmp = atoi(slines[b]) - atoi(key);
            else cmp = strcmp(slines[b], key);
            if (rev) cmp = -cmp;
            if (cmp <= 0) break;
            slines[b + 1] = slines[b];
        }
        slines[b + 1] = key;
    }
    for (a = 0; a < n; a++) {
        sh_emit(s, slines[a], (int)strlen(slines[a]), SH_COL_DEFAULT);
        sh_emit(s, "\n", 1, SH_COL_DEFAULT);
    }
    return 0;
}

static int bi_uniq(Shell *s, int argc, char **argv)
{
    int count = 0, i = 1, n, k;
    const char *path = NULL;
    char *data;
    int len;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0) count = 1;
        else if (argv[i][0] == '-' && argv[i][1]) { sh_emitf(s, SH_COL_RED, "uniq: invalid option %s\n", argv[i]); return 2; }
        else { path = argv[i]; break; }
    }
    len = load_source(s, path, &data);
    if (len < 0) { sh_errno_msg(s, "uniq", path, len); return 1; }
    n = split_lines(data, len);
    k = 0;
    while (k < n) {
        int j = k + 1;
        while (j < n && strcmp(slines[j], slines[k]) == 0) j++;
        if (count) sh_emitf(s, SH_COL_DEFAULT, "%6d %s\n", j - k, slines[k]);
        else sh_emitf(s, SH_COL_DEFAULT, "%s\n", slines[k]);
        k = j;
    }
    return 0;
}

/* ============================================================ seq / expr */

static int bi_seq(Shell *s, int argc, char **argv)
{
    int first = 1, inc = 1, last, i, n;
    if (argc < 2) { sh_emit(s, "seq: missing operand\n", 21, SH_COL_RED); return 1; }
    if (argc == 2) { last = atoi(argv[1]); }
    else if (argc == 3) { first = atoi(argv[1]); last = atoi(argv[2]); }
    else { first = atoi(argv[1]); inc = atoi(argv[2]); last = atoi(argv[3]); }
    if (inc == 0) { sh_emit(s, "seq: increment is 0\n", 20, SH_COL_RED); return 1; }
    n = 0;
    if (inc > 0) for (i = first; i <= last; i += inc) { sh_emitf(s, SH_COL_DEFAULT, "%d\n", i); if (++n > 500) break; }
    else for (i = first; i >= last; i += inc) { sh_emitf(s, SH_COL_DEFAULT, "%d\n", i); if (++n > 500) break; }
    if (n > 500) { sh_emit(s, "seq: too many numbers (max 500)\n", 32, SH_COL_RED); return 1; }
    return 0;
}

static int arith_cmd(Shell *s, int argc, char **argv)
{
    char expr[SH_ARG_LEN];
    int el = 0, i, ok = 1, v;
    for (i = 1; i < argc; i++) {
        int l = (int)strlen(argv[i]);
        if (el > 0 && el < SH_ARG_LEN - 1) expr[el++] = ' ';
        if (el + l >= SH_ARG_LEN - 1) l = SH_ARG_LEN - 1 - el;
        memcpy(expr + el, argv[i], (size_t)l);
        el += l;
    }
    expr[el] = 0;
    if (el == 0) { sh_emitf(s, SH_COL_RED, "%s: missing expression\n", argv[0]); return 2; }
    v = sh_arith(s, expr, &ok);
    if (!ok) { sh_emitf(s, SH_COL_RED, "%s: syntax error in '%s'\n", argv[0], expr); return 2; }
    sh_emitf(s, SH_COL_DEFAULT, "%d\n", v);
    return 0;
}

static int bi_expr(Shell *s, int argc, char **argv) { return arith_cmd(s, argc, argv); }
static int bi_calc(Shell *s, int argc, char **argv) { return arith_cmd(s, argc, argv); }

/* ============================================================ tr / cut */

static int expand_set(const char *spec, char *out, int cap)
{
    int n = 0;
    const char *p = spec;
    while (*p && n < cap - 1) {
        char c;
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') c = '\n';
            else if (*p == 't') c = '\t';
            else if (*p == 'r') c = '\r';
            else c = *p;
            out[n++] = c;
            p++;
            continue;
        }
        if (p[1] == '-' && p[2] && p[2] >= p[0]) {
            char a = p[0], b = p[2];
            char ch;
            for (ch = a; ch <= b && n < cap - 1; ch++) out[n++] = ch;
            p += 3;
            continue;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return n;
}

static int bi_tr(Shell *s, int argc, char **argv)
{
    int del = 0, i = 1, n1, n2 = 0, k;
    char set1[128], set2[128], *data;
    int len;
    const char *path = NULL;
    if (i < argc && strcmp(argv[i], "-d") == 0) { del = 1; i++; }
    if (i >= argc) { sh_emit(s, "tr: missing operand\n", 20, SH_COL_RED); return 1; }
    n1 = expand_set(argv[i], set1, (int)sizeof(set1));
    i++;
    if (!del) {
        if (i >= argc) { sh_emit(s, "tr: missing set2\n", 17, SH_COL_RED); return 1; }
        n2 = expand_set(argv[i], set2, (int)sizeof(set2));
        i++;
    }
    if (i < argc) path = argv[i];
    len = load_source(s, path, &data);
    if (len < 0) { sh_errno_msg(s, "tr", path, len); return 1; }
    {
        char out[96];
        int ol = 0;
        for (k = 0; k < len; k++) {
            char c = data[k];
            int j, found = -1;
            for (j = 0; j < n1; j++) if (set1[j] == c) { found = j; break; }
            if (del) {
                if (found >= 0) continue;
            } else if (found >= 0 && n2 > 0) {
                c = set2[found < n2 ? found : n2 - 1];
            }
            out[ol++] = c;
            if (ol >= (int)sizeof(out)) { sh_emit(s, out, ol, SH_COL_DEFAULT); ol = 0; }
        }
        if (ol > 0) sh_emit(s, out, ol, SH_COL_DEFAULT);
    }
    return 0;
}

typedef struct { int a, b; } Range;

static int parse_ranges(const char *spec, Range *r, int maxr)
{
    int n = 0;
    const char *p = spec;
    while (*p && n < maxr) {
        int a = 0, b = 0, got = 0;
        while (*p >= '0' && *p <= '9') { a = a * 10 + (*p - '0'); p++; got = 1; }
        if (!got) { p++; continue; }
        b = a;
        if (*p == '-') {
            p++;
            if (*p >= '0' && *p <= '9') { b = 0; while (*p >= '0' && *p <= '9') { b = b * 10 + (*p - '0'); p++; } }
            else b = 9999;
        }
        r[n].a = a;
        r[n].b = b;
        n++;
        if (*p == ',') p++;
    }
    return n;
}

static int in_ranges(Range *r, int n, int idx)
{
    int i;
    for (i = 0; i < n; i++) if (idx >= r[i].a && idx <= r[i].b) return 1;
    return 0;
}

static int bi_cut(Shell *s, int argc, char **argv)
{
    char delim = '\t';
    const char *fspec = NULL, *cspec = NULL, *path = NULL;
    int i = 1, len, k;
    Range rf[8], rc[8];
    int nrf = 0, nrc = 0;
    char *data;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) { delim = argv[i + 1][0]; i++; }
        else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) { fspec = argv[i + 1]; i++; }
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) { cspec = argv[i + 1]; i++; }
        else if (argv[i][0] == '-' && argv[i][1]) { sh_emitf(s, SH_COL_RED, "cut: invalid option %s\n", argv[i]); return 2; }
        else { path = argv[i]; break; }
    }
    if (!fspec && !cspec) { sh_emit(s, "cut: must specify -f or -c\n", 26, SH_COL_RED); return 1; }
    if (fspec) nrf = parse_ranges(fspec, rf, 8);
    if (cspec) nrc = parse_ranges(cspec, rc, 8);
    len = load_source(s, path, &data);
    if (len < 0) { sh_errno_msg(s, "cut", path, len); return 1; }
    {
        int p = 0;
        while (p < len) {
            int start = p, end;
            while (p < len && data[p] != '\n') p++;
            end = p;
            if (p < len) p++;
            if (cspec) {
                int pos, firstout = 1;
                for (pos = start; pos < end; pos++) {
                    int cidx = pos - start + 1;
                    if (in_ranges(rc, nrc, cidx)) {
                        if (!firstout) { }
                        sh_emit(s, &data[pos], 1, SH_COL_DEFAULT);
                        firstout = 0;
                    }
                }
                sh_emit(s, "\n", 1, SH_COL_DEFAULT);
            } else {
                int f = 1, fstart = start, firstout = 1;
                int q;
                (void)q;
                for (k = start; k <= end; k++) {
                    if (k == end || data[k] == delim) {
                        if (in_ranges(rf, nrf, f)) {
                            if (!firstout) sh_emit(s, &delim, 1, SH_COL_DEFAULT);
                            sh_emit(s, data + fstart, k - fstart, SH_COL_DEFAULT);
                            firstout = 0;
                        }
                        f++;
                        fstart = k + 1;
                    }
                }
                sh_emit(s, "\n", 1, SH_COL_DEFAULT);
            }
        }
    }
    return 0;
}

/* ============================================================== uname etc */

static int bi_uname(Shell *s, int argc, char **argv)
{
    int a = 0, r = 0, m = 0, n = 0, i;
    if (argc < 2) { sh_line(s, OS_NAME, SH_COL_DEFAULT); return 0; }
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-a") == 0) a = 1;
        else if (strcmp(argv[i], "-r") == 0) r = 1;
        else if (strcmp(argv[i], "-m") == 0) m = 1;
        else if (strcmp(argv[i], "-n") == 0) n = 1;
        else if (strcmp(argv[i], "-s") == 0) { /* default */ }
        else { sh_emitf(s, SH_COL_RED, "uname: invalid option %s\n", argv[i]); return 2; }
    }
    if (a) {
        sh_emitf(s, SH_COL_DEFAULT, "%s %s %s #1 %s %s\n", OS_NAME, OS_HOST_NAME, OS_RELEASE, OS_MACHINE, OS_FULL_NAME);
        return 0;
    }
    if (r) sh_line(s, OS_RELEASE, SH_COL_DEFAULT);
    if (n) sh_line(s, OS_HOST_NAME, SH_COL_DEFAULT);
    if (m) sh_line(s, OS_MACHINE, SH_COL_DEFAULT);
    if (!r && !n && !m) sh_line(s, OS_NAME, SH_COL_DEFAULT);
    return 0;
}

static int bi_whoami(Shell *s, int argc, char **argv)
{
    const char *u = sh_getvar(s, "USER");
    (void)argc; (void)argv;
    sh_line(s, u ? u : OS_USER_NAME, SH_COL_DEFAULT);
    return 0;
}

static int bi_hostname(Shell *s, int argc, char **argv)
{
    const char *h = sh_getvar(s, "HOSTNAME");
    (void)argc; (void)argv;
    sh_line(s, h ? h : OS_HOST_NAME, SH_COL_DEFAULT);
    return 0;
}

static int bi_date(Shell *s, int argc, char **argv)
{
    unsigned long secs = s->k->jiffies / 60;
    (void)argc; (void)argv;
    sh_emitf(s, SH_COL_DEFAULT, "Thu Jan  1 %02lu:%02lu:%02lu UTC 1970\n",
             (secs / 3600) % 24, (secs / 60) % 60, secs % 60);
    return 0;
}

static int bi_uptime(Shell *s, int argc, char **argv)
{
    unsigned long secs = s->k->jiffies / 60;
    (void)argc; (void)argv;
    sh_emitf(s, SH_COL_DEFAULT, "up %lu:%02lu:%02lu, 1 user, %d procs, load 0.00\n",
             secs / 3600, (secs / 60) % 60, secs % 60, kernel_proc_count(s->k));
    return 0;
}

static int bi_free(Shell *s, int argc, char **argv)
{
    int human = 0, i;
    int total = 4096, free_k = kernel_mem_free_kb(s->k), used = total - free_k;
    int ht = VFS_HEAP_SIZE / 1024, hf = kernel_mem_heap_free(s->k) / 1024, hu = ht - hf;
    for (i = 1; i < argc; i++) if (argv[i][0] == '-' && strchr(argv[i], 'h')) human = 1;
    if (human) {
        sh_emitf(s, SH_COL_MINT, "        total    used    free\n");
        sh_emitf(s, SH_COL_DEFAULT, "Mem:   %5dK  %4dK  %4dK\n", total, used, free_k);
        sh_emitf(s, SH_COL_DEFAULT, "Heap:  %5dK  %4dK  %4dK\n", ht, hu, hf);
    } else {
        sh_emitf(s, SH_COL_MINT, "        total   used   free\n");
        sh_emitf(s, SH_COL_DEFAULT, "Mem:   %6d %6d %6d\n", total, used, free_k);
        sh_emitf(s, SH_COL_DEFAULT, "Heap:  %6d %6d %6d\n", ht, hu, hf);
    }
    return 0;
}

static int bi_df(Shell *s, int argc, char **argv)
{
    int hu = kernel_mem_heap_free(s->k) ? s->k->heap_used / 1024 : 0;
    int ht = VFS_HEAP_SIZE / 1024;
    int use = ht > 0 ? hu * 100 / ht : 0;
    (void)argc; (void)argv;
    sh_emitf(s, SH_COL_MINT, "Filesystem  1K-blk  Used  Avail Use%% Mounted\n");
    sh_emitf(s, SH_COL_DEFAULT, "ramfs           %3d  %4d  %5d  %3d%% /\n", ht, hu, ht - hu, use);
    sh_emitf(s, SH_COL_DEFAULT, "procfs            0     0      0    0%% /proc\n");
    sh_emitf(s, SH_COL_DEFAULT, "devfs             0     0      0    0%% /dev\n");
    if (s->k->sd.mounted) sh_emitf(s, SH_COL_DEFAULT, "sd (libfat)       -     -      -    - /sd\n");
    else sh_emitf(s, SH_COL_YELLOW, "sd (libfat)  not mounted (RAM mode)\n");
    return 0;
}

static int bi_ps(Shell *s, int argc, char **argv)
{
    int n;
    (void)argc; (void)argv;
    n = ksys_ps(s->k, bi_buf, (int)sizeof(bi_buf));
    if (n > 0) sh_emit(s, bi_buf, n, SH_COL_DEFAULT);
    return 0;
}

static int bi_top(Shell *s, int argc, char **argv)
{
    Kernel *k = s->k;
    unsigned long secs = k->jiffies / 60;
    int i, running = 0, rdy = 0;
    (void)argc; (void)argv;
    for (i = 0; i < PROC_MAX; i++) {
        if (!k->procs[i].used) continue;
        if (k->procs[i].state == PROC_RUNNING) running++;
        else if (k->procs[i].state == PROC_RUNNABLE) rdy++;
    }
    sh_emitf(s, SH_COL_MINT, "top - up %lu:%02lu:%02lu (snapshot)\n", secs / 3600, (secs / 60) % 60, secs % 60);
    sh_emitf(s, SH_COL_DEFAULT, "Tasks: %d total, %d running, %d runnable\n", kernel_proc_count(k), running, rdy);
    sh_emitf(s, SH_COL_DEFAULT, "CPU: ARM946E-S 67MHz  Mem: %dK free\n", kernel_mem_free_kb(k));
    sh_emitf(s, SH_COL_MINT, "  PID STAT TICKS   MEM CMD\n");
    for (i = 0; i < PROC_MAX; i++) {
        Proc *t = &k->procs[i];
        if (!t->used) continue;
        sh_emitf(s, t->state == PROC_RUNNING ? SH_COL_MINT : SH_COL_DEFAULT,
                 "%c%4u %-4s %5lu %4luK %s\n",
                 t->state == PROC_RUNNING ? '>' : ' ', (unsigned)t->pid,
                 kernel_proc_state_name(t->state), (unsigned long)t->ticks,
                 (unsigned long)(t->mem_bytes / 1024), t->name);
    }
    return 0;
}

static int bi_clear(Shell *s, int argc, char **argv)
{
    (void)argc; (void)argv;
    s->clear_req = 1;
    return 0;
}

static int bi_history(Shell *s, int argc, char **argv)
{
    int i;
    (void)argc; (void)argv;
    for (i = 0; i < s->hist_n; i++) sh_emitf(s, SH_COL_DEFAULT, "%3d  %s\n", i + 1, s->hist[i]);
    return 0;
}

static int bi_help(Shell *s, int argc, char **argv)
{
    const Builtin *b;
    (void)argc; (void)argv;
    sh_emitf(s, SH_COL_MINT, "EUNWOO-OS ewsh 1.0 - %d builtins\n", shell_builtin_count());
    for (b = ew_builtins; b->name; b++) {
        sh_emitf(s, SH_COL_CYAN, "%-9s", b->name);
        sh_emitf(s, SH_COL_DEFAULT, " %s\n", b->desc);
    }
    sh_emit(s, "syntax: var=1 $((1+2)) $(cmd) a|b  >file >>file <file\n", 55, SH_COL_DIM);
    sh_emit(s, "        if/elif/else/fi  for/do/done  while  && || ;\n", 52, SH_COL_DIM);
    return 0;
}

static int bi_man(Shell *s, int argc, char **argv)
{
    const Builtin *b;
    if (argc < 2) { sh_emit(s, "man: usage: man COMMAND\n", 24, SH_COL_RED); return 1; }
    b = sh_find_builtin(argv[1]);
    if (!b) { sh_emitf(s, SH_COL_RED, "man: no manual entry for '%s'\n", argv[1]); return 1; }
    sh_emitf(s, SH_COL_MINT, "NAME\n    %s - %s\nUSAGE\n    %s\n", b->name, b->desc, b->usage);
    return 0;
}

static int bi_which(Shell *s, int argc, char **argv)
{
    int i, status = 0;
    for (i = 1; i < argc; i++) {
        if (sh_find_builtin(argv[i])) sh_emitf(s, SH_COL_DEFAULT, "/bin/%s\n", argv[i]);
        else { sh_emitf(s, SH_COL_RED, "which: no %s in (/bin)\n", argv[i]); status = 1; }
    }
    return status;
}

static int bi_true(Shell *s, int argc, char **argv) { (void)s; (void)argc; (void)argv; return 0; }
static int bi_false(Shell *s, int argc, char **argv) { (void)s; (void)argc; (void)argv; return 1; }

static int bi_sleep(Shell *s, int argc, char **argv)
{
    int sec;
    if (argc < 2) { sh_emit(s, "sleep: missing operand\n", 23, SH_COL_RED); return 1; }
    sec = atoi(argv[1]);
    if (sec < 0) sec = 0;
    if (sec > 5) { sh_emit(s, "sleep: capped at 5s on DSi\n", 28, SH_COL_YELLOW); sec = 5; }
    ksys_sleep(s->k, sec * 1000);
    return 0;
}

static int bi_exit(Shell *s, int argc, char **argv)
{
    s->exit_code = argc > 1 ? atoi(argv[1]) : s->last_status;
    s->should_exit = 1;
    return s->exit_code;
}

static int bi_reboot(Shell *s, int argc, char **argv)
{
    (void)argc; (void)argv;
    s->reboot_req = 1;
    return 0;
}

/* ============================================================== neofetch */

static int bi_neofetch(Shell *s, int argc, char **argv)
{
    Kernel *k = s->k;
    static const char *art[8] = {
        "   ####### ",
        "   ##      ",
        "   ##      ",
        "   #####   ",
        "   ##      ",
        "   ##      ",
        "   ##      ",
        "   ####### "
    };
    char lines[16][40];
    int nl = 0, i, gold = k->gold_mode;
    int art_c = gold ? SH_COL_GOLD : SH_COL_MINT;
    unsigned long secs = k->jiffies / 60;
    int heapf = kernel_mem_heap_free(k) / 1024;

    (void)argc; (void)argv;
    snprintf(lines[nl++], 40, "eunwoo@dsi");
    snprintf(lines[nl++], 40, "----------");
    snprintf(lines[nl++], 40, "OS: EUNWOO-OS DS %s", OS_VERSION_STR);
    snprintf(lines[nl++], 40, "Kernel: fuzix/xv6-inspired");
    snprintf(lines[nl++], 40, "  no-MMU microkernel (C)");
    snprintf(lines[nl++], 40, "Uptime: %lu min %lu sec", (secs / 60), secs % 60);
    snprintf(lines[nl++], 40, "Procs: %d  Syscalls: %lu", kernel_proc_count(k), (unsigned long)k->sc_total);
    snprintf(lines[nl++], 40, "Shell: ewsh 1.0");
    snprintf(lines[nl++], 40, "Display: 256x192 x2 tty");
    snprintf(lines[nl++], 40, "CPU: ARM946E-S @ 67MHz");
    snprintf(lines[nl++], 40, "Memory: %dK free / 4096K", heapf + 1536);
    snprintf(lines[nl++], 40, "Heap: %dK / 48K ramfs", heapf);
    snprintf(lines[nl++], 40, "SD: %s", k->sd.mounted ? "mounted (libfat)" : "RAM mode");
    snprintf(lines[nl++], 40, "Theme: %s", gold ? "gold 420" : "mint tieut");
    snprintf(lines[nl++], 40, "Inodes: %d / 128", VFS_MAX_NODES);

    for (i = 0; i < nl; i++) {
        if (i < 8) sh_emit(s, art[i], (int)strlen(art[i]), art_c);
        else sh_emit(s, "           ", 11, art_c);
        if (i < nl) {
            if (i == 0) sh_line(s, lines[i], gold ? SH_COL_GOLD : SH_COL_MINT);
            else if (i == 1) sh_line(s, lines[i], SH_COL_DIM);
            else {
                /* key cyan, value default: print whole line default except first token */
                const char *c = strchr(lines[i], ':');
                if (c) {
                    sh_emit(s, lines[i], (int)(c - lines[i] + 1), SH_COL_CYAN);
                    sh_line(s, c + 1, SH_COL_DEFAULT);
                } else {
                    sh_line(s, lines[i], SH_COL_DEFAULT);
                }
            }
        }
    }
    return 0;
}

/* ============================================================== hexdump */

static int do_hexdump(Shell *s, int argc, char **argv)
{
    const char *path = NULL;
    char *data;
    int len, i = 1, off = 0;
    if (i < argc && (strcmp(argv[i], "-C") == 0 || strcmp(argv[i], "-g1") == 0)) i++;
    if (i < argc) path = argv[i];
    len = load_source(s, path, &data);
    if (len < 0) { sh_errno_msg(s, argv[0], path, len); return 1; }
    if (len > 512) len = 512;
    while (off < len) {
        int k, n = len - off < 8 ? len - off : 8;
        char hex[40], asc[12];
        int hl = 0;
        hl += snprintf(hex + hl, sizeof(hex) - (size_t)hl, "%08x: ", off);
        for (k = 0; k < 8; k++) {
            if (k < n) hl += snprintf(hex + hl, sizeof(hex) - (size_t)hl, "%02x ", (unsigned char)data[off + k]);
            else hl += snprintf(hex + hl, sizeof(hex) - (size_t)hl, "   ");
        }
        for (k = 0; k < n; k++) {
            unsigned char ch = (unsigned char)data[off + k];
            asc[k] = (ch >= 32 && ch < 127) ? (char)ch : '.';
        }
        asc[n] = 0;
        sh_emit(s, hex, hl, SH_COL_MINT);
        sh_line(s, asc, SH_COL_DEFAULT);
        off += 8;
    }
    return 0;
}

static int bi_hexdump(Shell *s, int argc, char **argv) { return do_hexdump(s, argc, argv); }
static int bi_xxd(Shell *s, int argc, char **argv) { return do_hexdump(s, argc, argv); }

/* ================================================================== beep */

static int bi_beep(Shell *s, int argc, char **argv)
{
    int ms = 200, rc;
    if (argc < 2) { sh_emit(s, "beep: usage: beep 440|C4 [ms]\n", 30, SH_COL_RED); return 1; }
    if (argc > 2) ms = atoi(argv[2]);
    if (argv[1][0] >= '0' && argv[1][0] <= '9') {
        int f = atoi(argv[1]);
        rc = ksys_beep(s->k, f, ms);
    } else {
        rc = kernel_beep_note(s->k, argv[1], ms);
        if (rc < 0) { sh_emitf(s, SH_COL_RED, "beep: unknown note '%s'\n", argv[1]); return 1; }
    }
    if (rc < 0) { sh_emit(s, "beep: audio queue full\n", 23, SH_COL_RED); return 1; }
    return 0;
}

/* ================================================================ trevor */

static int bi_trevor(Shell *s, int argc, char **argv)
{
    int a = s->k->gold_mode ? SH_COL_GOLD : SH_COL_MINT;
    (void)argc; (void)argv;
    sh_line(s, "    .-----------------.", a);
    sh_emitf(s, a, "    |  %s  hi, eunwoo! |\n", "####");
    sh_line(s, "    |  ##             |", a);
    sh_line(s, "    |  #####  (^_^)   |", a);
    sh_line(s, "    |  ##             |", a);
    sh_line(s, "    |  ####   tieut!  |", a);
    sh_line(s, "    '-----------------'", a);
    sh_line(s, "       - trevor, pickle mint", SH_COL_DIM);
    return 0;
}

/* ================================================================== 420 */

static int bi_420(Shell *s, int argc, char **argv)
{
    static const char *notes[7] = { "C5", "E5", "G5", "C6", "E6", "G6", "C7" };
    int i;
    (void)argc; (void)argv;
    s->k->gold_mode = !s->k->gold_mode;
    if (s->k->gold_mode) {
        sh_emit(s, "\n", 1, SH_COL_GOLD);
        sh_line(s, "  * 4 2 0  GOLD MODE ON *", SH_COL_GOLD);
        sh_line(s, "  terminal accent -> GOLD", SH_COL_GOLD);
        for (i = 0; i < 7; i++) kernel_beep_note(s->k, notes[i], 90);
    } else {
        sh_line(s, "  420 gold mode OFF - back to mint", SH_COL_MINT);
    }
    return 0;
}

/* ========================================================== env / alias */

static int bi_env(Shell *s, int argc, char **argv)
{
    int i, j;
    (void)argc; (void)argv;
    /* print exported variables sorted by name (insertion sort on index array) */
    {
        int order[SH_VARS], n = 0;
        for (i = 0; i < SH_VARS; i++) if (s->vars[i].used && s->vars[i].exported) order[n++] = i;
        for (i = 1; i < n; i++) {
            int key = order[i];
            for (j = i - 1; j >= 0 && strcmp(s->vars[order[j]].name, s->vars[key].name) > 0; j--)
                order[j + 1] = order[j];
            order[j + 1] = key;
        }
        for (i = 0; i < n; i++) {
            ShVar *v = &s->vars[order[i]];
            sh_emitf(s, SH_COL_CYAN, "%s=", v->name);
            sh_line(s, v->val, SH_COL_DEFAULT);
        }
    }
    return 0;
}

static int bi_export(Shell *s, int argc, char **argv)
{
    int i;
    if (argc < 2) return bi_env(s, argc, argv);
    for (i = 1; i < argc; i++) {
        int eq = 0;
        if (sh_is_assignment(argv[i], &eq)) {
            char name[SH_VAR_NAME];
            int nl = eq < SH_VAR_NAME - 1 ? eq : SH_VAR_NAME - 1;
            memcpy(name, argv[i], (size_t)nl);
            name[nl] = 0;
            sh_setvar(s, name, argv[i] + eq + 1, 1);
        } else {
            const char *v = sh_getvar(s, argv[i]);
            sh_setvar(s, argv[i], v ? v : "", 1);
        }
    }
    return 0;
}

static int bi_unset(Shell *s, int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) sh_unset(s, argv[i]);
    return 0;
}

static int bi_alias(Shell *s, int argc, char **argv)
{
    int i, j;
    if (argc < 2) {
        for (i = 0; i < SH_ALIASES; i++) {
            if (s->aliases[i].used)
                sh_emitf(s, SH_COL_CYAN, "alias %s=", s->aliases[i].name), sh_emitf(s, SH_COL_DEFAULT, "'%s'\n", s->aliases[i].val);
        }
        return 0;
    }
    for (i = 1; i < argc; i++) {
        int eq = 0;
        if (!sh_is_assignment(argv[i], &eq)) {
            /* show one alias */
            for (j = 0; j < SH_ALIASES; j++)
                if (s->aliases[j].used && strcmp(s->aliases[j].name, argv[i]) == 0) {
                    sh_emitf(s, SH_COL_DEFAULT, "%s='%s'\n", s->aliases[j].name, s->aliases[j].val);
                    break;
                }
            continue;
        }
        {
            char name[16], val[80];
            int nl = eq < 15 ? eq : 15;
            int vlen = (int)strlen(argv[i] + eq + 1);
            memcpy(name, argv[i], (size_t)nl);
            name[nl] = 0;
            copy_cstr(val, sizeof(val), argv[i] + eq + 1);
            if (vlen > (int)strlen(val)) vlen = (int)strlen(val);
            if (vlen >= 2 && ((val[0] == '\'' && val[vlen - 1] == '\'') || (val[0] == '"' && val[vlen - 1] == '"'))) {
                val[vlen - 1] = 0;
                memmove(val, val + 1, (size_t)vlen - 1);
            }
            {
                int slot = -1;
                for (j = 0; j < SH_ALIASES; j++) {
                    if (s->aliases[j].used && strcmp(s->aliases[j].name, name) == 0) { slot = j; break; }
                    if (!s->aliases[j].used && slot < 0) slot = j;
                }
                if (slot < 0) { sh_emit(s, "alias: table full (max 16)\n", 27, SH_COL_RED); return 1; }
                memset(&s->aliases[slot], 0, sizeof(ShAlias));
                copy_cstr(s->aliases[slot].name, sizeof(s->aliases[slot].name), name);
                copy_cstr(s->aliases[slot].val, sizeof(s->aliases[slot].val), val);
                s->aliases[slot].used = 1;
            }
        }
    }
    return 0;
}

static int bi_unalias(Shell *s, int argc, char **argv)
{
    int i, j, status = 0;
    for (i = 1; i < argc; i++) {
        int found = 0;
        for (j = 0; j < SH_ALIASES; j++) {
            if (s->aliases[j].used && strcmp(s->aliases[j].name, argv[i]) == 0) {
                s->aliases[j].used = 0;
                found = 1;
            }
        }
        if (!found) { sh_emitf(s, SH_COL_RED, "unalias: %s: not found\n", argv[i]); status = 1; }
    }
    return status;
}

/* ======================================================== syscalls/strace */

static int bi_syscalls(Shell *s, int argc, char **argv)
{
    int n;
    if (argc > 1 && strcmp(argv[1], "reset") == 0) {
        int i;
        for (i = 0; i < SYSCALL_MAX; i++) { s->k->sc_calls[i] = 0; s->k->sc_errors[i] = 0; }
        s->k->sc_total = 0;
        sh_emit(s, "syscalls: counters reset\n", 25, SH_COL_DIM);
        return 0;
    }
    n = sh_read_file(s, "/proc/syscalls", bi_buf, (int)sizeof(bi_buf));
    if (n < 0) { sh_errno_msg(s, "syscalls", "/proc/syscalls", n); return 1; }
    sh_emit(s, bi_buf, n, SH_COL_DEFAULT);
    return 0;
}

static int bi_strace(Shell *s, int argc, char **argv)
{
    Kernel *k = s->k;
    if (argc > 1 && strcmp(argv[1], "on") == 0) {
        k->strace_on = 1;
        k->trace_head = 0;
        k->trace_count = 0;
        sh_emit(s, "strace: ON (ring buffer 32 entries)\n", 35, SH_COL_MINT);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "off") == 0) {
        k->strace_on = 0;
        sh_line(s, "strace: OFF", SH_COL_DIM);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "clear") == 0) {
        k->trace_head = 0;
        k->trace_count = 0;
        return 0;
    }
    if (k->trace_count == 0) {
        sh_emit(s, "strace: no trace yet (try 'strace on')\n", 39, SH_COL_DIM);
        return 0;
    }
    sh_emitf(s, SH_COL_MINT, "  #  PID SYSCALL         RET\n");
    {
        int i;
        for (i = 0; i < k->trace_count; i++) {
            SysTrace *t = &k->trace[(k->trace_head + i) % STRACE_MAX];
            sh_emitf(s, t->ret < 0 ? SH_COL_RED : SH_COL_DEFAULT, "%3d %4u %-15s %d\n",
                     i + 1, (unsigned)t->pid, kernel_syscall_name(t->nr), (int)t->ret);
        }
    }
    return 0;
}

/* ============================================================== scripts */

static int bi_sh(Shell *s, int argc, char **argv)
{
    if (argc < 2) { sh_emitf(s, SH_COL_RED, "%s: usage: %s FILE [args] | -c 'cmd'\n", argv[0], argv[0]); return 2; }
    if (strcmp(argv[1], "-c") == 0) {
        int st;
        if (argc < 3) { sh_emitf(s, SH_COL_RED, "%s: -c needs a command string\n", argv[0]); return 2; }
        if (sh_push_args(s, argc - 3, argv + 3) < 0) return 1;
        s->func_depth++;
        st = sh_run_text_slot(s, argv[2], (int)strlen(argv[2]));
        s->func_depth--;
        sh_pop_args(s);
        return st;
    }
    return sh_run_script_file(s, argv[1], argc - 2, argv + 2);
}

static int bi_source(Shell *s, int argc, char **argv)
{
    if (argc < 2) { sh_emit(s, "source: usage: source FILE\n", 27, SH_COL_RED); return 2; }
    return sh_run_script_file(s, argv[1], argc - 2, argv + 2);
}

/* ============================================================ test / [ */

static int test_unary(Shell *s, const char *op, const char *arg)
{
    KStat st;
    if (op[0] == '-' && op[1] && !op[2]) {
        int rc = ksys_stat(s->k, arg, &st);
        switch (op[1]) {
            case 'f': return rc == 0 && !st.is_dir;
            case 'd': return rc == 0 && st.is_dir;
            case 'e': return rc == 0;
            case 'x': return rc == 0 && st.is_exec;
            case 's': return rc == 0 && st.size > 0;
            case 'z': return arg[0] == 0;
            case 'n': return arg[0] != 0;
            default: break;
        }
    }
    return -1;
}

static int bi_test(Shell *s, int argc, char **argv)
{
    int n = argc - 1, i = 1, neg = 0, res = 0;
    if (strcmp(argv[0], "[") == 0) {
        if (n < 1 || strcmp(argv[argc - 1], "]") != 0) {
            sh_emit(s, "[: missing ]\n", 13, SH_COL_RED);
            return 2;
        }
        n--;
    }
    if (n <= 0) return 1;
    if (n > 0 && strcmp(argv[i], "!") == 0) { neg = 1; i++; n--; }
    if (n == 1) {
        if (argv[i][0] == '-') {
            int r = test_unary(s, argv[i], "");
            if (r >= 0) res = r;
            else res = argv[i][0] != 0;
        } else res = argv[i][0] != 0;
    } else if (n == 2) {
        const char *a = argv[i], *b = argv[i + 1];
        if (a[0] == '-' && a[1] && !a[2]) {
            int r = test_unary(s, a, b);
            res = r >= 0 ? r : 0;
        } else {
            res = 1;
        }
    } else if (n == 3) {
        const char *a = argv[i], *op = argv[i + 1], *b = argv[i + 2];
        if (strcmp(op, "=") == 0 || strcmp(op, "==") == 0) res = strcmp(a, b) == 0;
        else if (strcmp(op, "!=") == 0) res = strcmp(a, b) != 0;
        else if (strcmp(op, "-eq") == 0) res = atoi(a) == atoi(b);
        else if (strcmp(op, "-ne") == 0) res = atoi(a) != atoi(b);
        else if (strcmp(op, "-lt") == 0) res = atoi(a) < atoi(b);
        else if (strcmp(op, "-le") == 0) res = atoi(a) <= atoi(b);
        else if (strcmp(op, "-gt") == 0) res = atoi(a) > atoi(b);
        else if (strcmp(op, "-ge") == 0) res = atoi(a) >= atoi(b);
        else res = 0;
    } else {
        sh_emit(s, "test: too many arguments\n", 26, SH_COL_RED);
        return 2;
    }
    if (neg) res = !res;
    return res ? 0 : 1;
}

/* ============================================================ table */

const Builtin ew_builtins[] = {
    { "ls",        bi_ls,        "list directory contents",        "ls [-l] [-a] [path]" },
    { "cd",        bi_cd,        "change directory",               "cd [dir|-]" },
    { "pwd",       bi_pwd,       "print working directory",        "pwd" },
    { "mkdir",     bi_mkdir,     "create directories",             "mkdir [-p] dir..." },
    { "touch",     bi_touch,     "create empty file / update time","touch file..." },
    { "rm",        bi_rm,        "remove files or directories",    "rm [-r] [-f] path..." },
    { "cp",        bi_cp,        "copy a file",                    "cp SRC DST" },
    { "mv",        bi_mv,        "move / rename a file",           "mv SRC DST" },
    { "cat",       bi_cat,       "print file contents",            "cat [file...]" },
    { "echo",      bi_echo,      "print arguments",                "echo [-n] [-e] text..." },
    { "printf",    bi_printf,    "formatted print",                "printf FORMAT [args]" },
    { "grep",      bi_grep,      "search text lines",              "grep [-i] [-n] [-v] [-c] PAT [file]" },
    { "head",      bi_head,      "first N lines (default 10)",     "head [-n N] [file]" },
    { "tail",      bi_tail,      "last N lines (default 10)",      "tail [-n N] [file]" },
    { "wc",        bi_wc,        "count lines, words, bytes",      "wc [-l] [-w] [-c] [file]" },
    { "sort",      bi_sort,      "sort lines",                     "sort [-r] [-n] [file]" },
    { "uniq",      bi_uniq,      "drop adjacent duplicate lines",  "uniq [-c] [file]" },
    { "seq",       bi_seq,       "print a number sequence",        "seq LAST | FIRST LAST | A INC B" },
    { "expr",      bi_expr,      "evaluate an integer expression", "expr 2 + 3 * 4" },
    { "tr",        bi_tr,        "translate or delete characters", "tr [-d] SET1 [SET2]" },
    { "cut",       bi_cut,       "select fields or characters",    "cut -d D -f LIST | cut -c LIST" },
    { "uname",     bi_uname,     "system information",             "uname [-a] [-r] [-m] [-n]" },
    { "whoami",    bi_whoami,    "print current user",             "whoami" },
    { "hostname",  bi_hostname,  "print host name",                "hostname" },
    { "date",      bi_date,      "print boot clock date",          "date" },
    { "uptime",    bi_uptime,    "show uptime and load",           "uptime" },
    { "free",      bi_free,      "show memory usage",              "free [-h]" },
    { "df",        bi_df,        "show filesystem usage",          "df" },
    { "ps",        bi_ps,        "list processes (proc[])",        "ps" },
    { "top",       bi_top,       "process snapshot",               "top" },
    { "clear",     bi_clear,     "clear the terminal screen",      "clear" },
    { "history",   bi_history,   "show command history",           "history" },
    { "help",      bi_help,      "list all builtins",              "help" },
    { "man",       bi_man,       "brief manual for a builtin",     "man COMMAND" },
    { "which",     bi_which,     "locate a builtin command",       "which COMMAND" },
    { "true",      bi_true,      "return success",                 "true" },
    { "false",     bi_false,     "return failure",                 "false" },
    { "sleep",     bi_sleep,     "sleep N seconds (max 5)",        "sleep N" },
    { "exit",      bi_exit,      "log out of ewsh",                "exit [code]" },
    { "reboot",    bi_reboot,    "soft reboot the OS",             "reboot" },
    { "neofetch",  bi_neofetch,  "mint tieut ASCII + live specs",  "neofetch" },
    { "hexdump",   bi_hexdump,   "hex + ASCII dump of a file",     "hexdump [-C] [file]" },
    { "xxd",       bi_xxd,       "hex dump of a file",             "xxd [file]" },
    { "beep",      bi_beep,      "play a DS PSG tone",             "beep 440|C4 [ms]" },
    { "calc",      bi_calc,      "calculator",                     "calc 2 * (3 + 4)" },
    { "trevor",    bi_trevor,    "trevor says hi",                 "trevor" },
    { "420",       bi_420,       "toggle GOLD terminal mode",      "420" },
    { "env",       bi_env,       "print exported variables",       "env" },
    { "export",    bi_export,    "export a variable",              "export NAME=value" },
    { "unset",     bi_unset,     "remove a variable",              "unset NAME" },
    { "alias",     bi_alias,     "define or list aliases",         "alias [name='value']" },
    { "unalias",   bi_unalias,   "remove an alias",                "unalias name" },
    { "sh",        bi_sh,        "run a script file",              "sh FILE [args] | sh -c 'cmd'" },
    { "bash",      bi_sh,        "run a script file (alias sh)",   "bash FILE [args] | bash -c 'cmd'" },
    { "source",    bi_source,    "run a script in this shell",     "source FILE" },
    { ".",         bi_source,    "same as source",                 ". FILE" },
    { "syscalls",  bi_syscalls,  "show /proc/syscalls counters",   "syscalls [reset]" },
    { "strace",    bi_strace,    "trace syscalls (ring 32)",       "strace [on|off|clear]" },
    { "test",      bi_test,      "evaluate a condition",           "test -f FILE | a -eq b | s = s" },
    { "[",         bi_test,      "same as test, with closing ]",   "[ -f FILE ]" },
    { NULL, NULL, NULL, NULL }
};

const Builtin *sh_find_builtin(const char *name)
{
    const Builtin *b;
    for (b = ew_builtins; b->name; b++) {
        if (strcmp(b->name, name) == 0) return b;
    }
    return NULL;
}
