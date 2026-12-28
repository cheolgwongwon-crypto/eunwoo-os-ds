/*
 * shell.c - ewsh 1.0 core: tokenizer, bash-style word expansion,
 *           arithmetic, recursive-descent executor, completion, history.
 */
#include "shell_int.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* stop keyword bits for exec_list */
#define STOP_THEN  0x01
#define STOP_ELIF  0x02
#define STOP_ELSE  0x04
#define STOP_FI    0x08
#define STOP_DO    0x10
#define STOP_DONE  0x20
#define STOP_BRACE 0x40

static int exec_list(Shell *s, ShSlot *sl, int *pi, int limit, int stops, int run, int *stop_out);

/* per-nesting-depth scratch buffers (keeps DS stack frames tiny) */
static char sh_word_buf[SH_SLOT_DEPTH + 1][SH_SCRIPT_MAX];
static char sh_alias_buf[SH_SLOT_DEPTH + 1][SH_SCRIPT_MAX];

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

/* ================================================================ output */

void sh_emit(Shell *s, const char *txt, int len, int color)
{
    if (len <= 0) return;
    if (s->sink.mode == SINK_CONSOLE) {
        if (s->out_cb) s->out_cb(s->out_ud, txt, len, color);
        return;
    }
    if (s->sink.mode == SINK_BUF) {
        int space = s->sink.cap - 1 - s->sink.len;
        int cp = len < space ? len : space;
        if (cp > 0) {
            memcpy(s->sink.buf + s->sink.len, txt, (size_t)cp);
            s->sink.len += cp;
        }
        if (cp < len) s->sink.overflow = 1;
        s->sink.buf[s->sink.len] = 0;
        return;
    }
    if (s->sink.mode == SINK_FD) {
        int done = 0;
        while (done < len) {
            int w = ksys_write(s->k, s->sink.fd, txt + done, len - done);
            if (w <= 0) {
                if (s->io_error == 0 && w < 0) s->io_error = w;
                break;
            }
            done += w;
        }
        return;
    }
}

void sh_puts(Shell *s, const char *txt, int color)
{
    sh_emit(s, txt, (int)strlen(txt), color);
}

void sh_emitf(Shell *s, int color, const char *fmt, ...)
{
    char buf[320];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    sh_emit(s, buf, n, color);
}

void sh_line(Shell *s, const char *txt, int color)
{
    sh_puts(s, txt, color);
    sh_emit(s, "\n", 1, color);
}

/* ============================================================ directives */

static int kstr_eq(const char *a, const char *b) { return strcmp(a, b) == 0; }

int sh_is_assignment(const char *raw, int *eqpos)
{
    int i = 0;
    if (!((raw[0] >= 'a' && raw[0] <= 'z') || (raw[0] >= 'A' && raw[0] <= 'Z') || raw[0] == '_'))
        return 0;
    i = 1;
    while (raw[i] && (raw[i] == '_' ||
           (raw[i] >= 'a' && raw[i] <= 'z') || (raw[i] >= 'A' && raw[i] <= 'Z') ||
           (raw[i] >= '0' && raw[i] <= '9'))) i++;
    if (raw[i] != '=') return 0;
    if (eqpos) *eqpos = i;
    return 1;
}

/* ============================================================= variables */

