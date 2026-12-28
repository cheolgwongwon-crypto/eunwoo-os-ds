/*
 * os.c - EUNWOO-OS DS desktop: top TTY console + bottom touch QWERTY+SYM
 *        keyboard, Linux-style boot sequence, prompt/line editing,
 *        TAB completion, history, scrollback, 420 gold theme.
 */
#include "os.h"
#include "shell_int.h"

#include <stdio.h>
#include <string.h>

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

/* =============================================================== palette */

typedef struct Palette {
    uint16_t bg;
    uint16_t stat_bg;
    uint16_t stat_fg;
    uint16_t stat_dim;
    uint16_t stat_line;
    uint16_t accent;
    uint16_t kb_bg;
    uint16_t col[12];      /* SH_COL_* */
} Palette;

static Palette pal_mint, pal_gold;
static int pal_ready = 0;

static void palettes_init(void)
{
    int i;
    if (pal_ready) return;
    pal_ready = 1;

    memset(&pal_mint, 0, sizeof(pal_mint));
    pal_mint.bg       = PIX15(1, 3, 4);
    pal_mint.stat_bg  = PIX15(3, 11, 9);
    pal_mint.stat_fg  = PIX15(27, 31, 29);
    pal_mint.stat_dim = PIX15(14, 24, 20);
    pal_mint.stat_line = PIX15(8, 29, 20);
    pal_mint.accent   = PIX15(8, 29, 20);
    pal_mint.kb_bg    = PIX15(1, 2, 4);
    pal_mint.col[SH_COL_DEFAULT] = PIX15(28, 31, 29);
    pal_mint.col[SH_COL_MINT]    = PIX15(8, 29, 20);
    pal_mint.col[SH_COL_CYAN]    = PIX15(10, 27, 31);
    pal_mint.col[SH_COL_BLUE]    = PIX15(14, 21, 31);
    pal_mint.col[SH_COL_GREEN]   = PIX15(14, 29, 14);
    pal_mint.col[SH_COL_RED]     = PIX15(31, 14, 13);
    pal_mint.col[SH_COL_YELLOW]  = PIX15(31, 28, 10);
    pal_mint.col[SH_COL_GOLD]    = PIX15(31, 24, 4);
    pal_mint.col[SH_COL_DIM]     = PIX15(13, 19, 21);
    pal_mint.col[SH_COL_WHITE]   = PIX15(31, 31, 31);
    pal_mint.col[SH_COL_MAGENTA] = PIX15(29, 15, 29);

    memset(&pal_gold, 0, sizeof(pal_gold));
    pal_gold.bg        = PIX15(4, 2, 1);
    pal_gold.stat_bg   = PIX15(16, 10, 1);
    pal_gold.stat_fg   = PIX15(31, 30, 25);
    pal_gold.stat_dim  = PIX15(24, 18, 8);
    pal_gold.stat_line = PIX15(31, 23, 5);
    pal_gold.accent    = PIX15(31, 23, 5);
    pal_gold.kb_bg     = PIX15(3, 2, 1);
    pal_gold.col[SH_COL_DEFAULT] = PIX15(31, 30, 24);
    pal_gold.col[SH_COL_MINT]    = PIX15(31, 23, 5);
    pal_gold.col[SH_COL_CYAN]    = PIX15(31, 21, 10);
    pal_gold.col[SH_COL_BLUE]    = PIX15(29, 18, 12);
    pal_gold.col[SH_COL_GREEN]   = PIX15(26, 29, 10);
    pal_gold.col[SH_COL_RED]     = PIX15(31, 11, 8);
    pal_gold.col[SH_COL_YELLOW]  = PIX15(31, 28, 8);
    pal_gold.col[SH_COL_GOLD]    = PIX15(31, 24, 4);
    pal_gold.col[SH_COL_DIM]     = PIX15(20, 16, 9);
    pal_gold.col[SH_COL_WHITE]   = PIX15(31, 31, 26);
    pal_gold.col[SH_COL_MAGENTA] = PIX15(31, 18, 24);
    (void)i;
}

static const Palette *active_pal(const Os *os)
{
    return os->k.gold_mode ? &pal_gold : &pal_mint;
}

/* =============================================================== console */

static OsLine *ring_line(Os *os, int idx)
{
    return &os->lines[(os->con_first + idx) % CON_LINES];
}

static const OsLine *ring_line_c(const Os *os, int idx)
{
    return &os->lines[(os->con_first + idx) % CON_LINES];
}

static void line_reset(OsLine *l)
{
    l->len = 0;
}

