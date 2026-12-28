/*
 * os.h - EUNWOO-OS DS TTY console UI, boot sequence, touch QWERTY keyboard
 *        (pure software, 256x192 top + 256x192 bottom framebuffers)
 */
#ifndef EUNWOO_OS_H
#define EUNWOO_OS_H

#include "kernel.h"
#include "shell.h"
#include "gfx.h"

#define CON_COLS     42
#define CON_ROWS     23
#define CON_LINES    160
#define OS_LINE_MAX  200
#define OS_MAX_KEYS  64
#define BOOT_TOTAL   90
#define BOOT_LINES   10

/* physical key bits - intentionally identical to libnds KEY_* values */
#define OSKEY_A      0x0001
#define OSKEY_B      0x0002
#define OSKEY_SELECT 0x0004
#define OSKEY_START  0x0008
#define OSKEY_RIGHT  0x0010
#define OSKEY_LEFT   0x0020
#define OSKEY_UP     0x0040
#define OSKEY_DOWN   0x0080
#define OSKEY_R      0x0100
#define OSKEY_L      0x0200
#define OSKEY_X      0x0400
#define OSKEY_Y      0x0800
#define OSKEY_TOUCH  0x1000

/* key actions */
enum {
    KA_NONE = 0,
    KA_CHAR,      /* insert key.ch */
    KA_STR,       /* insert key.label (macro key like $(( ) */
    KA_SHIFT,
    KA_SYM,
    KA_BKSP,
    KA_ENTER,
    KA_SPACE,
    KA_TAB,
    KA_CTRLC,
    KA_UP,
    KA_DOWN,
    KA_PIPE,      /* insert " | " */
    KA_REDIR,     /* insert " > " */
    KA_DOLLAR     /* insert "$" */
};

/* key styles */
#define KS_LETTER  0
#define KS_SPECIAL 1
#define KS_ACCENT  2

/* keyboard layers */
#define KB_ABC   0
#define KB_SYM   1
#define KB_SHIFT 2

/* os modes */
#define OS_MODE_BOOT  0
#define OS_MODE_SHELL 1

typedef struct OsInput {
    uint16_t keys_down;
    uint16_t keys_held;
    uint8_t  touch;
    uint8_t  touch_down;
    uint8_t  tx;
    uint8_t  ty;
    uint8_t  frames;      /* elapsed frames this update, 0 = 1 */
} OsInput;

typedef struct OsLine {
    char    ch[CON_COLS];
    uint8_t col[CON_COLS];
    uint8_t len;
} OsLine;

typedef struct OsKey {
    uint8_t x, y, w, h;
    uint8_t act;
    uint8_t style;
    char    ch;           /* character for KA_CHAR */
    char    label[8];     /* visible label / macro string */
} OsKey;

typedef struct Os {
    Kernel k;
    Shell  sh;

    uint32_t frame;
    int mode;
    int boot_frame;
    int boot_lines_shown;

    /* console ring */
    OsLine lines[CON_LINES];
    int con_first;
    int con_n;
    int cur_len;
    int cur_col;
    int scroll;

    /* input line */
    char line[OS_LINE_MAX];
    int line_len;
    int prompt_line_n;
    int hist_idx;
    char hist_saved[OS_LINE_MAX];

    /* touch keyboard */
    int kb_layer;
    int pressed_key;
    OsKey keys[OS_MAX_KEYS];
    int nkeys;

    /* bookkeeping */
    uint16_t last_touch_key;
    int tab_count;
    int ctrl_c_count;
    int enter_count;
    int beep_seen;
} Os;

/* ---------------------------------------------------------- public API */
void os_init(Os *os);
void os_update(Os *os, const OsInput *in);
void os_render_top(Os *os, uint16_t *fb);
void os_render_bottom(Os *os, uint16_t *fb);

/* helpers for tests / preview */
int  os_console_dump(const Os *os, char *buf, int cap);
int  os_console_line_count(const Os *os);
const char *os_console_line(const Os *os, int idx, char *buf, int cap);
int  os_console_contains(const Os *os, const char *needle);
int  os_key_at(const Os *os, int x, int y);
int  os_find_key(const Os *os, const char *label);
void os_key_center(const Os *os, int key_idx, int *x, int *y);
void os_soft_reboot(Os *os);

#endif /* EUNWOO_OS_H */