int sh_setvar(Shell *s, const char *name, const char *val, int exported)
{
    int i, free_slot = -1;
    if (!name[0]) return -1;
    for (i = 0; i < SH_VARS; i++) {
        ShVar *v = &s->vars[i];
        if (v->used && kstr_eq(v->name, name)) {
            copy_cstr(v->val, sizeof(v->val), val);
            if (exported) v->exported = 1;
            return 0;
        }
        if (!v->used && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return -1;
    {
        ShVar *v = &s->vars[free_slot];
        memset(v, 0, sizeof(*v));
        copy_cstr(v->name, sizeof(v->name), name);
        copy_cstr(v->val, sizeof(v->val), val);
        v->used = 1;
        v->exported = exported ? 1 : 0;
    }
    return 0;
}

const char *sh_getvar(Shell *s, const char *name)
{
    int i;
    for (i = 0; i < SH_VARS; i++)
        if (s->vars[i].used && kstr_eq(s->vars[i].name, name)) return s->vars[i].val;
    return NULL;
}

void sh_unset(Shell *s, const char *name)
{
    int i;
    for (i = 0; i < SH_VARS; i++)
        if (s->vars[i].used && kstr_eq(s->vars[i].name, name)) s->vars[i].used = 0;
}

static ShAlias *find_alias(Shell *s, const char *name)
{
    int i;
    for (i = 0; i < SH_ALIASES; i++)
        if (s->aliases[i].used && kstr_eq(s->aliases[i].name, name)) return &s->aliases[i];
    return NULL;
}

/* ============================================================ tokenizer */

static void skip_dollar_paren(const char **pp)
{
    const char *p = *pp;   /* at '$' of "$(" */
    int depth = 0;
    char q = 0;
    p++;
    while (*p) {
        char c = *p;
        if (q == '\'') { if (c == '\'') q = 0; p++; continue; }
        if (q == '"') {
            if (c == '\\' && p[1]) { p += 2; continue; }
            if (c == '"') { q = 0; p++; continue; }
            p++; continue;
        }
        if (c == '\\' && p[1]) { p += 2; continue; }
        if (c == '\'') { q = c; p++; continue; }
        if (c == '"') { q = c; p++; continue; }
        if (c == '(') { depth++; p++; continue; }
        if (c == ')') { depth--; p++; if (depth <= 0) break; continue; }
        p++;
    }
    *pp = p;
}

static void skip_backtick_span(const char **pp)
{
    const char *p = *pp;   /* at '`' */
    p++;
    while (*p && *p != '`') {
        if (*p == '\\' && p[1]) { p += 2; continue; }
        p++;
    }
    if (*p == '`') p++;
    *pp = p;
}

static void tok_add(ShSlot *sl, int kind, int off, int len)
{
    ShTok *t;
    if (sl->ntok >= SH_TOK_MAX - 1) { sl->overflow = 1; return; }
    t = &sl->tok[sl->ntok++];
    t->kind = (uint8_t)kind;
    t->off = (uint16_t)off;
    t->len = (uint16_t)len;
}

static void slot_tokenize(ShSlot *sl)
{
    const char *p = sl->src;
    int n = 0;
    sl->ntok = 0;
    sl->overflow = 0;
    while (*p) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\r') { p++; continue; }
        if (c == '\\' && p[1] == '\n') { p += 2; continue; }
        if (c == '#') { while (*p && *p != '\n') p++; continue; }
        if (c == '\n') { tok_add(sl, TK_NEWLINE, (int)(p - sl->src), 1); p++; continue; }
        if (c == ';') { tok_add(sl, TK_SEMI, (int)(p - sl->src), 1); p++; continue; }
        if (c == '|') {
            if (p[1] == '|') { tok_add(sl, TK_OR, (int)(p - sl->src), 2); p += 2; }
            else { tok_add(sl, TK_PIPE, (int)(p - sl->src), 1); p++; }
            continue;
        }
        if (c == '&') {
            if (p[1] == '&') { tok_add(sl, TK_AND, (int)(p - sl->src), 2); p += 2; }
            else { tok_add(sl, TK_SEMI, (int)(p - sl->src), 1); p++; }
            continue;
        }
        if (c == '>') {
            if (p[1] == '>') { tok_add(sl, TK_GTGT, (int)(p - sl->src), 2); p += 2; }
            else { tok_add(sl, TK_GT, (int)(p - sl->src), 1); p++; }
            continue;
        }
        if (c == '<') { tok_add(sl, TK_LT, (int)(p - sl->src), 1); p++; continue; }
        if (c == '(') { tok_add(sl, TK_LPAREN, (int)(p - sl->src), 1); p++; continue; }
        if (c == ')') { tok_add(sl, TK_RPAREN, (int)(p - sl->src), 1); p++; continue; }
        /* word */
        {
            int start = (int)(p - sl->src);
            char q = 0;
            while (*p) {
                char d = *p;
                if (q == '\'') { p++; if (d == '\'') q = 0; continue; }
                if (q == '"') {
                    if (d == '\\' && p[1]) { p += 2; continue; }
                    if (d == '"') { q = 0; p++; continue; }
                    if (d == '$' && p[1] == '(') { skip_dollar_paren(&p); continue; }
                    if (d == '`') { skip_backtick_span(&p); continue; }
                    p++; continue;
                }
                if (d == '\'' || d == '"') { q = d; p++; continue; }
                if (d == '\\' && p[1]) { p += 2; continue; }
                if (d == '$' && p[1] == '(') { skip_dollar_paren(&p); continue; }
                if (d == '`') { skip_backtick_span(&p); continue; }
                if (d == ' ' || d == '\t' || d == '\n' || d == '\r' || d == ';' || d == '|' ||
                    d == '&' || d == '>' || d == '<' || d == '(' || d == ')') break;
                p++;
            }
            tok_add(sl, TK_WORD, start, (int)(p - sl->src) - start);
            n++;
        }
    }
    tok_add(sl, TK_EOF, (int)(p - sl->src), 0);
    sl->srclen = (int)(p - sl->src);
    (void)n;
}

static void raw_word(ShSlot *sl, int idx, char *out, int cap)
{
    ShTok *t = &sl->tok[idx];
    int l = t->len;
    if (l > cap - 1) l = cap - 1;
    memcpy(out, sl->src + t->off, (size_t)l);
    out[l] = 0;
}

static int word_is(ShSlot *sl, int idx, const char *kw)
{
    ShTok *t = &sl->tok[idx];
    int kl = (int)strlen(kw);
    if (idx < 0 || idx >= sl->ntok || t->kind != TK_WORD || t->len != kl) return 0;
    return memcmp(sl->src + t->off, kw, (size_t)kl) == 0;
}

static int stop_bit(ShSlot *sl, int idx)
{
    if (word_is(sl, idx, "then")) return STOP_THEN;
    if (word_is(sl, idx, "elif")) return STOP_ELIF;
    if (word_is(sl, idx, "else")) return STOP_ELSE;
    if (word_is(sl, idx, "fi")) return STOP_FI;
    if (word_is(sl, idx, "do")) return STOP_DO;
    if (word_is(sl, idx, "done")) return STOP_DONE;
    if (word_is(sl, idx, "}")) return STOP_BRACE;
    return 0;
}

/* find a matching closer keyword at nesting depth 0 */
static int find_close(ShSlot *sl, int from, int limit, const char *closer)
{
    int i, depth = 0;
    for (i = from; i < limit; i++) {
        if (sl->tok[i].kind != TK_WORD) continue;
        if (word_is(sl, i, "if") || word_is(sl, i, "for") || word_is(sl, i, "while") || word_is(sl, i, "{")) {
            depth++;
            continue;
        }
        if (word_is(sl, i, "fi") || word_is(sl, i, "done") || word_is(sl, i, "}")) {
            if (depth == 0) {
                if (word_is(sl, i, closer)) return i;
            } else {
                depth--;
            }
        }
    }
    return -1;
}

static int find_do(ShSlot *sl, int from, int limit)
{
    int i, depth = 0;
    for (i = from; i < limit; i++) {
        if (sl->tok[i].kind != TK_WORD) continue;
        if (word_is(sl, i, "if") || word_is(sl, i, "for") || word_is(sl, i, "while") || word_is(sl, i, "{")) depth++;
        else if (word_is(sl, i, "fi") || word_is(sl, i, "done") || word_is(sl, i, "}")) { if (depth > 0) depth--; }
        else if (depth == 0 && word_is(sl, i, "do")) return i;
    }
    return -1;
}

/* ====================================================== arithmetic $(( )) */

static int ar_or(Shell *s, const char **p, int *ok);
static int ar_and(Shell *s, const char **p, int *ok);
static int ar_cmp(Shell *s, const char **p, int *ok);
static int ar_add(Shell *s, const char **p, int *ok);
static int ar_mul(Shell *s, const char **p, int *ok);
static int ar_unary(Shell *s, const char **p, int *ok);
static int ar_prim(Shell *s, const char **p, int *ok);

static void ar_ws(const char **p) { while (**p == ' ' || **p == '\t') (*p)++; }

static int ar_or(Shell *s, const char **p, int *ok)
{
    int r = ar_and(s, p, ok);
    for (;;) {
        ar_ws(p);
        if ((*p)[0] == '|' && (*p)[1] == '|') {
            int v;
            *p += 2;
            v = ar_or(s, p, ok);
            r = (r != 0 || v != 0) ? 1 : 0;
        } else break;
    }
    return r;
}

static int ar_and(Shell *s, const char **p, int *ok)
{
    int r = ar_cmp(s, p, ok);
    for (;;) {
        ar_ws(p);
        if ((*p)[0] == '&' && (*p)[1] == '&') {
            int v;
            *p += 2;
            v = ar_and(s, p, ok);
            r = (r != 0 && v != 0) ? 1 : 0;
        } else break;
    }
    return r;
}

static int ar_cmp(Shell *s, const char **p, int *ok)
{
    int r = ar_add(s, p, ok);
    for (;;) {
        ar_ws(p);
        if ((*p)[0] == '=' && (*p)[1] == '=') { int v; *p += 2; v = ar_add(s, p, ok); r = (r == v); }
        else if ((*p)[0] == '!' && (*p)[1] == '=') { int v; *p += 2; v = ar_add(s, p, ok); r = (r != v); }
        else if ((*p)[0] == '<' && (*p)[1] == '=') { int v; *p += 2; v = ar_add(s, p, ok); r = (r <= v); }
        else if ((*p)[0] == '>' && (*p)[1] == '=') { int v; *p += 2; v = ar_add(s, p, ok); r = (r >= v); }
        else if ((*p)[0] == '<' && (*p)[1] != '<') { int v; *p += 1; v = ar_add(s, p, ok); r = (r < v); }
        else if ((*p)[0] == '>' && (*p)[1] != '>') { int v; *p += 1; v = ar_add(s, p, ok); r = (r > v); }
        else break;
    }
    return r;
}

static int ar_add(Shell *s, const char **p, int *ok)
{
    int r = ar_mul(s, p, ok);
    for (;;) {
        ar_ws(p);
        if ((*p)[0] == '+') { int v; *p += 1; v = ar_mul(s, p, ok); r += v; }
        else if ((*p)[0] == '-') { int v; *p += 1; v = ar_mul(s, p, ok); r -= v; }
        else break;
    }
    return r;
}

static int ar_mul(Shell *s, const char **p, int *ok)
{
    int r = ar_unary(s, p, ok);
    for (;;) {
        ar_ws(p);
        if ((*p)[0] == '*') { int v; *p += 1; v = ar_unary(s, p, ok); r *= v; }
        else if ((*p)[0] == '/') {
            int v; *p += 1; v = ar_unary(s, p, ok);
            if (v == 0) { *ok = 0; return 0; }
            r /= v;
        } else if ((*p)[0] == '%') {
            int v; *p += 1; v = ar_unary(s, p, ok);
            if (v == 0) { *ok = 0; return 0; }
            r %= v;
        } else break;
    }
    return r;
}

static int ar_unary(Shell *s, const char **p, int *ok)
{
    ar_ws(p);
    if ((*p)[0] == '-') { *p += 1; return -ar_unary(s, p, ok); }
    if ((*p)[0] == '+') { *p += 1; return ar_unary(s, p, ok); }
    if ((*p)[0] == '!' && (*p)[1] != '=') { *p += 1; return !ar_unary(s, p, ok); }
    return ar_prim(s, p, ok);
}

static int ar_prim(Shell *s, const char **p, int *ok)
{
    char c;
    ar_ws(p);
    c = **p;
    if (c == '(') {
        int v;
        *p += 1;
        v = ar_or(s, p, ok);
        ar_ws(p);
        if (**p == ')') *p += 1; else *ok = 0;
        return v;
    }
    if (c == '$') *p += 1;
    c = **p;
    if (c >= '0' && c <= '9') {
        int v = 0;
        if (c == '0' && ((*p)[1] == 'x' || (*p)[1] == 'X')) {
            *p += 2;
            while ((**p >= '0' && **p <= '9') || (**p >= 'a' && **p <= 'f') || (**p >= 'A' && **p <= 'F')) {
                char h = **p;
                int d = (h >= '0' && h <= '9') ? h - '0' : ((h >= 'a' && h <= 'f') ? h - 'a' + 10 : h - 'A' + 10);
                v = v * 16 + d;
                *p += 1;
            }
            return v;
        }
        while (**p >= '0' && **p <= '9') { v = v * 10 + (**p - '0'); *p += 1; }
        return v;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
        char name[SH_VAR_NAME];
        int n = 0;
        while ((**p == '_') || (**p >= 'a' && **p <= 'z') || (**p >= 'A' && **p <= 'Z') ||
               (**p >= '0' && **p <= '9')) {
            if (n < SH_VAR_NAME - 1) name[n++] = **p;
            *p += 1;
        }
        name[n] = 0;
        {
            const char *val = sh_getvar(s, name);
            return val ? atoi(val) : 0;
        }
    }
    *ok = 0;
    return 0;
}

int sh_arith(Shell *s, const char *expr, int *ok)
{
    const char *p = expr;
    int v;
    *ok = 1;
    v = ar_or(s, &p, ok);
    ar_ws(&p);
    if (*p) *ok = 0;
    return v;
}

/* ==================================================== word expansion */

typedef struct ExpCtx {
    Shell *s;
    char *cur;
    int cl;
    int active;
} ExpCtx;

static void ec_ch(ExpCtx *e, char c)
{
    if (e->cl < SH_ARG_LEN - 1) e->cur[e->cl++] = c;
}

static void ec_str(ExpCtx *e, const char *str, int n)
{
    int i;
    for (i = 0; i < n; i++) ec_ch(e, str[i]);
}

static int ec_flush(ExpCtx *e, char **argv, int *argc, int maxargs, int *fields)
{
    char *dst;
    int cp;
    if (e->s->arg_top >= SH_ARG_POOL || *argc >= maxargs) return -1;
    dst = e->s->arg_pool[e->s->arg_top++];
    cp = e->cl < SH_ARG_LEN - 1 ? e->cl : SH_ARG_LEN - 1;
    if (cp > 0) memcpy(dst, e->cur, (size_t)cp);
    dst[cp] = 0;
    argv[(*argc)++] = dst;
    (*fields)++;
    e->cl = 0;
    e->active = 0;
    return 0;
}

static int capture_subst(Shell *s, const char *inner, int len, char *out, int outcap);

/* parse & evaluate one $... at raw[i]. Returns text in out, sets *consumed. -1 = error */
static int expand_dollar_str(Shell *s, const char *raw, int rawlen, int i,
                             char *out, int *outlen, int *consumed)
{
    char c;
    *outlen = 0;
    out[0] = 0;
    if (i + 1 >= rawlen) {
        out[(*outlen)++] = '$'; out[*outlen] = 0; *consumed = 1; return 0;
    }
    c = raw[i + 1];
    if (c == '?') {
        *outlen = snprintf(out, SH_ARG_LEN, "%d", s->last_status);
        *consumed = 2;
        return 0;
    }
    if (c == '#') {
        *outlen = snprintf(out, SH_ARG_LEN, "%d", s->argc);
        *consumed = 2;
        return 0;
    }
    if (c == '$') {
        *outlen = snprintf(out, SH_ARG_LEN, "%d", ksys_getpid(s->k));
        *consumed = 2;
        return 0;
    }
    if (c == '*' || c == '@') {
        int k, pos = 0, n = s->argc;
        if (s->pos_sp <= 0) n = 0;
        if (n > 9) n = 9;
        for (k = 0; k < n; k++) {
            int l = (int)strlen(s->pos_stack[s->pos_sp - 1].args[k]);
            if (pos + l + 1 < SH_ARG_LEN) {
                if (k > 0) out[pos++] = ' ';
                memcpy(out + pos, s->pos_stack[s->pos_sp - 1].args[k], (size_t)l);
                pos += l;
            }
        }
        out[pos] = 0;
        *outlen = pos;
        *consumed = 2;
        return 0;
    }
    if (c >= '0' && c <= '9') {
        if (c == '0') {
            strcpy(out, "ewsh");
            *outlen = 4;
        } else if (s->pos_sp > 0 && (c - '0') <= s->argc) {
            copy_cstr(out, SH_ARG_LEN, s->pos_stack[s->pos_sp - 1].args[c - '1']);
            *outlen = (int)strlen(out);
        } else {
            out[0] = 0; *outlen = 0;
        }
        *consumed = 2;
        return 0;
    }
    if (c == '{') {
        int j = i + 2;
        char name[SH_VAR_NAME];
        int n = 0;
        while (j < rawlen && raw[j] != '}' && n < SH_VAR_NAME - 1) name[n++] = raw[j++];
        name[n] = 0;
        if (j < rawlen && raw[j] == '}') j++;
        *consumed = j - i;
        if (name[0] == '?' ) { *outlen = snprintf(out, SH_ARG_LEN, "%d", s->last_status); return 0; }
        if (name[0] == '#' ) { *outlen = snprintf(out, SH_ARG_LEN, "%d", s->argc); return 0; }
        if (name[0] >= '1' && name[0] <= '9' && name[1] == 0) {
            if (s->pos_sp > 0 && (name[0] - '0') <= s->argc) strcpy(out, s->pos_stack[s->pos_sp - 1].args[name[0] - '1']);
            *outlen = (int)strlen(out);
            return 0;
        }
        {
            const char *v = sh_getvar(s, name);
            if (v) { copy_cstr(out, SH_ARG_LEN, v); *outlen = (int)strlen(out); }
            else *outlen = 0;
        }
        return 0;
    }
    if (c == '(') {
        /* find matching ')' */
        int p = i + 1, depth = 0;
        char q = 0;
        while (p < rawlen) {
            char d = raw[p];
            if (q == '\'') { if (d == '\'') q = 0; p++; continue; }
            if (q == '"') {
                if (d == '\\' && p + 1 < rawlen) { p += 2; continue; }
                if (d == '"') q = 0;
                p++; continue;
            }
            if (d == '\\' && p + 1 < rawlen) { p += 2; continue; }
            if (d == '\'' || d == '"') { q = d; p++; continue; }
            if (d == '(') { depth++; p++; continue; }
            if (d == ')') { depth--; p++; if (depth <= 0) break; continue; }
            p++;
        }
        if (depth != 0) return -1;   /* unterminated */
        if (i + 2 < rawlen && raw[i + 2] == '(') {
            /* arithmetic $(( ... )) ; p is just after the last ')' */
            int a0 = i + 3, a1 = p - 2;   /* inside (( )) */
            char expr[SH_ARG_LEN];
            int el = a1 - a0, ok = 1, v;
            if (el < 0) el = 0;
            if (el > SH_ARG_LEN - 1) el = SH_ARG_LEN - 1;
            memcpy(expr, raw + a0, (size_t)el); expr[el] = 0;
            v = sh_arith(s, expr, &ok);
            if (!ok) {
                sh_emitf(s, SH_COL_RED, "ewsh: arithmetic syntax error: %s\n", expr);
            }
            *outlen = snprintf(out, SH_ARG_LEN, "%d", v);
            *consumed = p - i;
            return 0;
        }
        {
            int inner = p - 1 - (i + 2);
            int n;
            if (s->cap_sp >= SH_CAP_DEPTH) return -1;
            n = capture_subst(s, raw + i + 2, inner, out, SH_ARG_LEN - 1);
            if (n < 0) return -1;
            *outlen = n;
            *consumed = p - i;
        }
        return 0;
    }
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
        char name[SH_VAR_NAME];
        int j = i + 1, n = 0;
        while (j < rawlen && (raw[j] == '_' || (raw[j] >= 'a' && raw[j] <= 'z') ||
               (raw[j] >= 'A' && raw[j] <= 'Z') || (raw[j] >= '0' && raw[j] <= '9'))) {
            if (n < SH_VAR_NAME - 1) name[n++] = raw[j];
            j++;
        }
        name[n] = 0;
        {
            const char *v = sh_getvar(s, name);
            if (v) { copy_cstr(out, SH_ARG_LEN, v); *outlen = (int)strlen(out); }
            else *outlen = 0;
        }
        *consumed = j - i;
        return 0;
    }
    out[0] = '$'; out[1] = 0;
    *outlen = 1;
    *consumed = 1;
    return 0;
}