static void con_clear(Os *os)
{
    os->con_first = 0;
    os->con_n = 1;
    line_reset(&os->lines[0]);
    os->cur_len = 0;
    os->cur_col = 0;
    os->scroll = 0;
}

static void con_newline(Os *os)
{
    int last;
    if (os->con_n < CON_LINES) {
        last = os->con_n;
        os->con_n++;
    } else {
        os->con_first = (os->con_first + 1) % CON_LINES;
        last = CON_LINES - 1;
    }
    line_reset(ring_line(os, last));
    os->cur_len = 0;
    os->cur_col = 0;
}

static void con_putc_col(Os *os, char c, int col)
{
    OsLine *l;
    if (c == '\n') { con_newline(os); return; }
    if (c == '\r') return;
    if (c == '\t') {
        int k;
        for (k = 0; k < 2; k++) con_putc_col(os, ' ', col);
        return;
    }
    if (c == '\x1b' || c == '\a') return;
    if (os->cur_col >= CON_COLS) con_newline(os);
    l = ring_line(os, os->con_n - 1);
    l->ch[os->cur_len] = c;
    l->col[os->cur_len] = (uint8_t)(col < 0 || col > 11 ? 0 : col);
    os->cur_len++;
    os->cur_col++;
    l->len = (uint8_t)os->cur_len;
}

static void con_puts_col(Os *os, const char *txt, int len, int col)
{
    int i;
    if (len < 0) len = (int)strlen(txt);
    for (i = 0; i < len; i++) con_putc_col(os, txt[i], col);
}

static void console_out_cb(void *ud, const char *text, int len, int color)
{
    Os *os = (Os *)ud;
    con_puts_col(os, text, len, color);
}

/* drop console lines after target (keep target lines) for prompt redraw */
static void con_truncate(Os *os, int keep_n)
{
    if (keep_n < 1) keep_n = 1;
    if (keep_n > os->con_n) keep_n = os->con_n;
    if (keep_n > CON_LINES) keep_n = CON_LINES;
    os->con_n = keep_n;
    {
        OsLine *l = ring_line(os, os->con_n - 1);
        l->len = 0;
    }
    os->cur_len = 0;
    os->cur_col = 0;
}

/* ========================================================== prompt/input */

static void cwd_display(const Os *os, char *out, int cap)
{
    const char *cwd = os->k.cwd;
    const char *home = OS_HOME_DIR;
    int hl = (int)strlen(home);
    if (strcmp(cwd, home) == 0) { copy_cstr(out, (size_t)cap, "~"); return; }
    if (strncmp(cwd, home, (size_t)hl) == 0 && cwd[hl] == '/') {
        snprintf(out, (size_t)cap, "~%s", cwd + hl);
        return;
    }
    copy_cstr(out, (size_t)cap, cwd);
}

static void emit_prompt(Os *os)
{
    const Palette *p = active_pal(os);
    char cw[VFS_PATH_LEN + 2];
    cwd_display(os, cw, (int)sizeof(cw));
    con_puts_col(os, "eunwoo@dsi", 10, SH_COL_MINT);
    con_puts_col(os, ":", 1, SH_COL_DEFAULT);
    con_puts_col(os, cw, (int)strlen(cw), SH_COL_CYAN);
    con_puts_col(os, "$ ", 2, SH_COL_DEFAULT);
    (void)p;
}

static void redraw_input(Os *os)
{
    con_truncate(os, os->prompt_line_n);
    emit_prompt(os);
    con_puts_col(os, os->line, os->line_len, SH_COL_DEFAULT);
}

static void start_prompt(Os *os)
{
    if (os->cur_len > 0) con_newline(os);
    os->prompt_line_n = os->con_n;
    os->line_len = 0;
    os->line[0] = 0;
    os->hist_idx = -1;
    emit_prompt(os);
}

static void input_insert(Os *os, char c)
{
    if (c == '\n') return;
    if (os->line_len >= OS_LINE_MAX - 1) return;
    os->line[os->line_len++] = c;
    os->line[os->line_len] = 0;
    redraw_input(os);
}

static void input_insert_str(Os *os, const char *str)
{
    int i;
    for (i = 0; str[i]; i++) {
        if (os->line_len >= OS_LINE_MAX - 1) break;
        os->line[os->line_len++] = str[i];
    }
    os->line[os->line_len] = 0;
    redraw_input(os);
}

static void input_backspace(Os *os)
{
    if (os->line_len <= 0) return;
    os->line[--os->line_len] = 0;
    redraw_input(os);
}

