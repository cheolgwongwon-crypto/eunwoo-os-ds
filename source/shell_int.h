/*
 * shell_int.h - internal shared helpers between shell.c (core) and
 * builtins.c (the ewsh command set).
 */
#ifndef EUNWOO_SHELL_INT_H
#define EUNWOO_SHELL_INT_H

#include "shell.h"

typedef int (*BiFn)(Shell *s, int argc, char **argv);
typedef struct Builtin {
    const char *name;
    BiFn fn;
    const char *desc;
    const char *usage;
} Builtin;

extern const Builtin ew_builtins[];

/* output */
void sh_emit(Shell *s, const char *txt, int len, int color);
void sh_puts(Shell *s, const char *txt, int color);
void sh_emitf(Shell *s, int color, const char *fmt, ...);
void sh_line(Shell *s, const char *txt, int color);

/* variables */
int  sh_setvar(Shell *s, const char *name, const char *val, int exported);
const char *sh_getvar(Shell *s, const char *name);
void sh_unset(Shell *s, const char *name);
int  sh_is_assignment(const char *raw, int *eqpos);

/* files via the syscall layer */
int sh_read_file(Shell *s, const char *path, char *buf, int cap);
int sh_write_file(Shell *s, const char *path, const char *data, int len, int append);

/* arithmetic */
int sh_arith(Shell *s, const char *expr, int *ok);

/* scripts / functions */
int sh_run_script_file(Shell *s, const char *path, int argc, char **argv);
int sh_run_text_slot(Shell *s, const char *text, int len);
int sh_call_function(Shell *s, ShFunc *fn, int argc, char **argv);
int sh_push_args(Shell *s, int argc, char **argv);
void sh_pop_args(Shell *s);

/* builtin lookup */
const Builtin *sh_find_builtin(const char *name);
void sh_errno_msg(Shell *s, const char *cmd, const char *arg, int rc);

#endif /* EUNWOO_SHELL_INT_H */