static int expand_backtick_str(Shell *s, const char *raw, int rawlen, int i,
                               char *out, int *outlen, int *consumed)
{
    int p = i + 1;
    char inner[SH_ARG_LEN * 2];
    int n = 0;
    while (p < rawlen && raw[p] != '`' && n < (int)sizeof(inner) - 1) {
        if (raw[p] == '\\' && p + 1 < rawlen) { inner[n++] = raw[p + 1]; p += 2; continue; }
        inner[n++] = raw[p++];
    }
    if (p >= rawlen) return -1;
    p++;   /* closing backtick */
    if (s->cap_sp >= SH_CAP_DEPTH) return -1;
    *outlen = capture_subst(s, inner, n, out, SH_ARG_LEN - 1);
    if (*outlen < 0) return -1;
    *consumed = p - i;
    return 0;
}

/* append expansion result, splitting on whitespace when allow_split */
static int append_expanded(ExpCtx *e, const char *tmp, int tl, int allow_split,
                           char **argv, int *argc, int maxargs, int *fields)
{
    int k = 0;
    if (!allow_split) {
        ec_str(e, tmp, tl);
        e->active = 1;
        return 0;
    }
    while (k < tl) {
        char d = tmp[k];
        if (d == ' ' || d == '\t' || d == '\n') {
            if (e->active) {
                if (ec_flush(e, argv, argc, maxargs, fields) < 0) return -1;
            }
            while (k < tl && (tmp[k] == ' ' || tmp[k] == '\t' || tmp[k] == '\n')) k++;
            continue;
        }
        if (!e->active) { e->active = 1; e->cl = 0; }
        while (k < tl && !(tmp[k] == ' ' || tmp[k] == '\t' || tmp[k] == '\n')) {
            ec_ch(e, tmp[k]);
            k++;
        }
        if (k < tl && (tmp[k] == ' ' || tmp[k] == '\t' || tmp[k] == '\n')) {
            /* trailing whitespace inside the expansion ends this field */
            if (ec_flush(e, argv, argc, maxargs, fields) < 0) return -1;
        }
    }
    return 0;
}