static void hist_move(Os *os, int delta)
{
    Shell *sh = &os->sh;
    if (sh->hist_n == 0) return;
    if (os->hist_idx < 0) {
        if (delta > 0) return;
        copy_cstr(os->hist_saved, sizeof(os->hist_saved), os->line);
        os->hist_idx = sh->hist_n - 1;
    } else if (delta < 0) {
        if (os->hist_idx > 0) os->hist_idx--;
    } else {
        if (os->hist_idx < sh->hist_n - 1) os->hist_idx++;
        else {
            os->hist_idx = -1;
            copy_cstr(os->line, sizeof(os->line), os->hist_saved);
            os->line_len = (int)strlen(os->line);
            redraw_input(os);
            return;
        }
    }
    if (os->hist_idx >= 0) {
        const char *h = shell_hist_get(sh, os->hist_idx);
        if (h) {
            copy_cstr(os->line, sizeof(os->line), h);
            os->line_len = (int)strlen(os->line);
        }
    }
    redraw_input(os);
}

static void scroll_adjust(Os *os, int delta)
{
    int maxs = os->con_n - CON_ROWS;
    if (maxs < 0) maxs = 0;
    os->scroll += delta;
    if (os->scroll > maxs) os->scroll = maxs;
    if (os->scroll < 0) os->scroll = 0;
}

static void do_tab(Os *os)
{
    int len = os->line_len;
    int r = shell_complete(&os->sh, os->line, &len, OS_LINE_MAX);
    os->tab_count++;
    if (r == 1) {
        os->line_len = len;
        redraw_input(os);
    } else if (r == 2) {
        /* candidates were listed after a leading newline: the rune now ends
         * on a fresh line, so make it the new prompt anchor */
        os->line_len = len;
        os->prompt_line_n = os->con_n;
        len = 0;
        con_puts_col(os, "", 0, SH_COL_DEFAULT);
        emit_prompt(os);
        con_puts_col(os, os->line, os->line_len, SH_COL_DEFAULT);
    }
}

/* ================================================================ login */

static void login_sequence(Os *os)
{
    static char sbuf[SH_SCRIPT_MAX];
    int n;
    const char *l1 = "eunwoo@dsi login: eunwoo (auto)\n";
    const char *l2 = "Welcome to EUNWOO-OS DS v1.0.0!\n";
    const char *l3 = "hint: help | neofetch | sh demo_loop.sh\n";
    con_puts_col(os, l1, (int)strlen(l1), SH_COL_DIM);
    con_puts_col(os, l2, (int)strlen(l2), SH_COL_MINT);
    con_puts_col(os, l3, (int)strlen(l3), SH_COL_DIM);
    n = sh_read_file(&os->sh, OS_HOME_DIR "/.bashrc", sbuf, (int)sizeof(sbuf));
    if (n > 0) shell_exec_text(&os->sh, sbuf);
    os->scroll = 0;
    start_prompt(os);
}

static void finish_boot(Os *os)
{
    if (os->mode == OS_MODE_SHELL) return;
    os->mode = OS_MODE_SHELL;
    os->boot_frame = BOOT_TOTAL;
    login_sequence(os);
    ksys_beep(&os->k, 784, 70);
    ksys_beep(&os->k, 1047, 90);
}

void os_soft_reboot(Os *os)
{
    kernel_init(&os->k);
    shell_init(&os->sh, &os->k, os, console_out_cb);
    con_clear(os);
    os->mode = OS_MODE_BOOT;
    os->boot_frame = 0;
    os->boot_lines_shown = 0;
    os->line_len = 0;
    os->line[0] = 0;
    os->kb_layer = KB_ABC;
    os->pressed_key = -1;
    os->hist_idx = -1;
    os->nkeys = 0;
}

/* ================================================================ boot */

static void boot_emit(Os *os, const char *prefix, int pcol, const char *msg, int mcol)
{
    con_puts_col(os, prefix, (int)strlen(prefix), pcol);
    con_puts_col(os, msg, (int)strlen(msg), mcol);
}

