/*
 * shell.h - ewsh 1.0 : a real bash-subset shell for EUNWOO-OS DS
 *
 * Pure C99 lexer + recursive-descent interpreter + built-in coreutils.
 * Supports comments, quotes, variables, $(( )), $( ), backticks, ; && ||,
 * pipelines (up to 4 stages through kernel pipes), redirections, if/elif/
 * else/fi, for, while, break/continue, functions, aliases, scripts and
 * 45+ built-in commands.  Loop iterations, recursion depth and script size
 * are bounded so a bad script can never freeze the DSi.
 */
#ifndef EUNWOO_SHELL_H
#define EUNWOO_SHELL_H

#include "kernel.h"

#define SH_LINE_MAX     240
#define SH_HISTORY      32
#define SH_SCRIPT_MAX   3072
#define SH_TOK_MAX      448
#define SH_SLOT_DEPTH   4
#define SH_VARS         48
#define SH_VAR_NAME     20
#define SH_VAR_VAL      120
#define SH_ALIASES      16
#define SH_FUNCS        8
#define SH_ARGV_MAX     24
#define SH_ARG_LEN      96
#define SH_ARG_POOL     72
#define SH_CAP_DEPTH    4
#define SH_CAP_SIZE     3072
#define SH_LOOP_LIMIT   3000
#define SH_FUNC_DEPTH   6
#define SH_PIPE_STAGES  4

/* output colour indices (os.c maps them to the active palette) */
enum {
    SH_COL_DEFAULT = 0,
    SH_COL_MINT,
    SH_COL_CYAN,
    SH_COL_BLUE,
    SH_COL_GREEN,
    SH_COL_RED,
    SH_COL_YELLOW,
    SH_COL_GOLD,
    SH_COL_DIM,
    SH_COL_WHITE,
    SH_COL_MAGENTA
};

/* token kinds */
enum {
    TK_EOF = 0,
    TK_WORD,
    TK_SEMI,
    TK_NEWLINE,
    TK_AND,
    TK_OR,
    TK_PIPE,
    TK_GT,
    TK_GTGT,
    TK_LT,
    TK_LPAREN,
    TK_RPAREN
};

/* sink modes */
#define SINK_CONSOLE 0
#define SINK_BUF     1
#define SINK_FD      2

typedef struct ShVar { char name[SH_VAR_NAME]; char val[SH_VAR_VAL]; uint8_t used; uint8_t exported; } ShVar;
typedef struct ShAlias { char name[16]; char val[80]; uint8_t used; } ShAlias;
typedef struct ShFunc { char name[16]; char body[640]; uint8_t used; } ShFunc;
typedef struct ShTok { uint16_t off; uint16_t len; uint8_t kind; } ShTok;

typedef struct ShSlot {
    char src[SH_SCRIPT_MAX];
    ShTok tok[SH_TOK_MAX];
    int ntok;
    int srclen;
    int overflow;
} ShSlot;

typedef struct ShSink {
    int mode;
    int fd;
    char *buf;
    int cap;
    int len;
    int overflow;
} ShSink;

typedef struct ShInput {
    const char *data;
    int len;
    int pos;
} ShInput;

typedef struct ShPos {
    int argc;
    char args[9][48];
} ShPos;

typedef struct Shell {
    Kernel *k;
    void *out_ud;
    void (*out_cb)(void *ud, const char *text, int len, int color);

    int last_status;
    int interactive;
    int should_exit;
    int reboot_req;
    int clear_req;
    int exit_code;
    int io_error;          /* last output write error (e.g. -28 ENOSPC) */

    int depth;             /* current nesting slot (0..SH_SLOT_DEPTH) */
    int func_depth;
    int loop_break;
    int loop_continue;
    int in_loop;

    ShVar vars[SH_VARS];
    ShAlias aliases[SH_ALIASES];
    ShFunc funcs[SH_FUNCS];

    int argc;
    int pos_sp;
    ShPos pos_stack[SH_FUNC_DEPTH];

    ShSlot slots[SH_SLOT_DEPTH + 1];
    ShSink sink;
    ShInput in;
    char cap_pool[SH_CAP_DEPTH][SH_CAP_SIZE];
    int cap_sp;

    char arg_pool[SH_ARG_POOL][SH_ARG_LEN];
    int arg_top;

    char hist[SH_HISTORY][SH_LINE_MAX];
    int hist_n;

    char pipe_buf[KPIPE_SIZE + 1];
} Shell;

/* ------------------------------------------------------------- public API */
void shell_init(Shell *s, Kernel *k, void *out_ud,
                void (*out_cb)(void *ud, const char *text, int len, int color));
int  shell_exec_line(Shell *s, const char *line);
int  shell_exec_text(Shell *s, const char *text);
int  shell_complete(Shell *s, char *line, int *len, int maxlen);
void shell_hist_add(Shell *s, const char *line);
const char *shell_hist_get(const Shell *s, int idx);
int  shell_builtin_count(void);
const char *shell_builtin_name(int idx);

#endif /* EUNWOO_SHELL_H */