/* Expand one raw word into zero or more fields appended to argv. */
static int expand_word(Shell *s, const char *raw, int rawlen, int allow_split,
                       char **argv, int *argc, int maxargs)
{
    ExpCtx e;
    int fields = 0;
    int i = 0;
    char cur[SH_ARG_LEN];

    e.s = s;
    e.cur = cur;
    e.cl = 0;
    e.active = 0;

    while (i < rawlen) {
        char c = raw[i];
        if (c == '\\') {
            if (i + 1 < rawlen) {
                if (raw[i + 1] == '\n') { i += 2; continue; }
                ec_ch(&e, raw[i + 1]);
                i += 2;
                e.active = 1;
            } else {
                ec_ch(&e, '\\');
                i++;
                e.active = 1;
            }
            continue;
        }
        if (c == '\'') {
            i++;
            while (i < rawlen && raw[i] != '\'') { ec_ch(&e, raw[i]); i++; }
            if (i < rawlen) i++;
            e.active = 1;
            continue;
        }
        if (c == '"') {
            i++;
            e.active = 1;
            while (i < rawlen && raw[i] != '"') {
                char d = raw[i];
                if (d == '\\' && i + 1 < rawlen) {
                    char x = raw[i + 1];
                    if (x == '"' || x == '\\' || x == '$' || x == '`') { ec_ch(&e, x); i += 2; continue; }
                    if (x == '\n') { i += 2; continue; }
                    ec_ch(&e, d);
                    i++;
                    continue;
                }
                if (d == '$' && i + 1 < rawlen) {
                    char tmp[SH_ARG_LEN * 2];
                    int tl = 0, consumed = 0;
                    if (expand_dollar_str(s, raw, rawlen, i, tmp, &tl, &consumed) < 0) return -1;
                    ec_str(&e, tmp, tl);
                    i += consumed;
                    continue;
                }
                if (d == '`') {
                    char tmp[SH_ARG_LEN * 2];
                    int tl = 0, consumed = 0;
                    if (expand_backtick_str(s, raw, rawlen, i, tmp, &tl, &consumed) < 0) return -1;
                    ec_str(&e, tmp, tl);
                    i += consumed;
                    continue;
                }
                ec_ch(&e, d);
                i++;
            }
            if (i < rawlen) i++;
            continue;
        }
        if (c == '$' && i + 1 < rawlen) {
            char tmp[SH_ARG_LEN * 2];
            int tl = 0, consumed = 0;
            if (expand_dollar_str(s, raw, rawlen, i, tmp, &tl, &consumed) < 0) return -1;
            if (append_expanded(&e, tmp, tl, allow_split, argv, argc, maxargs, &fields) < 0) return -1;
            i += consumed;
            continue;
        }
        if (c == '`') {
            char tmp[SH_ARG_LEN * 2];
            int tl = 0, consumed = 0;
            if (expand_backtick_str(s, raw, rawlen, i, tmp, &tl, &consumed) < 0) return -1;
            if (append_expanded(&e, tmp, tl, allow_split, argv, argc, maxargs, &fields) < 0) return -1;
            i += consumed;
            continue;
        }
        if (c == '~' && i == 0 && (rawlen == 1 || raw[1] == '/')) {
            const char *home = sh_getvar(s, "HOME");
            if (!home) home = OS_HOME_DIR;
            ec_str(&e, home, (int)strlen(home));
            if (rawlen > 1) { ec_ch(&e, '/'); i += 2; } else i++;
            e.active = 1;
            continue;
        }
        ec_ch(&e, c);
        i++;
        e.active = 1;
    }
    if (e.active) {
        if (ec_flush(&e, argv, argc, maxargs, &fields) < 0) return -1;
    }
    return fields;
}

/* expand raw slice to a single string (no splitting); returns length or -1 */
static int expand_single(Shell *s, const char *raw, int rawlen, char *out, int cap)
{
    char *av[2];
    int ac = 0, base = s->arg_top, n;
    n = expand_word(s, raw, rawlen, 0, av, &ac, 1);
    if (n < 0) { s->arg_top = base; out[0] = 0; return -1; }
    if (ac > 0) { copy_cstr(out, (size_t)cap, av[0]); }
    else out[0] = 0;
    s->arg_top = base;
    return (int)strlen(out);
}

/* ================================================== command substitution */

static int capture_subst(Shell *s, const char *inner, int len, char *out, int outcap)
{
    ShSink saved_sink = s->sink;
    ShInput saved_in = s->in;
    int ci = s->cap_sp++;
    int n;
    char *buf;
    if (ci >= SH_CAP_DEPTH) { s->cap_sp--; return -1; }
    buf = s->cap_pool[ci];
    s->sink.mode = SINK_BUF;
    s->sink.buf = buf;
    s->sink.cap = SH_CAP_SIZE;
    s->sink.len = 0;
    s->sink.overflow = 0;
    s->sink.fd = -1;
    s->in.data = "";
    s->in.len = 0;
    s->in.pos = 0;
    sh_run_text_slot(s, inner, len);
    n = s->sink.len;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    buf[n] = 0;
    if (n > outcap) n = outcap;
    memcpy(out, buf, (size_t)n);
    out[n] = 0;
    s->sink = saved_sink;
    s->in = saved_in;
    s->cap_sp--;
    return n;
}

/* =========================================================== executor */

static int sh_call_builtin(Shell *s, const Builtin *b, int argc, char **argv)
{
    return b->fn(s, argc, argv);
}

static int dispatch_command(Shell *s, int argc, char **argv)
{
    int i;
    const Builtin *b;
    char dummy[8];

    if (argc <= 0) return 0;
    for (i = 0; i < SH_FUNCS; i++) {
        if (s->funcs[i].used && strcmp(s->funcs[i].name, argv[0]) == 0)
            return sh_call_function(s, &s->funcs[i], argc, argv);
    }
    b = sh_find_builtin(argv[0]);
    if (b) return sh_call_builtin(s, b, argc, argv);
    if (strchr(argv[0], '/')) {
        char abs[VFS_PATH_LEN];
        KStat st;
        if (vfs_norm(s->k->cwd, argv[0], abs, (int)sizeof(abs)) < 0) {
            sh_emitf(s, SH_COL_RED, "ewsh: %s: path too long\n", argv[0]);
            return 127;
        }
        if (ksys_stat(s->k, abs, &st) < 0) {
            sh_emitf(s, SH_COL_RED, "ewsh: %s: No such file or directory\n", argv[0]);
            return 127;
        }
        if (st.is_dir) {
            sh_emitf(s, SH_COL_RED, "ewsh: %s: Is a directory\n", argv[0]);
            return 126;
        }
        if (!st.is_exec) {
            sh_emitf(s, SH_COL_RED, "ewsh: %s: Permission denied\n", argv[0]);
            return 126;
        }
        return sh_run_script_file(s, abs, argc - 1, argv + 1);
    }
    sh_emitf(s, SH_COL_RED, "ewsh: %s: command not found (try 'help')\n", argv[0]);
    (void)dummy;
    return 127;
}