static void emit_boot_line(Os *os, int idx)
{
    switch (idx) {
        case 0:
            boot_emit(os, "", 0, "EUNWOO-OS DS v1.0.0 (mint) booting...\n", SH_COL_MINT);
            break;
        case 1:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "ARM946E-S @ 67 MHz  ARMv5TE\n", SH_COL_DEFAULT);
            break;
        case 2:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "VFS: ramfs mounted on /\n", SH_COL_DEFAULT);
            break;
        case 3:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "procfs mounted on /proc (7 files)\n", SH_COL_DEFAULT);
            break;
        case 4:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "devfs mounted on /dev\n", SH_COL_DEFAULT);
            break;
        case 5:
            if (os->k.sd.mounted) boot_emit(os, "[ OK ] ", SH_COL_MINT, "libfat: /sd mounted (SD rw)\n", SH_COL_DEFAULT);
            else boot_emit(os, "[warn] ", SH_COL_YELLOW, "no SD -> RAM mode (ramfs only)\n", SH_COL_YELLOW);
            break;
        case 6:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "PSG audio ready (/dev/speaker)\n", SH_COL_DEFAULT);
            break;
        case 7:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "proc[]: 5 procs (ewsh is pid 4)\n", SH_COL_DEFAULT);
            break;
        case 8:
            boot_emit(os, "[ OK ] ", SH_COL_MINT, "loading /home/eunwoo/.bashrc\n", SH_COL_DEFAULT);
            break;
        default:
            boot_emit(os, "", 0, "EUNWOO-OS: fuzix/xv6-inspired kernel\n", SH_COL_CYAN);
            break;
    }
}

/* ============================================================== actions */

static void soft_reboot_from_shell(Os *os);

static void run_input_line(Os *os)
{
    char cmd[OS_LINE_MAX];
    Shell *sh = &os->sh;

    copy_cstr(cmd, sizeof(cmd), os->line);
    os->line_len = 0;
    os->line[0] = 0;
    os->enter_count++;
    con_putc_col(os, '\n', SH_COL_DEFAULT);
    os->scroll = 0;

    if (cmd[0]) {
        shell_hist_add(sh, cmd);
        shell_exec_line(sh, cmd);
    }
    if (sh->reboot_req) {
        sh->reboot_req = 0;
        soft_reboot_from_shell(os);
        return;
    }
    if (sh->clear_req) {
        sh->clear_req = 0;
        con_clear(os);
    }
    if (sh->should_exit) {
        sh->should_exit = 0;
        con_puts_col(os, "logout\n", 7, SH_COL_DIM);
        shell_init(sh, &os->k, os, console_out_cb);
        login_sequence(os);
        return;
    }
    start_prompt(os);
}

static void input_ctrl_c(Os *os)
{
    os->ctrl_c_count++;
    con_puts_col(os, "^C\n", 3, SH_COL_RED);
    os->line_len = 0;
    os->line[0] = 0;
    os->scroll = 0;
    start_prompt(os);
}

/* ============================================================ keyboard */

static void key_set(Os *os, int *n, int x, int y, int w, int h, int act, int style,
                    char ch, const char *label)
{
    OsKey *k;
    if (*n >= OS_MAX_KEYS) return;
    k = &os->keys[(*n)++];
    k->x = (uint8_t)x; k->y = (uint8_t)y;
    k->w = (uint8_t)w; k->h = (uint8_t)h;
    k->act = (uint8_t)act;
    k->style = (uint8_t)style;
    k->ch = ch;
    copy_cstr(k->label, sizeof(k->label), label);
}