static int exec_simple(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int i = *pi, start = *pi;
    int words[SH_ARGV_MAX + 2];
    int nwords = 0;
    int rop[4], rword[4], nredir = 0;
    int end_tok = start - 1;
    int saved_top = s->arg_top;
    char *argv[SH_ARGV_MAX + 2];
    int argc = 0;
    char w0[SH_ARG_LEN];
    int ai;
    char aname[8][SH_VAR_NAME];
    char aval[8][SH_ARG_LEN];
    int nav = 0;

    while (i < limit) {
        int k = sl->tok[i].kind;
        if (k == TK_WORD) {
            if (nwords < SH_ARGV_MAX) { words[nwords++] = i; end_tok = i; }
            i++;
        } else if (k == TK_GT || k == TK_GTGT || k == TK_LT) {
            if (nredir < 4 && i + 1 < limit && sl->tok[i + 1].kind == TK_WORD) {
                rop[nredir] = k;
                rword[nredir] = i + 1;
                nredir++;
                end_tok = i + 1;
                i += 2;
            } else {
                if (run) sh_emit(s, "ewsh: syntax error: redirection needs a file name\n", 50, SH_COL_RED);
                i++;
                *pi = i;
                return 2;
            }
        } else break;
    }
    *pi = i;
    if (!run) return 0;
    if (nwords == 0 && nredir == 0) return 0;
    s->io_error = 0;

    /* ---- alias expansion on the first word ---- */
    if (nwords > 0) {
        int plain = 1, k;
        raw_word(sl, words[0], w0, sizeof(w0));
        for (k = 0; w0[k]; k++) {
            char c = w0[k];
            if (c == '$' || c == '\'' || c == '"' || c == '\\' || c == '=' || c == '`') { plain = 0; break; }
        }
        if (plain && w0[0]) {
            ShAlias *al = find_alias(s, w0);
            if (al) {
                int tl = 0, eoff, l;
                char *txt = sh_alias_buf[s->depth];
                if (s->depth + 1 > SH_SLOT_DEPTH) {
                    sh_emit(s, "ewsh: alias nesting too deep\n", 29, SH_COL_RED);
                    s->arg_top = saved_top;
                    return 1;
                }
                l = (int)strlen(al->val);
                if (l > SH_SCRIPT_MAX - 8) l = SH_SCRIPT_MAX - 8;
                memcpy(txt, al->val, (size_t)l);
                tl = l;
                txt[tl++] = ' ';
                eoff = sl->tok[end_tok].off + sl->tok[end_tok].len;
                for (l = sl->tok[words[0]].off + sl->tok[words[0]].len; l < eoff && tl < SH_SCRIPT_MAX - 1; l++)
                    txt[tl++] = sl->src[l];
                txt[tl] = 0;
                s->arg_top = saved_top;
                return sh_run_text_slot(s, txt, tl);
            }
        }
    }

    /* ---- leading NAME=value assignments ---- */
    ai = 0;
    while (ai < nwords && nav < 8) {
        int eq = 0;
        raw_word(sl, words[ai], w0, sizeof(w0));
        if (!sh_is_assignment(w0, &eq)) break;
        {
            char vbuf[SH_ARG_LEN];
            if (expand_single(s, w0 + eq + 1, (int)strlen(w0) - eq - 1, vbuf, sizeof(vbuf)) < 0) {
                s->arg_top = saved_top;
                return 1;
            }
            copy_cstr(aname[nav], sizeof(aname[nav]), w0);
            aname[nav][eq < SH_VAR_NAME ? eq : SH_VAR_NAME - 1] = 0;
            copy_cstr(aval[nav], sizeof(aval[nav]), vbuf);
            nav++;
            ai++;
        }
    }
    if (ai == nwords && nav > 0 && nredir == 0) {
        int k;
        for (k = 0; k < nav; k++) sh_setvar(s, aname[k], aval[k], 0);
        s->arg_top = saved_top;
        return 0;
    }
    {
        int k;
        for (k = 0; k < nav; k++) sh_setvar(s, aname[k], aval[k], 0);
    }

    /* ---- expand remaining words into argv ---- */
    {
        int w;
        char *wb = sh_word_buf[s->depth];
        for (w = ai; w < nwords; w++) {
            raw_word(sl, words[w], wb, SH_SCRIPT_MAX);
            if (expand_word(s, wb, (int)strlen(wb), 1, argv, &argc, SH_ARGV_MAX) < 0) {
                sh_emit(s, "ewsh: expansion failed (too many words)\n", 40, SH_COL_RED);
                s->arg_top = saved_top;
                return 1;
            }
        }
    }
    argv[argc] = NULL;

    /* ---- redirections ---- */
    {
        char out_path[VFS_PATH_LEN], in_path[VFS_PATH_LEN];
        int out_append = 0, has_out = 0, has_in = 0;
        int r, out_fd = -1;
        ShSink saved_sink = s->sink;
        ShInput saved_in = s->in;
        int in_cap = -1;
        int status;

        out_path[0] = 0;
        in_path[0] = 0;
        for (r = 0; r < nredir; r++) {
            char *rb = sh_word_buf[s->depth];
            char ep[VFS_PATH_LEN];
            raw_word(sl, rword[r], rb, SH_SCRIPT_MAX);
            if (expand_single(s, rb, (int)strlen(rb), ep, sizeof(ep)) < 0) {
                s->arg_top = saved_top;
                return 1;
            }
            if (rop[r] == TK_LT) {
                if (!ep[0]) { sh_emit(s, "ewsh: missing input file\n", 25, SH_COL_RED); s->arg_top = saved_top; return 1; }
                copy_cstr(in_path, sizeof(in_path), ep);
                has_in = 1;
            } else {
                if (!ep[0]) { sh_emit(s, "ewsh: missing output file\n", 27, SH_COL_RED); s->arg_top = saved_top; return 1; }
                copy_cstr(out_path, sizeof(out_path), ep);
                has_out = 1;
                out_append = (rop[r] == TK_GTGT);
            }
        }
        if (has_in) {
            int n;
            if (s->cap_sp >= SH_CAP_DEPTH) {
                sh_emit(s, "ewsh: too many nested redirections\n", 36, SH_COL_RED);
                s->arg_top = saved_top;
                return 1;
            }
            in_cap = s->cap_sp++;
            n = sh_read_file(s, in_path, s->cap_pool[in_cap], SH_CAP_SIZE);
            if (n < 0) {
                int rc = n;
                s->cap_sp--;
                sh_errno_msg(s, argv[0] ? argv[0] : "ewsh", in_path, rc);
                s->arg_top = saved_top;
                return 1;
            }
            s->in.data = s->cap_pool[in_cap];
            s->in.len = n;
            s->in.pos = 0;
        }
        if (has_out) {
            out_fd = ksys_open(s->k, out_path, O_WRONLY | O_CREAT | (out_append ? O_APPEND : O_TRUNC));
            if (out_fd < 0) {
                sh_errno_msg(s, argv[0] ? argv[0] : "ewsh", out_path, out_fd);
                if (in_cap >= 0) s->cap_sp--;
                s->arg_top = saved_top;
                return 1;
            }
            s->sink.mode = SINK_FD;
            s->sink.fd = out_fd;
            s->sink.buf = NULL;
            s->sink.cap = 0;
            s->sink.len = 0;
        }

        status = dispatch_command(s, argc, argv);

        if (out_fd >= 0) ksys_close(s->k, out_fd);
        s->sink = saved_sink;
        if (s->io_error < 0) {
            sh_errno_msg(s, argv[0] ? argv[0] : "ewsh", out_path, s->io_error);
            s->io_error = 0;
            if (status == 0) status = 1;
        }
        s->in = saved_in;
        if (in_cap >= 0) s->cap_sp--;
        s->arg_top = saved_top;
        return status;
    }
}

/* ------------------------------------------------------------- compound */

static int exec_if(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int taken = 0, result = 0, ctrl = 0;

    (*pi)++;   /* if */
    for (;;) {
        int stop = 0;
        int cond_run = run && !taken && !ctrl;
        int cond_st = exec_list(s, sl, pi, limit, STOP_THEN | STOP_ELIF | STOP_ELSE | STOP_FI, cond_run, &stop);
        if (s->loop_break || s->loop_continue) ctrl = 1;
        if (ctrl && stop == 0)
            exec_list(s, sl, pi, limit, STOP_THEN | STOP_ELIF | STOP_ELSE | STOP_FI, 0, &stop);
        if (stop != STOP_THEN) {
            if (run) sh_emit(s, "ewsh: syntax error: if without then\n", 35, SH_COL_RED);
            return 2;
        }
        (*pi)++;
        {
            int body_run = cond_run && cond_st == 0 && !ctrl;
            int body_st = exec_list(s, sl, pi, limit, STOP_ELIF | STOP_ELSE | STOP_FI, body_run, &stop);
            if (body_run) { taken = 1; result = body_st; }
            if (s->loop_break || s->loop_continue) ctrl = 1;
            if (ctrl && stop == 0) {
                if (!taken) taken = 1;
                exec_list(s, sl, pi, limit, STOP_ELIF | STOP_ELSE | STOP_FI, 0, &stop);
            }
        }
        if (stop == STOP_ELIF) {
            if (ctrl) taken = 1;
            (*pi)++;
            continue;
        }
        if (stop == STOP_ELSE) {
            int else_run;
            (*pi)++;
            else_run = run && !taken && !ctrl;
            {
                int est = exec_list(s, sl, pi, limit, STOP_FI, else_run, &stop);
                if (else_run) { result = est; taken = 1; }
                if (s->loop_break || s->loop_continue) ctrl = 1;
                if (ctrl && stop == 0) {
                    if (!taken) taken = 1;
                    exec_list(s, sl, pi, limit, STOP_FI, 0, &stop);
                }
            }
            if (stop != STOP_FI) {
                if (run) sh_emit(s, "ewsh: syntax error: missing fi\n", 30, SH_COL_RED);
                return 2;
            }
            break;
        }
        if (stop == STOP_FI) break;
        if (run) sh_emit(s, "ewsh: syntax error: missing fi\n", 30, SH_COL_RED);
        return 2;
    }
    if (*pi < limit && word_is(sl, *pi, "fi")) (*pi)++;
    return run ? (taken ? result : 0) : 0;
}

static int exec_group(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int stop = 0, st;
    (*pi)++;   /* { */
    st = exec_list(s, sl, pi, limit, STOP_BRACE, run, &stop);
    if ((s->loop_break || s->loop_continue) && stop == 0)
        exec_list(s, sl, pi, limit, STOP_BRACE, 0, &stop);
    if (stop == STOP_BRACE) (*pi)++;
    else if (run) sh_emit(s, "ewsh: syntax error: missing }\n", 29, SH_COL_RED);
    return st;
}

static int exec_loopctl(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int is_break = word_is(sl, *pi, "break");
    (void)limit;
    (*pi)++;
    if (!run) return 0;
    if (!s->in_loop) {
        sh_emitf(s, SH_COL_RED, "ewsh: %s: only meaningful in a 'for' or 'while' loop\n",
                 is_break ? "break" : "continue");
        return 1;
    }
    if (is_break) s->loop_break = 1;
    else s->loop_continue = 1;
    return 0;
}

static void def_function(Shell *s, ShSlot *sl, int name_idx, int brace_idx, int limit, int *pi, int run)
{
    int body_start = brace_idx + 1;
    int end = find_close(sl, body_start, limit, "}");
    char name[16];
    int k, slot = -1;
    raw_word(sl, name_idx, name, sizeof(name));
    if (end < 0) {
        if (run) sh_emit(s, "ewsh: syntax error: function missing }\n", 39, SH_COL_RED);
        *pi = limit;
        return;
    }
    *pi = end + 1;
    if (!run) return;
    for (k = 0; k < SH_FUNCS; k++) {
        if (s->funcs[k].used && strcmp(s->funcs[k].name, name) == 0) { slot = k; break; }
        if (!s->funcs[k].used && slot < 0) slot = k;
    }
    if (slot < 0) {
        sh_emit(s, "ewsh: too many functions (max 8)\n", 32, SH_COL_RED);
        return;
    }
    memset(&s->funcs[slot], 0, sizeof(ShFunc));
    copy_cstr(s->funcs[slot].name, sizeof(s->funcs[slot].name), name);
    s->funcs[slot].used = 1;
    {
        int bs = (body_start < end) ? sl->tok[body_start].off : sl->tok[end].off;
        int be = sl->tok[end].off;
        int bl = be - bs;
        if (bl < 0) bl = 0;
        if (bl > (int)sizeof(s->funcs[slot].body) - 1) bl = (int)sizeof(s->funcs[slot].body) - 1;
        memcpy(s->funcs[slot].body, sl->src + bs, (size_t)bl);
        s->funcs[slot].body[bl] = 0;
    }
}

static int exec_for(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int i = *pi + 1;
    char vname[SH_VAR_NAME];
    int list_start, list_end, has_in = 0;
    int body_start, body_end, do_idx;
    int result = 0;

    if (i >= limit || sl->tok[i].kind != TK_WORD) {
        if (run) sh_emit(s, "ewsh: syntax error: for needs a variable name\n", 45, SH_COL_RED);
        *pi = limit;
        return 2;
    }
    raw_word(sl, i, vname, sizeof(vname));
    i++;
    while (i < limit && sl->tok[i].kind == TK_NEWLINE) i++;
    list_start = list_end = i;
    if (i < limit && word_is(sl, i, "in")) {
        has_in = 1;
        i++;
        list_start = i;
        while (i < limit && sl->tok[i].kind != TK_SEMI && sl->tok[i].kind != TK_NEWLINE) i++;
        list_end = i;
    }
    while (i < limit && (sl->tok[i].kind == TK_SEMI || sl->tok[i].kind == TK_NEWLINE)) i++;
    do_idx = i;
    if (do_idx >= limit || !word_is(sl, do_idx, "do")) {
        if (run) sh_emit(s, "ewsh: syntax error: for without do\n", 34, SH_COL_RED);
        *pi = limit;
        return 2;
    }
    body_start = do_idx + 1;
    body_end = find_close(sl, body_start, limit, "done");
    if (body_end < 0) {
        if (run) sh_emit(s, "ewsh: syntax error: missing done\n", 32, SH_COL_RED);
        *pi = limit;
        return 2;
    }
    *pi = body_end + 1;
    if (!run) return 0;

    if (has_in) {
        int t;
        for (t = list_start; t < list_end; t++) {
            char *rb = sh_word_buf[s->depth];
            char *vals[SH_ARGV_MAX];
            int nv = 0, k, base;
            int bstop = 0, bst, bi;
            if (sl->tok[t].kind != TK_WORD) continue;
            base = s->arg_top;
            raw_word(sl, t, rb, SH_SCRIPT_MAX);
            if (expand_word(s, rb, (int)strlen(rb), 1, vals, &nv, SH_ARGV_MAX) < 0) nv = 0;
            for (k = 0; k < nv; k++) {
                sh_setvar(s, vname, vals[k], 0);
                s->in_loop++;
                bi = body_start;
                bst = exec_list(s, sl, &bi, body_end, 0, 1, &bstop);
                s->in_loop--;
                if (s->loop_break) { s->loop_break = 0; s->loop_continue = 0; s->arg_top = base; return result; }
                if (s->loop_continue) { s->loop_continue = 0; continue; }
                result = bst;
            }
            s->arg_top = base;
            if (s->loop_break) { s->loop_break = 0; s->loop_continue = 0; break; }
        }
        return result;
    }
    /* for VAR; do ... done  ->  iterate positional args */
    {
        int n = (s->pos_sp > 0) ? s->argc : 0;
        int k;
        if (n > 9) n = 9;
        for (k = 0; k < n; k++) {
            int bstop = 0, bst, bi;
            char tmp[48];
            copy_cstr(tmp, sizeof(tmp), s->pos_stack[s->pos_sp - 1].args[k]);
            sh_setvar(s, vname, tmp, 0);
            s->in_loop++;
            bi = body_start;
            bst = exec_list(s, sl, &bi, body_end, 0, 1, &bstop);
            s->in_loop--;
            if (s->loop_break) { s->loop_break = 0; s->loop_continue = 0; return result; }
            if (s->loop_continue) { s->loop_continue = 0; continue; }
            result = bst;
        }
    }
    return result;
}

static int exec_while(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int i = *pi + 1;
    int cond_start = i, cond_end, do_idx, body_start, body_end;
    int result = 0, iter = 0;

    do_idx = find_do(sl, cond_start, limit);
    if (do_idx < 0) {
        if (run) sh_emit(s, "ewsh: syntax error: while without do\n", 36, SH_COL_RED);
        *pi = limit;
        return 2;
    }
    cond_end = do_idx;
    body_start = do_idx + 1;
    body_end = find_close(sl, body_start, limit, "done");
    if (body_end < 0) {
        if (run) sh_emit(s, "ewsh: syntax error: missing done\n", 32, SH_COL_RED);
        *pi = limit;
        return 2;
    }
    *pi = body_end + 1;
    if (!run) return 0;

    for (;;) {
        int ci = cond_start, cstop = 0, cst;
        int bi, bstop = 0, bst;
        if (++iter > SH_LOOP_LIMIT) {
            sh_emitf(s, SH_COL_RED, "ewsh: while: loop limit (%d) exceeded\n", SH_LOOP_LIMIT);
            break;
        }
        cst = exec_list(s, sl, &ci, cond_end, 0, 1, &cstop);
        if (s->loop_break || s->loop_continue) { s->loop_break = 0; s->loop_continue = 0; break; }
        if (cst != 0) break;
        (void)bst;
        s->in_loop++;
        bi = body_start;
        bst = exec_list(s, sl, &bi, body_end, 0, 1, &bstop);
        s->in_loop--;
        if (s->loop_break) { s->loop_break = 0; s->loop_continue = 0; result = bst; break; }
        if (s->loop_continue) { s->loop_continue = 0; result = bst; continue; }
        result = bst;
    }
    return result;
}

static int exec_command(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int i = *pi;
    if (i >= limit) return 0;
    if (sl->tok[i].kind == TK_WORD) {
        if (word_is(sl, i, "if")) return exec_if(s, sl, pi, limit, run);
        if (word_is(sl, i, "for")) return exec_for(s, sl, pi, limit, run);
        if (word_is(sl, i, "while")) return exec_while(s, sl, pi, limit, run);
        if (word_is(sl, i, "{")) return exec_group(s, sl, pi, limit, run);
        if (word_is(sl, i, "break") || word_is(sl, i, "continue"))
            return exec_loopctl(s, sl, pi, limit, run);
        if (i + 2 < limit && sl->tok[i + 1].kind == TK_LPAREN && sl->tok[i + 2].kind == TK_RPAREN) {
            int j = i + 3;
            while (j < limit && sl->tok[j].kind == TK_NEWLINE) j++;
            if (j < limit && word_is(sl, j, "{")) {
                def_function(s, sl, i, j, limit, pi, run);
                return 0;
            }
        }
        if (word_is(sl, i, "function") && i + 2 < limit && sl->tok[i + 1].kind == TK_WORD) {
            int j = i + 2;
            while (j < limit && sl->tok[j].kind == TK_NEWLINE) j++;
            if (j < limit && word_is(sl, j, "{")) {
                def_function(s, sl, i + 1, j, limit, pi, run);
                return 0;
            }
        }
    }
    return exec_simple(s, sl, pi, limit, run);
}

static int exec_pipeline(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int stage = 0, status = 0;
    ShSink outer_sink = s->sink;
    ShInput outer_in = s->in;
    int have_pipe_in = 0;

    for (;;) {
        int fds[2] = { -1, -1 };
        int has_pipe;
        int n;

        if (run) {
            if (ksys_pipe(s->k, fds) < 0) {
                sh_emit(s, "ewsh: pipe: cannot create pipe\n", 31, SH_COL_RED);
                while (*pi < limit && sl->tok[*pi].kind != TK_SEMI && sl->tok[*pi].kind != TK_NEWLINE &&
                       sl->tok[*pi].kind != TK_AND && sl->tok[*pi].kind != TK_OR && sl->tok[*pi].kind != TK_EOF)
                    (*pi)++;
                s->sink = outer_sink;
                s->in = outer_in;
                return 1;
            }
            s->sink.mode = SINK_FD;
            s->sink.fd = fds[1];
            s->sink.buf = NULL;
            s->sink.cap = 0;
            s->sink.len = 0;
            if (stage > 0) {
                s->in.data = s->pipe_buf;
                s->in.len = have_pipe_in;
                s->in.pos = 0;
            }
        }
        status = exec_command(s, sl, pi, limit, run);
        if (!run) {
            /* skip mode: consume until next PIPE or end of pipeline */
            has_pipe = (*pi < limit && sl->tok[*pi].kind == TK_PIPE);
            if (has_pipe) {
                (*pi)++;
                stage++;
                if (stage >= SH_PIPE_STAGES) {
                    sh_emit(s, "ewsh: pipeline: too many stages (max 4)\n", 40, SH_COL_RED);
                    while (*pi < limit && sl->tok[*pi].kind != TK_SEMI && sl->tok[*pi].kind != TK_NEWLINE &&
                           sl->tok[*pi].kind != TK_AND && sl->tok[*pi].kind != TK_OR && sl->tok[*pi].kind != TK_EOF)
                        (*pi)++;
                    return 2;
                }
                continue;
            }
            return 0;
        }
        ksys_close(s->k, fds[1]);
        n = 0;
        while (n < (int)sizeof(s->pipe_buf) - 1) {
            int r = ksys_read(s->k, fds[0], s->pipe_buf + n, (int)sizeof(s->pipe_buf) - 1 - n);
            if (r <= 0) break;
            n += r;
        }
        s->pipe_buf[n] = 0;
        ksys_close(s->k, fds[0]);
        has_pipe = (*pi < limit && sl->tok[*pi].kind == TK_PIPE);
        if (has_pipe) {
            (*pi)++;
            while (*pi < limit && sl->tok[*pi].kind == TK_NEWLINE) (*pi)++;
            have_pipe_in = n;
            s->sink = outer_sink;
            stage++;
            if (stage >= SH_PIPE_STAGES) {
                sh_emit(s, "ewsh: pipeline: too many stages (max 4)\n", 40, SH_COL_RED);
                while (*pi < limit && sl->tok[*pi].kind != TK_SEMI && sl->tok[*pi].kind != TK_NEWLINE &&
                       sl->tok[*pi].kind != TK_AND && sl->tok[*pi].kind != TK_OR && sl->tok[*pi].kind != TK_EOF)
                    (*pi)++;
                s->sink = outer_sink;
                s->in = outer_in;
                return 2;
            }
            continue;
        }
        s->sink = outer_sink;
        s->in = outer_in;
        if (n > 0) sh_emit(s, s->pipe_buf, n, SH_COL_DEFAULT);
        return status;
    }
}