static void build_keys(Os *os)
{
    static const char *r0_abc = "1234567890";
    static const char *r1_abc = "qwertyuiop";
    static const char *r2_abc = "asdfghjkl";
    static const char *r3_abc = "zxcvbnm";
    static const char *r0_sym = "|><$=;&()[";
    static const char *r1_sym = "]{}\"'#/-_+";
    static const char *r2_sym = "*~.,:!?`\\";
    static const char *r3_sym_0 = "&&";
    static const char *r3_sym_1 = "||";
    static const char *r3_sym_2 = "$?";
    static const char *r3_sym_3 = "$#";
    static const char *r3_sym_4 = "$((";
    static const char *r3_sym_5 = "))";
    static const char *r3_sym_6 = "%";
    static const char *quick_lbl[7] = { "TAB", "CTRL+C", "UP", "DN", "|", ">", "$" };
    static const int quick_w[7] = { 40, 46, 30, 30, 28, 28, 28 };
    static const int quick_act[7] = { KA_TAB, KA_CTRLC, KA_UP, KA_DOWN, KA_PIPE, KA_REDIR, KA_DOLLAR };
    int n = 0, i, x;
    int layer = os->kb_layer;
    const char *r0 = r0_abc, *r1 = r1_abc, *r2 = r2_abc;
    char shift0[11], shift1[11], shift2[10];
    char l0[12], l1[12], l2[12];

    if (layer == KB_SHIFT) {
        for (i = 0; i < 10; i++) {
            shift0[i] = (char)("!@#$%^&*()"[i]);
            shift1[i] = (char)(r1_abc[i] - 'a' + 'A');
        }
        shift0[10] = 0; shift1[10] = 0;
        for (i = 0; i < 9; i++) shift2[i] = (char)(r2_abc[i] - 'a' + 'A');
        shift2[9] = 0;
        r0 = shift0; r1 = shift1; r2 = shift2;
    } else if (layer == KB_SYM) {
        r0 = r0_sym; r1 = r1_sym; r2 = r2_sym;
    }

    /* quick bar */
    x = 7;
    for (i = 0; i < 7; i++) {
        key_set(os, &n, x, 2, quick_w[i], 20, quick_act[i], KS_SPECIAL, 0, quick_lbl[i]);
        x += quick_w[i] + 2;
    }

    /* row 0: digits / symbols */
    for (i = 0; i < 10; i++) {
        char lb[2];
        lb[0] = r0[i]; lb[1] = 0;
        key_set(os, &n, 4 + i * 25, 34, 23, 29, KA_CHAR, KS_LETTER, r0[i], lb);
    }
    /* row 1: qwerty row */
    for (i = 0; i < 10; i++) {
        char lb[2];
        lb[0] = r1[i]; lb[1] = 0;
        key_set(os, &n, 4 + i * 25, 66, 23, 29, KA_CHAR, KS_LETTER, r1[i], lb);
    }
    /* row 2: home row */
    for (i = 0; i < 9; i++) {
        char lb[2];
        lb[0] = r2[i]; lb[1] = 0;
        key_set(os, &n, 3 + i * 28, 98, 26, 29, KA_CHAR, KS_LETTER, r2[i], lb);
    }
    /* row 3: SHIFT + 7 + BKSP */
    key_set(os, &n, 2, 130, 34, 29, KA_SHIFT, layer == KB_SHIFT ? KS_ACCENT : KS_SPECIAL, 0, "SHIFT");
    if (layer == KB_SYM) {
        const char *m[7];
        m[0] = r3_sym_0; m[1] = r3_sym_1; m[2] = r3_sym_2; m[3] = r3_sym_3;
        m[4] = r3_sym_4; m[5] = r3_sym_5; m[6] = r3_sym_6;
        for (i = 0; i < 7; i++)
            key_set(os, &n, 38 + i * 26, 130, 24, 29, KA_STR, KS_SPECIAL, 0, m[i]);
    } else {
        for (i = 0; i < 7; i++) {
            char ch = (layer == KB_SHIFT) ? (char)(r3_abc[i] - 'a' + 'A') : r3_abc[i];
            char lb[2];
            lb[0] = ch; lb[1] = 0;
            key_set(os, &n, 38 + i * 26, 130, 24, 29, KA_CHAR, KS_LETTER, ch, lb);
        }
    }
    key_set(os, &n, 220, 130, 34, 29, KA_BKSP, KS_SPECIAL, 0, "BKSP");
    /* row 4: SYM , SPACE . ENTER */
    key_set(os, &n, 4, 162, 40, 29, KA_SYM, layer == KB_SYM ? KS_ACCENT : KS_SPECIAL, 0, "SYM");
    key_set(os, &n, 46, 162, 24, 29, KA_CHAR, KS_LETTER, ',', ",");
    key_set(os, &n, 72, 162, 96, 29, KA_SPACE, KS_SPECIAL, ' ', "SPACE");
    key_set(os, &n, 170, 162, 24, 29, KA_CHAR, KS_LETTER, '.', ".");
    key_set(os, &n, 196, 162, 56, 29, KA_ENTER, KS_ACCENT, 0, "ENTER");
    os->nkeys = n;
    (void)l0; (void)l1; (void)l2;
}

static void toggle_shift(Os *os)
{
    os->kb_layer = (os->kb_layer == KB_SHIFT) ? KB_ABC : KB_SHIFT;
    build_keys(os);
}

static void toggle_sym(Os *os)
{
    os->kb_layer = (os->kb_layer == KB_SYM) ? KB_ABC : KB_SYM;
    build_keys(os);
}

static void handle_key(Os *os, const OsKey *k)
{
    switch (k->act) {
        case KA_CHAR: input_insert(os, k->ch); break;
        case KA_STR: input_insert_str(os, k->label); break;
        case KA_SPACE: input_insert(os, ' '); break;
        case KA_SHIFT: toggle_shift(os); break;
        case KA_SYM: toggle_sym(os); break;
        case KA_BKSP: input_backspace(os); break;
        case KA_ENTER: run_input_line(os); break;
        case KA_TAB: do_tab(os); break;
        case KA_CTRLC: input_ctrl_c(os); break;
        case KA_UP: hist_move(os, -1); break;
        case KA_DOWN: hist_move(os, +1); break;
        case KA_PIPE: input_insert_str(os, " | "); break;
        case KA_REDIR: input_insert_str(os, " > "); break;
        case KA_DOLLAR: input_insert(os, '$'); break;
        default: break;
    }
}

int os_key_at(const Os *os, int x, int y)
{
    int i;
    for (i = 0; i < os->nkeys; i++) {
        const OsKey *k = &os->keys[i];
        if (x >= k->x && x < k->x + k->w && y >= k->y && y < k->y + k->h) return i;
    }
    return -1;
}

int os_find_key(const Os *os, const char *label)
{
    int i;
    for (i = 0; i < os->nkeys; i++)
        if (strcmp(os->keys[i].label, label) == 0) return i;
    return -1;
}

void os_key_center(const Os *os, int key_idx, int *x, int *y)
{
    if (key_idx < 0 || key_idx >= os->nkeys) { *x = -1; *y = -1; return; }
    *x = os->keys[key_idx].x + os->keys[key_idx].w / 2;
    *y = os->keys[key_idx].y + os->keys[key_idx].h / 2;
}

/* =============================================================== update */

void os_init(Os *os)
{
    palettes_init();
    memset(os, 0, sizeof(*os));
    kernel_init(&os->k);
    shell_init(&os->sh, &os->k, os, console_out_cb);
    con_clear(os);
    os->mode = OS_MODE_BOOT;
    os->boot_frame = 0;
    os->boot_lines_shown = 0;
    os->kb_layer = KB_ABC;
    os->pressed_key = -1;
    os->hist_idx = -1;
    os->prompt_line_n = 1;
    build_keys(os);
}

static void soft_reboot_from_shell(Os *os)
{
    os_soft_reboot(os);
    build_keys(os);
}

void os_update(Os *os, const OsInput *in)
{
    int frames = in->frames ? in->frames : 1;
    os->frame += (uint32_t)frames;
    kernel_tick(&os->k, frames);

    if (os->mode == OS_MODE_BOOT) {
        int skip = (in->keys_down != 0) || in->touch_down;
        os->boot_frame += frames;
        while (os->boot_lines_shown < BOOT_LINES &&
               os->boot_frame >= 2 + os->boot_lines_shown * 7) {
            emit_boot_line(os, os->boot_lines_shown);
            os->boot_lines_shown++;
        }
        if (skip) {
            while (os->boot_lines_shown < BOOT_LINES) {
                emit_boot_line(os, os->boot_lines_shown);
                os->boot_lines_shown++;
            }
            finish_boot(os);
        } else if (os->boot_frame >= BOOT_TOTAL) {
            finish_boot(os);
        }
        return;
    }

    /* ---- physical buttons ---- */
    if (in->keys_down) {
        uint16_t kd = in->keys_down;
        if (kd & OSKEY_UP) hist_move(os, -1);
        if (kd & OSKEY_DOWN) hist_move(os, +1);
        if (kd & OSKEY_L) scroll_adjust(os, CON_ROWS - 3);
        if (kd & OSKEY_R) scroll_adjust(os, -(CON_ROWS - 3));
        if (kd & OSKEY_LEFT) scroll_adjust(os, 1);
        if (kd & OSKEY_RIGHT) scroll_adjust(os, -1);
        if (kd & OSKEY_A) do_tab(os);
        if (kd & OSKEY_B) input_ctrl_c(os);
        if (kd & OSKEY_START) run_input_line(os);
        if (kd & OSKEY_SELECT) toggle_sym(os);
        if (kd & OSKEY_X) toggle_shift(os);
        if (kd & OSKEY_Y) {
            con_clear(os);
            start_prompt(os);
            return;
        }
    }

    /* ---- touch keyboard ---- */
    if (in->touch_down) {
        int ki = os_key_at(os, in->tx, in->ty);
        os->pressed_key = ki;
        if (ki >= 0) handle_key(os, &os->keys[ki]);
    }
    if (!in->touch) os->pressed_key = -1;
}

/* =============================================================== render */

static void draw_cursor_block(uint16_t *fb, int x, int y, uint16_t col)
{
    gfx_fill_rect(fb, x, y, 5, 7, col);
}