static int exec_and_or(Shell *s, ShSlot *sl, int *pi, int limit, int run)
{
    int status = exec_pipeline(s, sl, pi, limit, run);
    if (run) s->last_status = status;
    while (*pi < limit && (sl->tok[*pi].kind == TK_AND || sl->tok[*pi].kind == TK_OR)) {
        int op = sl->tok[*pi].kind;
        int nrun, st;
        (*pi)++;
        while (*pi < limit && sl->tok[*pi].kind == TK_NEWLINE) (*pi)++;
        nrun = run && (op == TK_AND ? status == 0 : status != 0);
        st = exec_pipeline(s, sl, pi, limit, nrun);
        if (nrun) {
            status = st;
            s->last_status = status;
        }
    }
    return status;
}

static int exec_list(Shell *s, ShSlot *sl, int *pi, int limit, int stops, int run, int *stop_out)
{
    int i = *pi, status = 0;
    if (stop_out) *stop_out = 0;
    for (;;) {
        while (i < limit && (sl->tok[i].kind == TK_NEWLINE || sl->tok[i].kind == TK_SEMI)) i++;
        if (i >= limit || sl->tok[i].kind == TK_EOF) { *pi = i; return status; }
        if (sl->tok[i].kind == TK_WORD) {
            int sw = stop_bit(sl, i);
            if (sw && (stops & sw)) {
                if (stop_out) *stop_out = sw;
                *pi = i;
                return status;
            }
            if (sw && !stops) {
                /* unexpected closer like a stray fi/done */
                if (run) sh_emitf(s, SH_COL_RED, "ewsh: syntax error near '%s'\n",
                                  sw == STOP_FI ? "fi" : sw == STOP_DONE ? "done" : sw == STOP_BRACE ? "}" : "keyword");
                i++;
                status = 2;
                continue;
            }
        }
        status = exec_and_or(s, sl, &i, limit, run);
        if (s->loop_break || s->loop_continue) { *pi = i; return status; }
        if (i < limit && (sl->tok[i].kind == TK_SEMI || sl->tok[i].kind == TK_NEWLINE)) { i++; continue; }
        if (i >= limit || sl->tok[i].kind == TK_EOF) { *pi = i; return status; }
        if (sl->tok[i].kind == TK_WORD) {
            int sw = stop_bit(sl, i);
            if (sw && (stops & sw)) {
                if (stop_out) *stop_out = sw;
                *pi = i;
                return status;
            }
        }
        if (sl->tok[i].kind == TK_RPAREN) { i++; continue; }
        /* unexpected token: report syntax error and resync */
        if (run) {
            char tb[12];
            int l = sl->tok[i].len < 10 ? sl->tok[i].len : 10;
            memcpy(tb, sl->src + sl->tok[i].off, (size_t)l);
            tb[l] = 0;
            sh_emitf(s, SH_COL_RED, "ewsh: syntax error near '%s'\n", tb);
        }
        status = 2;
        i++;
    }
}

/* -------------------------------------------------------------- functions */

int sh_push_args(Shell *s, int argc, char **argv)
{
    ShPos *p;
    int i;
    if (s->pos_sp >= SH_FUNC_DEPTH) return -1;
    p = &s->pos_stack[s->pos_sp++];
    memset(p, 0, sizeof(*p));
    if (argc > 9) argc = 9;
    p->argc = argc;
    for (i = 0; i < argc; i++) {
        copy_cstr(p->args[i], sizeof(p->args[i]), argv[i]);
    }
    s->argc = p->argc;
    return 0;
}

void sh_pop_args(Shell *s)
{
    if (s->pos_sp > 0) s->pos_sp--;
    s->argc = s->pos_sp > 0 ? s->pos_stack[s->pos_sp - 1].argc : 0;
}

int sh_call_function(Shell *s, ShFunc *fn, int argc, char **argv)
{
    int st;
    if (s->func_depth >= SH_FUNC_DEPTH) {
        sh_emitf(s, SH_COL_RED, "ewsh: %s: function recursion too deep\n", fn->name);
        return 1;
    }
    if (sh_push_args(s, argc - 1, argv + 1) < 0) {
        sh_emit(s, "ewsh: too many nested calls\n", 27, SH_COL_RED);
        return 1;
    }
    s->func_depth++;
    st = sh_run_text_slot(s, fn->body, (int)strlen(fn->body));
    s->func_depth--;
    sh_pop_args(s);
    return st;
}

int sh_run_text_slot(Shell *s, const char *text, int len)
{
    ShSlot *sl;
    int i = 0, stop = 0, st;
    if (s->depth + 1 > SH_SLOT_DEPTH) {
        sh_emit(s, "ewsh: nesting too deep (max 4 levels)\n", 38, SH_COL_RED);
        return 1;
    }
    sl = &s->slots[s->depth + 1];
    if (len < 0) len = (int)strlen(text);
    if (len > SH_SCRIPT_MAX - 1) len = SH_SCRIPT_MAX - 1;
    memcpy(sl->src, text, (size_t)len);
    sl->src[len] = 0;
    slot_tokenize(sl);
    if (sl->overflow) {
        sh_emit(s, "ewsh: script too complex (token limit)\n", 38, SH_COL_RED);
    }
    s->depth++;
    st = exec_list(s, sl, &i, sl->ntok, 0, 1, &stop);
    s->depth--;
    return st;
}

int sh_run_script_file(Shell *s, const char *path, int argc, char **argv)
{
    static char sbuf[SH_SCRIPT_MAX];
    int n, st;
    n = sh_read_file(s, path, sbuf, SH_SCRIPT_MAX);
    if (n < 0) {
        sh_errno_msg(s, "sh", path, n);
        return 1;
    }
    if (sh_push_args(s, argc, argv) < 0) {
        sh_emit(s, "ewsh: too many nested calls\n", 27, SH_COL_RED);
        return 1;
    }
    s->func_depth++;
    st = sh_run_text_slot(s, sbuf, n);
    s->func_depth--;
    sh_pop_args(s);
    return st;
}

/* --------------------------------------------------------------- files */

int sh_read_file(Shell *s, const char *path, char *buf, int cap)
{
    int fd, total = 0;
    if (cap <= 0) return -22;
    fd = ksys_open(s->k, path, O_RDONLY);
    if (fd < 0) return fd;
    while (total < cap - 1) {
        int n = ksys_read(s->k, fd, buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += n;
        if (total >= cap - 1) break;
    }
    buf[total] = 0;
    ksys_close(s->k, fd);
    return total;
}

int sh_write_file(Shell *s, const char *path, const char *data, int len, int append)
{
    int fd = ksys_open(s->k, path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC));
    int w;
    if (fd < 0) return fd;
    w = ksys_write(s->k, fd, data, len);
    ksys_close(s->k, fd);
    return w;
}

/* ============================================================ completion */

static char comp_cand[40][48];
static int comp_n;
static int comp_plen;
static const char *comp_prefix;

static int comp_has(const char *t)
{
    int i;
    for (i = 0; i < comp_n; i++) if (strcmp(comp_cand[i], t) == 0) return 1;
    return 0;
}

static void comp_push(const char *t)
{
    if (comp_n >= 40) return;
    if (comp_has(t)) return;
    copy_cstr(comp_cand[comp_n], sizeof(comp_cand[comp_n]), t);
    comp_n++;
}

static void comp_add_text(const char *t)
{
    if (comp_n >= 40) return;
    if (strncmp(t, comp_prefix, (size_t)comp_plen) != 0) return;
    comp_push(t);
}

static void path_list_cb(void *ud, const char *name, Vnode *node, int is_dir, int is_exec, int size)
{
    char cand[48];
    const char *dp = (const char *)ud;
    int dl = (int)strlen(dp);
    (void)node; (void)is_exec; (void)size;
    if (name[0] == '.' && comp_prefix[0] != '.') return;
    if (strncmp(name, comp_prefix, (size_t)comp_plen) != 0) return;
    if (dl + (int)strlen(name) + 2 >= (int)sizeof(cand)) return;
    memcpy(cand, dp, (size_t)dl);
    strcpy(cand + dl, name);
    if (is_dir) strcat(cand, "/");
    comp_push(cand);
}