void os_render_top(Os *os, uint16_t *fb)
{
    const Palette *p = active_pal(os);
    const Shell *sh = &os->sh;
    char tmp[64];
    int i, r, start;

    gfx_clear(fb, p->bg);

    /* ---- status bar (rows 0..6, separator row 7) ---- */
    gfx_fill_rect(fb, 0, 0, SCREEN_W, 8, p->stat_bg);
    gfx_hline(fb, 0, SCREEN_W - 1, 7, p->stat_line);
    gfx_text(fb, 2, 0, "EUNWOO-OS DS v1.0", p->stat_fg, 1);

    if (os->scroll > 0) {
        snprintf(tmp, sizeof(tmp), "^ SCROLL %d", os->scroll);
        gfx_text_right(fb, 254, 0, tmp, p->stat_dim, 1);
    } else {
        unsigned long secs = os->k.jiffies / 60;
        snprintf(tmp, sizeof(tmp), "UP %02lu:%02lu %dK %s T%d",
                 (secs / 60) % 100, secs % 60,
                 kernel_mem_heap_free(&os->k) / 1024,
                 os->k.sd.mounted ? "SD" : "RAM",
                 kernel_proc_count(&os->k));
        gfx_text_right(fb, 254, 0, tmp, p->stat_fg, 1);
    }

    /* ---- console lines ---- */
    start = os->con_n - CON_ROWS - os->scroll;
    if (start < 0) start = 0;
    for (r = 0; r < CON_ROWS; r++) {
        int li = start + r;
        const OsLine *l;
        int y = 8 + r * 8;
        if (li >= os->con_n) break;
        l = ring_line_c(os, li);
        for (i = 0; i < l->len && i < CON_COLS; i++) {
            int col = l->col[i];
            if (col < 0 || col > 11) col = 0;
            gfx_glyph(fb, i * 6, y, l->ch[i], p->col[col], 1);
        }
    }

    /* ---- blinking cursor at the end of the input line ---- */
    if (os->mode == OS_MODE_SHELL && os->scroll == 0 && ((os->frame / 24) % 2 == 0)) {
        int li = os->con_n - 1;
        int rel = li - start;
        if (rel >= 0 && rel < CON_ROWS) {
            int col = os->cur_col;
            int x, y;
            if (col >= CON_COLS) col = CON_COLS - 1;
            x = col * 6;
            y = 8 + rel * 8;
            {
                const OsLine *l = ring_line_c(os, li);
                char ch = (col < l->len) ? l->ch[col] : ' ';
                int ccol = (col < l->len) ? l->col[col] : 0;
                draw_cursor_block(fb, x, y, p->accent);
                if (ch != ' ') gfx_glyph(fb, x, y, ch, p->bg, 1);
                (void)ccol;
            }
        }
    }

    /* ---- scrollbar on the right edge ---- */
    if (os->con_n > CON_ROWS) {
        int track = CON_ROWS * 8;
        int th = track * CON_ROWS / os->con_n;
        int maxs = os->con_n - CON_ROWS;
        int ty;
        if (th < 8) th = 8;
        ty = 8 + (track - th) * (maxs - os->scroll) / maxs;
        gfx_vline(fb, 255, 8, 8 + track - 1, gfx_mix(p->bg, p->accent, 2));
        gfx_vline(fb, 255, ty, ty + th - 1, p->accent);
    }
    (void)sh;
    (void)tmp;
}

/* ---------------------------------------------------------- bottom screen */

static void draw_key(uint16_t *fb, const Palette *p, const OsKey *k, int pressed)
{
    uint16_t face, border, text;
    int tw, tx, ty;

    if (k->style == KS_ACCENT) {
        face = p->accent;
        border = p->accent;
        text = p->bg;
        if (pressed) { face = gfx_mix(p->accent, PIX15(31, 31, 31), 6); text = p->bg; }
    } else if (k->style == KS_SPECIAL) {
        face = gfx_mix(p->kb_bg, p->accent, 4);
        border = gfx_mix(p->kb_bg, p->accent, 8);
        text = p->accent;
        if (pressed) { face = gfx_mix(p->kb_bg, p->accent, 10); }
    } else {
        face = gfx_mix(p->kb_bg, p->accent, 2);
        border = gfx_mix(p->kb_bg, p->accent, 5);
        text = p->col[SH_COL_DEFAULT];
        if (pressed) { face = gfx_mix(p->kb_bg, p->accent, 7); text = p->accent; }
    }
    /* subtle bottom shadow */
    gfx_fill_round_rect(fb, k->x, k->y + 2, k->w, k->h, 4, gfx_mix(p->kb_bg, p->accent, 1));
    gfx_round_rect(fb, k->x, k->y, k->w, k->h, 4, face, border);
    tw = gfx_text_width(k->label, 1);
    tx = k->x + (k->w - tw) / 2;
    ty = k->y + (k->h - 7) / 2;
    gfx_text(fb, tx, ty, k->label, text, 1);
}