static void sort_cands(void)
{
    int i, j;
    for (i = 1; i < comp_n; i++) {
        char key[48];
        strcpy(key, comp_cand[i]);
        j = i - 1;
        while (j >= 0 && strcmp(comp_cand[j], key) > 0) {
            strcpy(comp_cand[j + 1], comp_cand[j]);
            j--;
        }
        strcpy(comp_cand[j + 1], key);
    }
}

static void cmd_list_cb(void *ud, const char *name, Vnode *node, int is_dir, int is_exec, int size)
{
    (void)ud; (void)node; (void)is_dir; (void)size;
    if (!is_exec) return;
    comp_add_text(name);
}

int shell_complete(Shell *s, char *line, int *lenp, int maxlen)
{
    int len = *lenp;
    int ws = len, i;
    int is_first = 1;
    char word[SH_LINE_MAX];
    int wl;

    /* find the word being completed (rough quote-unaware scan) */
    while (ws > 0 && line[ws - 1] != ' ' && line[ws - 1] != '\t') ws--;
    for (i = 0; i < ws; i++) if (line[i] != ' ' && line[i] != '\t') is_first = 0;
    wl = len - ws;
    if (wl > SH_LINE_MAX - 1) wl = SH_LINE_MAX - 1;
    memcpy(word, line + ws, (size_t)wl);
    word[wl] = 0;

    comp_n = 0;

    if (is_first) {
        const Builtin *b;
        comp_prefix = word;
        comp_plen = wl;
        for (b = ew_builtins; b->name; b++) comp_add_text(b->name);
        for (i = 0; i < SH_FUNCS; i++) if (s->funcs[i].used) comp_add_text(s->funcs[i].name);
        for (i = 0; i < SH_ALIASES; i++) if (s->aliases[i].used) comp_add_text(s->aliases[i].name);
        /* also list /bin entries through the syscall layer */
        ksys_list(s->k, "/bin", cmd_list_cb, NULL);
        sort_cands();
    } else {
        /* path completion */
        char dirpart[VFS_PATH_LEN], prefix[VFS_PATH_LEN], abs[VFS_PATH_LEN];
        int slash = -1;
        for (i = 0; i < wl; i++) if (word[i] == '/') slash = i;
        if (slash >= 0) {
            int dl = slash + 1;
            if (dl > VFS_PATH_LEN - 1) dl = VFS_PATH_LEN - 1;
            memcpy(dirpart, word, (size_t)dl);
            dirpart[dl] = 0;
            copy_cstr(prefix, sizeof(prefix), word + slash + 1);
        } else {
            dirpart[0] = 0;
            copy_cstr(prefix, sizeof(prefix), word);
        }
        /* ~ expansion in the directory part */
        if (dirpart[0] == '~') {
            char tmp[VFS_PATH_LEN];
            const char *home = sh_getvar(s, "HOME");
            size_t hl, tl;
            if (!home) home = OS_HOME_DIR;
            hl = strlen(home);
            if (hl > sizeof(tmp) - 1) hl = sizeof(tmp) - 1;
            memcpy(tmp, home, hl);
            tl = strlen(dirpart + 1);
            if (tl > sizeof(tmp) - 1 - hl) tl = sizeof(tmp) - 1 - hl;
            memcpy(tmp + hl, dirpart + 1, tl);
            tmp[hl + tl] = 0;
            memcpy(dirpart, tmp, hl + tl + 1);
        }
        comp_plen = (int)strlen(prefix);
        comp_prefix = prefix;
        comp_n = 0;
        if (vfs_norm(s->k->cwd, dirpart[0] ? dirpart : ".", abs, (int)sizeof(abs)) >= 0) {
            ksys_list(s->k, abs, path_list_cb, (void *)dirpart);
        }
        sort_cands();
        sort_cands();
    }

    if (comp_n == 0) return 0;
    if (comp_n == 1) {
        int cl = (int)strlen(comp_cand[0]);
        int add_space = comp_cand[0][cl - 1] != '/';
        if (ws + cl + add_space < maxlen) {
            memcpy(line + ws, comp_cand[0], (size_t)cl);
            if (add_space) line[ws + cl] = ' ';
            len = ws + cl + (add_space ? 1 : 0);
            line[len] = 0;
            *lenp = len;
        }
        return 1;
    }
    /* several candidates: extend to longest common prefix */
    {
        int lcp = (int)strlen(comp_cand[0]), k;
        for (i = 1; i < comp_n; i++) {
            int l = (int)strlen(comp_cand[i]);
            int j = 0;
            if (l < lcp) lcp = l;
            while (j < lcp && comp_cand[0][j] == comp_cand[i][j]) j++;
            lcp = j;
        }
        (void)k;
        if (lcp > comp_plen && ws + lcp < maxlen) {
            memcpy(line + ws, comp_cand[0], (size_t)lcp);
            len = ws + lcp;
            line[len] = 0;
            *lenp = len;
        }
    }
    /* list candidates */
    sh_emit(s, "\n", 1, SH_COL_DEFAULT);
    {
        int col = 0;
        for (i = 0; i < comp_n; i++) {
            int cl = (int)strlen(comp_cand[i]);
            if (col > 0 && col + cl + 2 > 42) {
                sh_emit(s, "\n", 1, SH_COL_DEFAULT);
                col = 0;
            }
            sh_emit(s, comp_cand[i], cl, SH_COL_CYAN);
            sh_emit(s, "  ", 2, SH_COL_DEFAULT);
            col += cl + 2;
        }
        sh_emit(s, "\n", 1, SH_COL_DEFAULT);
    }
    return 2;
}

/* ============================================================== history */

void shell_hist_add(Shell *s, const char *line)
{
    int l;
    if (!line[0]) return;
    if (s->hist_n > 0 && strcmp(s->hist[s->hist_n - 1], line) == 0) return;
    if (s->hist_n >= SH_HISTORY) {
        memmove(s->hist[0], s->hist[1], (size_t)(SH_HISTORY - 1) * SH_LINE_MAX);
        s->hist_n = SH_HISTORY - 1;
    }
    l = (int)strlen(line);
    if (l > SH_LINE_MAX - 1) l = SH_LINE_MAX - 1;
    memcpy(s->hist[s->hist_n], line, (size_t)l);
    s->hist[s->hist_n][l] = 0;
    s->hist_n++;
}

const char *shell_hist_get(const Shell *s, int idx)
{
    if (idx < 0 || idx >= s->hist_n) return NULL;
    return s->hist[idx];
}

/* ============================================================ public API */

static void shell_set_defaults(Shell *s)
{
    sh_setvar(s, "USER", OS_USER_NAME, 1);
    sh_setvar(s, "HOME", OS_HOME_DIR, 1);
    sh_setvar(s, "HOSTNAME", OS_HOST_NAME, 1);
    sh_setvar(s, "SHELL", OS_SHELL_PATH, 1);
    sh_setvar(s, "PATH", "/bin:/usr/bin", 1);
    sh_setvar(s, "PWD", OS_HOME_DIR, 1);
    sh_setvar(s, "OLDPWD", OS_HOME_DIR, 1);
    sh_setvar(s, "TERM", "eunwoo-tty", 1);
    sh_setvar(s, "LANG", "C", 1);
    sh_setvar(s, "EDITOR", "nano", 0);
    sh_setvar(s, "EUNWOO", "king", 0);
    sh_setvar(s, "PS1", "eunwoo@dsi:\\w\\$ ", 1);
}

void shell_init(Shell *s, Kernel *k, void *out_ud,
                void (*out_cb)(void *ud, const char *text, int len, int color))
{
    memset(s, 0, sizeof(*s));
    s->k = k;
    s->out_ud = out_ud;
    s->out_cb = out_cb;
    s->sink.mode = SINK_CONSOLE;
    s->sink.fd = -1;
    s->in.data = "";
    s->in.len = 0;
    s->in.pos = 0;
    s->last_status = 0;
    shell_set_defaults(s);
}

int shell_exec_line(Shell *s, const char *line)
{
    size_t l = strlen(line);
    if (l >= SH_SCRIPT_MAX) l = SH_SCRIPT_MAX - 1;
    return shell_exec_text(s, line);
}

int shell_exec_text(Shell *s, const char *text)
{
    ShSlot *sl = &s->slots[0];
    int i = 0, stop = 0, st;
    size_t l = strlen(text);
    if (l >= SH_SCRIPT_MAX) l = SH_SCRIPT_MAX - 1;
    memcpy(sl->src, text, l);
    sl->src[l] = 0;
    slot_tokenize(sl);
    if (sl->overflow) {
        sh_emit(s, "ewsh: command too complex (token limit)\n", 39, SH_COL_RED);
        s->last_status = 2;
        return 2;
    }
    s->depth = 0;
    s->loop_break = 0;
    s->loop_continue = 0;
    st = exec_list(s, sl, &i, sl->ntok, 0, 1, &stop);
    s->last_status = st;
    return st;
}

int shell_builtin_count(void)
{
    int n = 0;
    while (ew_builtins[n].name) n++;
    return n;
}

const char *shell_builtin_name(int idx)
{
    return ew_builtins[idx].name;
}