static void render_boot_bottom(Os *os, uint16_t *fb)
{
    const Palette *p = &pal_mint;
    int bw = 160, bx = 48, by = 140, bh = 8;
    int fill = (int)((long)os->boot_frame * (bw - 4) / BOOT_TOTAL);
    if (fill < 0) fill = 0;
    if (fill > bw - 4) fill = bw - 4;

    gfx_clear(fb, p->bg);
    /* big mint tieut (ㅌ = E-like shape): vertical bar + 3 horizontal bars */
    gfx_fill_rect(fb, 88, 24, 15, 63, p->accent);       /* vertical */
    gfx_fill_rect(fb, 88, 24, 80, 15, p->accent);       /* top bar */
    gfx_fill_rect(fb, 88, 48, 68, 13, p->accent);       /* middle bar */
    gfx_fill_rect(fb, 88, 72, 80, 15, p->accent);       /* bottom bar */
    /* little shine pixels on the tieut */
    gfx_fill_rect(fb, 92, 27, 35, 3, gfx_mix(p->accent, PIX15(31, 31, 31), 10));
    gfx_fill_rect(fb, 92, 75, 35, 3, gfx_mix(p->accent, PIX15(31, 31, 31), 10));

    gfx_text_center(fb, 128, 100, "EUNWOO-OS DS", p->col[SH_COL_DEFAULT], 2);
    gfx_text_center(fb, 128, 120, "v1.0.0  mint tieut kernel", p->col[SH_COL_MINT], 1);

    /* progress bar */
    gfx_round_rect(fb, bx, by, bw, bh, 3, p->bg, p->accent);
    if (fill > 0) gfx_fill_round_rect(fb, bx + 2, by + 2, fill, bh - 4, 2, p->accent);

    gfx_text_center(fb, 128, 160, "booting... press any key to skip", p->col[SH_COL_DIM], 1);
    gfx_text_center(fb, 128, 174, "fuzix/xv6-inspired no-MMU microkernel", p->col[SH_COL_DIM], 1);
}

void os_render_bottom(Os *os, uint16_t *fb)
{
    const Palette *p = active_pal(os);
    int i;
    char layer_txt[24];

    if (os->mode == OS_MODE_BOOT) {
        render_boot_bottom(os, fb);
        return;
    }

    gfx_clear(fb, p->kb_bg);

    /* layer info strip */
    if (os->kb_layer == KB_SYM) snprintf(layer_txt, sizeof(layer_txt), "LAYER: SYM");
    else if (os->kb_layer == KB_SHIFT) snprintf(layer_txt, sizeof(layer_txt), "LAYER: SHIFT");
    else snprintf(layer_txt, sizeof(layer_txt), "LAYER: abc");
    gfx_text(fb, 3, 25, layer_txt, p->accent, 1);
    gfx_text_right(fb, 253, 25, "L/R=PgUp/PgDn A=TAB B=^C", p->stat_dim, 1);

    for (i = 0; i < os->nkeys; i++) {
        draw_key(fb, p, &os->keys[i], i == os->pressed_key);
    }
}

/* ============================================================== helpers */

int os_console_line_count(const Os *os)
{
    return os->con_n;
}

const char *os_console_line(const Os *os, int idx, char *buf, int cap)
{
    const OsLine *l;
    int n;
    if (idx < 0 || idx >= os->con_n || cap <= 0) { if (cap > 0) buf[0] = 0; return buf; }
    l = ring_line_c(os, idx);
    n = l->len < cap - 1 ? l->len : cap - 1;
    memcpy(buf, l->ch, (size_t)n);
    buf[n] = 0;
    return buf;
}

int os_console_dump(const Os *os, char *buf, int cap)
{
    int i, pos = 0;
    if (cap <= 0) return 0;
    for (i = 0; i < os->con_n && pos < cap - 2; i++) {
        const OsLine *l = ring_line_c(os, i);
        int n = l->len;
        if (n > cap - 2 - pos) n = cap - 2 - pos;
        if (n > 0) memcpy(buf + pos, l->ch, (size_t)n);
        pos += n;
        if (i < os->con_n - 1) buf[pos++] = '\n';
    }
    buf[pos] = 0;
    return pos;
}

int os_console_contains(const Os *os, const char *needle)
{
    int nl = (int)strlen(needle);
    int i, j;
    if (nl == 0) return 1;
    for (i = 0; i < os->con_n; i++) {
        const OsLine *l = ring_line_c(os, i);
        for (j = 0; j + nl <= l->len; j++) {
            if (memcmp(l->ch + j, needle, (size_t)nl) == 0) return 1;
        }
    }
    return 0;
}
