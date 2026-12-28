/*
 * kernel.c - EUNWOO-OS DS miniature kernel (VFS, procfs, devfs, proc[],
 *            numbered syscalls, fd table, pipes, cooperative scheduler)
 */
#include "kernel.h"

#include <stdio.h>
#include <string.h>

/* ====================================================================== heap
 * First-fit allocator inside Kernel.heap[48 KB].  Every block has a 12-byte
 * header; free blocks are coalesced with their neighbours.
 */
typedef struct HBlk {
    int size;      /* total block bytes including this header */
    int next;      /* offset of next block, -1 = end */
    int used;
} HBlk;

#define HDR_BYTES ((int)sizeof(HBlk))

static HBlk *hblk_at(Kernel *k, int off)
{
    return (HBlk *)(void *)(k->heap + off);
}

static int heap_alloc(Kernel *k, int bytes)
{
    int need, off;
    if (bytes < 0) return -1;
    need = (bytes + 1 + 3) & ~3;            /* + NUL, 4-byte aligned */
    off = k->heap_head;
    while (off >= 0) {
        HBlk *b = hblk_at(k, off);
        if (!b->used && b->size >= HDR_BYTES + need) {
            int rest = b->size - HDR_BYTES - need;
            if (rest >= HDR_BYTES + 4) {
                HBlk *nb = hblk_at(k, off + HDR_BYTES + need);
                nb->size = rest;
                nb->next = b->next;
                nb->used = 0;
                b->next = off + HDR_BYTES + need;
                b->size = HDR_BYTES + need;
            }
            b->used = 1;
            k->heap_used += (b->size - HDR_BYTES);
            return off + HDR_BYTES;
        }
        off = b->next;
    }
    return -1;
}

static void heap_free_off(Kernel *k, int data_off)
{
    int off, prev = -1;
    HBlk *b;
    if (data_off < HDR_BYTES) return;
    off = data_off - HDR_BYTES;
    if (off >= VFS_HEAP_SIZE) return;
    b = hblk_at(k, off);
    if (!b->used) return;
    b->used = 0;
    k->heap_used -= (b->size - HDR_BYTES);
    if (k->heap_used < 0) k->heap_used = 0;
    prev = k->heap_head;
    while (prev >= 0) {
        HBlk *pb = hblk_at(k, prev);
        if (pb->next == off) break;
        prev = pb->next;
    }
    if (prev >= 0) {
        HBlk *pb = hblk_at(k, prev);
        if (!pb->used && pb->next == off) {
            pb->size += b->size;
            pb->next = b->next;
            off = prev;
            b = pb;
        }
    }
    while (b->next >= 0) {
        HBlk *nb = hblk_at(k, b->next);
        if (nb->used) break;
        b->size += nb->size;
        b->next = nb->next;
    }
}

static int heap_realloc_data(Kernel *k, Vnode *n, int new_size)
{
    int need, old_data, old_size, nd;
    if (new_size < 0) new_size = 0;
    if (n->data >= 0 && n->cap >= new_size + 1) { n->size = new_size; k->heap[n->data + new_size] = 0; return 0; }
    need = new_size * 2 + 16;
    if (need < 32) need = 32;
    nd = heap_alloc(k, need);
    if (nd < 0) return -1;
    old_data = n->data;
    old_size = n->size;
    if (old_data >= 0 && old_size > 0) {
        int cp = old_size < new_size ? old_size : new_size;
        memcpy(k->heap + nd, k->heap + old_data, (size_t)cp);
    }
    if (old_data >= 0) heap_free_off(k, old_data);
    k->heap[nd + new_size] = 0;
    n->data = nd;
    n->cap = need - 1;
    n->size = new_size;
    return 0;
}

/* =============================================================== utilities */

static void kstr_copy(char *dst, const char *src, int cap)
{
    int i = 0;
    if (cap <= 0) return;
    while (src[i] && i < cap - 1) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

static int kstr_len(const char *s)
{
    int n = 0;
    while (s[n]) n++;
    return n;
}

const char *vfs_basename(const char *path)
{
    const char *b = path;
    const char *p = path;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return b;
}

int vfs_is_sd(const char *path)
{
    if (strncmp(path, "/sd", 3) != 0) return 0;
    return (path[3] == 0 || path[3] == '/');
}

static void sd_rel_path(const char *path, char *out, int cap)
{
    /* "/sd/foo/bar" -> "/foo/bar"; "/sd" -> "/" */
    const char *p = path + 3;
    if (*p == 0) p = "/";
    kstr_copy(out, p, cap);
}

/* ============================================================ node handling */

static int node_alloc(Kernel *k)
{
    int i;
    for (i = 0; i < VFS_MAX_NODES; i++)
        if (!k->nodes[i].used) return i;
    return -1;
}

static void node_clear(Kernel *k, int idx)
{
    Vnode *n = &k->nodes[idx];
    if (n->data >= 0) heap_free_off(k, n->data);
    memset(n, 0, sizeof(*n));
    n->parent = n->child = n->sibling = -1;
    n->data = -1;
}

static int lookup_child(Kernel *k, int dir_idx, const char *name)
{
    int c;
    if (dir_idx < 0 || dir_idx >= VFS_MAX_NODES) return -1;
    c = k->nodes[dir_idx].child;
    while (c >= 0) {
        if (strcmp(k->nodes[c].name, name) == 0) return c;
        c = k->nodes[c].sibling;
    }
    return -1;
}

static void recalc_dir(Kernel *k, int idx)
{
    int c, n = 0;
    if (idx < 0 || k->nodes[idx].kind != VK_DIR) return;
    c = k->nodes[idx].child;
    while (c >= 0) { n++; c = k->nodes[c].sibling; }
    k->nodes[idx].size = 32 * (n + 1);
}

int vfs_node_nlink(Kernel *k, int idx)
{
    Vnode *n;
    int c, sub = 0;
    if (idx < 0 || idx >= VFS_MAX_NODES) return 0;
    n = &k->nodes[idx];
    if (!n->used) return 0;
    if (n->kind != VK_DIR) return 1;
    c = n->child;
    while (c >= 0) {
        if (k->nodes[c].kind == VK_DIR) sub++;
        c = k->nodes[c].sibling;
    }
    return 2 + sub;
}

static int new_node(Kernel *k, int parent, const char *name, int kind, int perm, int special)
{
    int idx = node_alloc(k);
    Vnode *n;
    if (idx < 0) return -1;
    n = &k->nodes[idx];
    memset(n, 0, sizeof(*n));
    n->used = 1;
    n->kind = (uint8_t)kind;
    n->special = (uint8_t)special;
    n->perm = (uint16_t)perm;
    n->parent = parent;
    n->child = -1;
    n->sibling = -1;
    n->data = -1;
    n->mtime = k->uptime_ms;
    kstr_copy(n->name, name, VFS_NAME_LEN);
    if (parent >= 0) {
        n->sibling = k->nodes[parent].child;
        k->nodes[parent].child = idx;
        recalc_dir(k, parent);
        k->nodes[parent].mtime = k->uptime_ms;
    }
    return idx;
}

static void detach_child(Kernel *k, int parent, int child)
{
    int c, prev = -1;
    if (parent < 0) return;
    c = k->nodes[parent].child;
    while (c >= 0) {
        if (c == child) {
            if (prev < 0) k->nodes[parent].child = k->nodes[c].sibling;
            else k->nodes[prev].sibling = k->nodes[c].sibling;
            k->nodes[c].sibling = -1;
            k->nodes[c].parent = -1;
            recalc_dir(k, parent);
            k->nodes[parent].mtime = k->uptime_ms;
            return;
        }
        prev = c;
        c = k->nodes[c].sibling;
    }
}

static void node_free_tree(Kernel *k, int idx)
{
    int c = k->nodes[idx].child;
    while (c >= 0) {
        int next = k->nodes[c].sibling;
        node_free_tree(k, c);
        c = next;
    }
    node_clear(k, idx);
}

/* ============================================================== path logic */

int vfs_norm(const char *cwd, const char *arg, char *out, int cap)
{
    char tmp[VFS_PATH_LEN * 2];
    char res[VFS_PATH_LEN];
    int tlen = 0, rlen = 0;
    const char *p;

    if (!arg || !arg[0]) {
        kstr_copy(out, cwd, cap);
        return kstr_len(out);
    }
    if (arg[0] == '/') {
        int al = kstr_len(arg);
        if (al >= (int)sizeof(tmp)) return -1;
        memcpy(tmp, arg, (size_t)al + 1);
    } else {
        int cl = kstr_len(cwd), al = kstr_len(arg);
        if (cl + al + 2 >= (int)sizeof(tmp)) return -1;
        memcpy(tmp, cwd, (size_t)cl);
        tlen = cl;
        if (tlen == 0 || tmp[tlen - 1] != '/') tmp[tlen++] = '/';
        memcpy(tmp + tlen, arg, (size_t)al);
        tlen += al;
        tmp[tlen] = 0;
    }

    p = tmp;
    while (*p) {
        const char *seg;
        int sl;
        while (*p == '/') p++;
        if (!*p) break;
        seg = p;
        while (*p && *p != '/') p++;
        sl = (int)(p - seg);
        if (sl == 1 && seg[0] == '.') continue;
        if (sl == 2 && seg[0] == '.' && seg[1] == '.') {
            while (rlen > 0 && res[rlen - 1] != '/') rlen--;
            if (rlen > 0) rlen--;
            continue;
        }
        if (rlen + 1 + sl >= cap || rlen + 1 + sl >= (int)sizeof(res)) return -1;
        res[rlen++] = '/';
        memcpy(res + rlen, seg, (size_t)sl);
        rlen += sl;
    }
    if (rlen == 0) {
        if (cap < 2) return -1;
        res[rlen++] = '/';
    }
    res[rlen] = 0;
    kstr_copy(out, res, cap);
    return rlen;
}

int vfs_lookup(Kernel *k, const char *path)
{
    int idx = 0;
    const char *p = path;
    if (!path || path[0] != '/') return -1;
    if (vfs_is_sd(path) && path[3] != 0) return -1;   /* lives on the SD card */
    while (*p) {
        char seg[VFS_NAME_LEN];
        int sl = 0;
        while (*p == '/') p++;
        if (!*p) break;
        while (*p && *p != '/' && sl < VFS_NAME_LEN - 1) seg[sl++] = *p++;
        while (*p && *p != '/') p++;
        seg[sl] = 0;
        if (k->nodes[idx].kind != VK_DIR) return -1;
        idx = lookup_child(k, idx, seg);
        if (idx < 0) return -1;
    }
    return idx;
}

Vnode *vfs_node(Kernel *k, int idx)
{
    if (idx < 0 || idx >= VFS_MAX_NODES) return NULL;
    if (!k->nodes[idx].used) return NULL;
    return &k->nodes[idx];
}

int vfs_node_path(Kernel *k, int idx, char *out, int cap)
{
    int stack[24], sp = 0, i, pos = 0;
    if (idx == 0) { kstr_copy(out, "/", cap); return 0; }
    while (idx > 0 && sp < 24) {
        stack[sp++] = idx;
        idx = k->nodes[idx].parent;
    }
    if (cap < 2) return -1;
    for (i = sp - 1; i >= 0; i--) {
        const char *nm = k->nodes[stack[i]].name;
        int nl = kstr_len(nm);
        if (pos + 1 + nl >= cap) return -1;
        out[pos++] = '/';
        memcpy(out + pos, nm, (size_t)nl);
        pos += nl;
    }
    out[pos] = 0;
    return pos;
}

void vfs_mode_str(const Vnode *n, char *out)
{
    int perm = n->perm;
    out[0] = n->kind == VK_DIR ? 'd' : (n->kind == VK_DEV ? 'c' : '-');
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

/* group/other readability mirrors the user bits so classic mode strings
 * such as -rw-r--r-- and drwxr-xr-x show up */
static int norm_perm(int perm)
{
    int out = perm & 0700;
    if (perm & P_IXUSR) out |= 0055;
    else if (perm & P_IRUSR) out |= 0044;
    return out;
}

int vfs_mkdir(Kernel *k, const char *path, int parents)
{
    int idx = 0;
    const char *p = path;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        if (!k->sd.mounted || !k->sd.mkdir_dir) return -5;
        sd_rel_path(path, rel, sizeof(rel));
        if (strcmp(rel, "/") == 0) return -2;
        return k->sd.mkdir_dir(k->sd.ud, rel) == 0 ? 0 : -1;
    }
    if (!path || path[0] != '/') return -3;
    if (strcmp(path, "/") == 0) return -2;
    while (*p) {
        char seg[VFS_NAME_LEN];
        int sl = 0, c;
        while (*p == '/') p++;
        if (!*p) break;
        while (*p && *p != '/' && sl < VFS_NAME_LEN - 1) seg[sl++] = *p++;
        while (*p && *p != '/') p++;
        seg[sl] = 0;
        if (strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0) return -4;
        c = lookup_child(k, idx, seg);
        if (c >= 0) {
            if (k->nodes[c].kind != VK_DIR) return -4;
            idx = c;
            continue;
        }
        if (!parents && *p != 0) return -3;
        c = new_node(k, idx, seg, VK_DIR, norm_perm(P_MODE_DIR), SP_NONE);
        if (c < 0) return -1;
        idx = c;
    }
    return 0;
}

static int split_parent(Kernel *k, const char *path, int *parent_out, const char **name_out)
{
    const char *b = vfs_basename(path);
    char pp[VFS_PATH_LEN];
    int pl = (int)(b - path);
    int parent;
    if (pl <= 0) return -1;
    if (pl >= (int)sizeof(pp)) return -1;
    memcpy(pp, path, (size_t)pl);
    pp[pl] = 0;
    if (pl > 1) pp[pl - 1] = 0;      /* drop trailing slash */
    parent = vfs_lookup(k, pp[0] ? pp : "/");
    if (parent < 0 || k->nodes[parent].kind != VK_DIR) return -3;
    if (!b[0] || strcmp(b, ".") == 0 || strcmp(b, "..") == 0) return -4;
    if (kstr_len(b) >= VFS_NAME_LEN) return -4;
    *parent_out = parent;
    *name_out = b;
    return 0;
}

int vfs_touch(Kernel *k, const char *path)
{
    int parent, idx;
    const char *name;
    int rc;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        if (!k->sd.mounted || !k->sd.write_file) return -5;
        sd_rel_path(path, rel, sizeof(rel));
        if (strcmp(rel, "/") == 0) return -4;
        return k->sd.write_file(k->sd.ud, rel, "", 0, 1) >= 0 ? 0 : -1;
    }
    idx = vfs_lookup(k, path);
    if (idx >= 0) {
        if (k->nodes[idx].kind == VK_DIR) return -1;
        k->nodes[idx].mtime = k->uptime_ms;
        return 0;
    }
    rc = split_parent(k, path, &parent, &name);
    if (rc < 0) return rc;
    idx = new_node(k, parent, name, VK_FILE, norm_perm(P_MODE_FILE), SP_NONE);
    if (idx < 0) return -1;
    return 0;
}

int vfs_write(Kernel *k, const char *path, const char *data, int len, int append)
{
    int idx, parent;
    const char *name;
    int rc, new_size;
    Vnode *n;

    if (len < 0) len = 0;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        int w;
        if (!k->sd.mounted || !k->sd.write_file) return -5;
        sd_rel_path(path, rel, sizeof(rel));
        if (strcmp(rel, "/") == 0) return -4;
        w = k->sd.write_file(k->sd.ud, rel, data, len, append);
        return w < 0 ? -1 : w;
    }
    idx = vfs_lookup(k, path);
    if (idx < 0) {
        rc = split_parent(k, path, &parent, &name);
        if (rc < 0) return rc;
        idx = new_node(k, parent, name, VK_FILE, norm_perm(P_MODE_FILE), SP_NONE);
        if (idx < 0) return -1;
        append = 0;
    }
    n = &k->nodes[idx];
    if (n->kind == VK_DIR) return -4;
    if (n->special != SP_NONE) return kernel_dev_write(k, n->special, data, len);

    if (append) {
        int old = n->size;
        new_size = old + len;
        if (heap_realloc_data(k, n, new_size) < 0) return -1;
        if (len > 0) memcpy(k->heap + n->data + old, data, (size_t)len);
        k->heap[n->data + new_size] = 0;
        n->size = new_size;
    } else {
        if (heap_realloc_data(k, n, len) < 0) return -1;
        if (len > 0) memcpy(k->heap + n->data, data, (size_t)len);
        k->heap[n->data + len] = 0;
        n->size = len;
    }
    n->mtime = k->uptime_ms;
    return len;
}

int vfs_read(Kernel *k, const char *path, char *buf, int cap)
{
    int idx;
    Vnode *n;
    int cp;
    if (cap <= 0) return 0;
    buf[0] = 0;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        int r;
        if (!k->sd.mounted || !k->sd.read_file) return -5;
        sd_rel_path(path, rel, sizeof(rel));
        r = k->sd.read_file(k->sd.ud, rel, buf, cap - 1);
        if (r < 0) return -1;
        if (r > cap - 1) r = cap - 1;
        buf[r] = 0;
        return r;
    }
    idx = vfs_lookup(k, path);
    if (idx < 0) return -1;
    n = &k->nodes[idx];
    if (n->kind == VK_DIR) return -4;
    if (n->special != SP_NONE) return kernel_proc_read(k, n->special, buf, cap);
    cp = n->size < cap - 1 ? n->size : cap - 1;
    if (cp > 0 && n->data >= 0) memcpy(buf, k->heap + n->data, (size_t)cp);
    buf[cp] = 0;
    return cp;
}

int vfs_unlink(Kernel *k, const char *path, int recursive)
{
    int idx;
    Vnode *n;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        if (!k->sd.mounted || !k->sd.remove_file) return -5;
        sd_rel_path(path, rel, sizeof(rel));
        if (strcmp(rel, "/") == 0) return -4;
        return k->sd.remove_file(k->sd.ud, rel) == 0 ? 0 : -1;
    }
    idx = vfs_lookup(k, path);
    if (idx < 0) return -1;
    if (idx == 0) return -4;
    n = &k->nodes[idx];
    if (n->kind == VK_DIR && n->child >= 0 && !recursive) return -2;
    detach_child(k, n->parent, idx);
    node_free_tree(k, idx);
    return 0;
}

static char copy_tmp[8192];

int vfs_copy(Kernel *k, const char *src, const char *dst)
{
    int n, w;
    if (vfs_is_dir(k, src)) return -2;
    n = vfs_read(k, src, copy_tmp, (int)sizeof(copy_tmp));
    if (n < 0) return n;
    w = vfs_write(k, dst, copy_tmp, n, 0);
    if (w < 0) return w;
    return 0;
}

int vfs_rename(Kernel *k, const char *src, const char *dst)
{
    int rc;
    if (vfs_is_dir(k, src)) return -2;
    rc = vfs_copy(k, src, dst);
    if (rc < 0) return rc;
    rc = vfs_unlink(k, src, 0);
    if (rc < 0) return rc;
    return 0;
}

int vfs_is_dir(Kernel *k, const char *path)
{
    int idx;
    if (vfs_is_sd(path)) return path[3] == 0 ? 1 : 0;
    idx = vfs_lookup(k, path);
    if (idx < 0) return 0;
    return k->nodes[idx].kind == VK_DIR;
}

int vfs_is_exec(Kernel *k, const char *path)
{
    int idx = vfs_lookup(k, path);
    if (idx < 0) return 0;
    return (k->nodes[idx].perm & P_IXUSR) != 0;
}

/* ------------------------------------------------------------------ listing */

typedef struct SdTramp {
    VfsListCb cb;
    void *ud;
} SdTramp;

static void sd_list_tramp(void *cbud, const char *name, int is_dir, int size)
{
    SdTramp *t = (SdTramp *)cbud;
    if (t && t->cb) t->cb(t->ud, name, NULL, is_dir, 0, size);
}

int vfs_list(Kernel *k, const char *path, VfsListCb cb, void *ud)
{
    int idx, c, count = 0;
    if (vfs_is_sd(path)) {
        char rel[VFS_PATH_LEN];
        SdTramp t;
        if (!k->sd.mounted || !k->sd.list_dir) return -2;
        sd_rel_path(path, rel, sizeof(rel));
        t.cb = cb;
        t.ud = ud;
        return k->sd.list_dir(k->sd.ud, rel, sd_list_tramp, &t);
    }
    idx = vfs_lookup(k, path);
    if (idx < 0) return -1;
    if (k->nodes[idx].kind != VK_DIR) return -3;
    c = k->nodes[idx].child;
    while (c >= 0) {
        Vnode *n = &k->nodes[c];
        cb(ud, n->name, n, n->kind == VK_DIR, (n->perm & P_IXUSR) != 0, n->size);
        count++;
        c = n->sibling;
    }
    return count;
}

/* ============================================================== proc / dev */

int kernel_beep_note(Kernel *k, const char *note, int ms)
{
    static const int semis[12] = { 1000, 1059, 1122, 1189, 1260, 1335, 1414, 1498, 1587, 1682, 1782, 1887 };
    int semi = -1, oct = 4, midi, delta, o, f, i;
    char c = note[0];
    int p = 1;
    if (c >= 'a' && c <= 'g') c = (char)(c - 'a' + 'A');
    switch (c) {
        case 'C': semi = 0; break;
        case 'D': semi = 2; break;
        case 'E': semi = 4; break;
        case 'F': semi = 5; break;
        case 'G': semi = 7; break;
        case 'A': semi = 9; break;
        case 'B': semi = 11; break;
        default: return -1;
    }
    if (note[p] == '#') { semi++; p++; }
    else if (note[p] == 'b') { semi--; p++; }
    if (note[p] >= '0' && note[p] <= '9') oct = note[p] - '0';
    midi = 12 * (oct + 1) + semi;
    delta = midi - 69;
    o = delta / 12;
    if (delta < 0 && delta % 12 != 0) o--;
    delta -= o * 12;               /* 0..11 */
    f = (440 * semis[delta]) / 1000;
    for (i = 0; i < o; i++) f *= 2;
    for (i = 0; i > o; i--) f /= 2;
    if (f < 40) f = 40;
    if (f > 8000) f = 8000;
    return kernel_beep(k, f, ms);
}

int kernel_beep(Kernel *k, int freq, int ms)
{
    int slot;
    BeepReq *b;
    if (freq < 40) freq = 40;
    if (freq > 8000) freq = 8000;
    if (ms <= 0) ms = 120;
    if (ms > 2000) ms = 2000;
    if (k->beep_count >= BEEP_MAX) return -1;
    slot = (k->beep_head + k->beep_count) % BEEP_MAX;
    b = &k->beeps[slot];
    b->freq = (uint16_t)freq;
    b->ms = (uint16_t)ms;
    b->vol = 96;
    b->duty = 2;
    k->beep_count++;
    return 0;
}

int kernel_pop_beep(Kernel *k, BeepReq *out)
{
    if (k->beep_count <= 0) return 0;
    *out = k->beeps[k->beep_head];
    k->beep_head = (k->beep_head + 1) % BEEP_MAX;
    k->beep_count--;
    return 1;
}

int kernel_dev_write(Kernel *k, int special, const char *data, int len)
{
    if (special == SP_DEVNULL) return len;
    if (special == SP_DEVRANDOM) return len;
    if (special == SP_DEVSPEAKER) {
        int i = 0, v = 0;
        while (i < len && !((data[i] >= '0' && data[i] <= '9') ||
                            (data[i] >= 'A' && data[i] <= 'G') ||
                            (data[i] >= 'a' && data[i] <= 'g'))) i++;
        if (i < len && data[i] >= '0' && data[i] <= '9') {
            while (i < len && data[i] >= '0' && data[i] <= '9') { v = v * 10 + (data[i] - '0'); i++; }
            if (v > 0 && v <= 8000) kernel_beep(k, v, 150);
        } else if (i < len) {
            char note[4];
            int n = 0;
            note[n++] = data[i++];
            if (i < len && (data[i] == '#' || data[i] == 'b')) note[n++] = data[i++];
            if (i < len && data[i] >= '0' && data[i] <= '9') note[n++] = data[i++];
            note[n] = 0;
            kernel_beep_note(k, note, 150);
        }
        return len;
    }
    return len;
}

static uint32_t next_rand(Kernel *k)
{
    uint32_t x = k->rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    k->rng_state = x ? x : 0x1u;
    return k->rng_state;
}

/* --------------------------------------------------------- /proc rendering */

static int proc_text(Kernel *k, char *buf, int cap)
{
    int i, pos = 0;
    pos += snprintf(buf + pos, (size_t)(cap - pos), "PID PPID STAT  TICKS    MEM  CMD\n");
    for (i = 0; i < PROC_MAX && pos < cap - 48; i++) {
        Proc *t = &k->procs[i];
        if (!t->used) continue;
        pos += snprintf(buf + pos, (size_t)(cap - pos), "%3u %4u %-4s %6lu %5luB  %s\n",
                        (unsigned)t->pid, (unsigned)t->ppid,
                        kernel_proc_state_name(t->state),
                        (unsigned long)t->ticks, (unsigned long)t->mem_bytes,
                        t->name);
    }
    return pos;
}

static int syscalls_text(Kernel *k, char *buf, int cap)
{
    int i, nr, pos = 0;
    pos += snprintf(buf + pos, (size_t)(cap - pos), "EUNWOO-OS syscall counters\nNR  NAME          CALLS  ERR\n");
    for (nr = 1; nr < SYSCALL_MAX && pos < cap - 40; nr++) {
        if (!k->sc_calls[nr] && nr > SYS_COUNT_ - 1) continue;
        pos += snprintf(buf + pos, (size_t)(cap - pos), "%2d  %-12s %6lu %4lu\n",
                        nr, kernel_syscall_name(nr),
                        (unsigned long)k->sc_calls[nr], (unsigned long)k->sc_errors[nr]);
        (void)i;
    }
    pos += snprintf(buf + pos, (size_t)(cap - pos), "TOTAL calls: %lu\n", (unsigned long)k->sc_total);
    return pos;
}

static int inodes_text(Kernel *k, char *buf, int cap)
{
    int i, used = 0, dirs = 0, files = 0, devs = 0, pos = 0, listed = 0;
    for (i = 0; i < VFS_MAX_NODES; i++) {
        Vnode *n = &k->nodes[i];
        if (!n->used) continue;
        used++;
        if (n->kind == VK_DIR) dirs++;
        else if (n->kind == VK_FILE) files++;
        else devs++;
    }
    pos += snprintf(buf + pos, (size_t)(cap - pos),
                    "Inodes: %d used / %d total (%d free)\n"
                    "Dirs: %d  Files: %d  Dev: %d\n"
                    "Heap: %d used / %d bytes (%d free)\n"
                    "INO MODE        NLNK   SIZE  PATH\n",
                    used, VFS_MAX_NODES, VFS_MAX_NODES - used,
                    dirs, files, devs,
                    k->heap_used, VFS_HEAP_SIZE, VFS_HEAP_SIZE - k->heap_used);
    for (i = 0; i < VFS_MAX_NODES && pos < cap - 48; i++) {
        Vnode *n = &k->nodes[i];
        char mode[12], path[VFS_PATH_LEN];
        if (!n->used) continue;
        if (listed >= 60) {
            pos += snprintf(buf + pos, (size_t)(cap - pos), "... (%d more inodes)\n", used - listed);
            break;
        }
        vfs_mode_str(n, mode);
        if (vfs_node_path(k, i, path, (int)sizeof(path)) < 0) path[0] = 0;
        pos += snprintf(buf + pos, (size_t)(cap - pos), "%3d %s %4d %6d  %s\n",
                        i, mode, vfs_node_nlink(k, i), n->size, path);
        listed++;
    }
    return pos;
}

int kernel_proc_read(Kernel *k, int special, char *buf, int cap)
{
    int pos = 0;
    uint32_t secs, frac;
    if (cap <= 0) return 0;
    buf[0] = 0;
    switch (special) {
        case SP_CPUINFO:
            pos = snprintf(buf, (size_t)cap,
                "processor\t: 0\n"
                "model name\t: ARM946E-S (ARMv5TE)\n"
                "cpu MHz\t\t: 67.000\n"
                "bogoMIPS\t: 67.00\n"
                "Features\t: swp half thumb dsp cp15\n"
                "cache\t\t: 8K I / 4K D + 32K TCM\n"
                "hardware\t: Nintendo DSi (TWL) / NDS\n"
                "vendor\t\t: EUNWOO-OS microkernel\n");
            break;
        case SP_MEMINFO: {
            int heap_free = kernel_mem_heap_free(k) / 1024;
            int mem_free = 1536 + heap_free;
            pos = snprintf(buf, (size_t)cap,
                "MemTotal:       4096 kB\n"
                "MemFree:        %d kB\n"
                "HeapTotal:        48 kB\n"
                "HeapUsed:       %d kB\n"
                "HeapFree:       %d kB\n"
                "Buffers:           0 kB\n",
                mem_free, (VFS_HEAP_SIZE / 1024) - heap_free, heap_free);
            break;
        }
        case SP_UPTIME:
            secs = k->jiffies / 60;
            frac = (k->jiffies % 60) * 100 / 60;
            pos = snprintf(buf, (size_t)cap, "%lu.%02lu %lu.%02lu\n",
                           (unsigned long)secs, (unsigned long)frac,
                           (unsigned long)secs, (unsigned long)frac);
            break;
        case SP_VERSION:
            pos = snprintf(buf, (size_t)cap,
                "EUNWOO-OS DS %s (ewsh 1.0) #1 %s\nfuzix/xv6-inspired no-MMU microkernel\n",
                OS_VERSION_STR, OS_MACHINE);
            break;
        case SP_TASKS:
            pos = proc_text(k, buf, cap);
            break;
        case SP_SYSCALLS:
            pos = syscalls_text(k, buf, cap);
            break;
        case SP_INODES:
            pos = inodes_text(k, buf, cap);
            break;
        default:
            buf[0] = 0;
            pos = 0;
            break;
    }
    if (pos > cap - 1) pos = cap - 1;
    return pos;
}

/* ============================================================ proc[] table */

const char *kernel_proc_state_name(int state)
{
    switch (state) {
        case PROC_RUNNING: return "RUN";
        case PROC_RUNNABLE: return "RDY";
        case PROC_SLEEPING: return "SLP";
        default: return "UNU";
    }
}

int kernel_proc_count(const Kernel *k)
{
    int i, n = 0;
    for (i = 0; i < PROC_MAX; i++) if (k->procs[i].used) n++;
    return n;
}

Proc *kernel_proc_by_pid(Kernel *k, int pid)
{
    int i;
    for (i = 0; i < PROC_MAX; i++)
        if (k->procs[i].used && k->procs[i].pid == pid) return &k->procs[i];
    return NULL;
}

Proc *kernel_proc_find(Kernel *k, const char *name)
{
    int i;
    for (i = 0; i < PROC_MAX; i++)
        if (k->procs[i].used && strcmp(k->procs[i].name, name) == 0) return &k->procs[i];
    return NULL;
}

void kernel_proc_work(Kernel *k, int pid, int ticks)
{
    Proc *t = kernel_proc_by_pid(k, pid);
    if (!t) return;
    t->ticks += (uint32_t)ticks;
    t->loops++;
}

static Proc *proc_add(Kernel *k, int pid, int ppid, const char *name, const char *desc,
                      int mem_bytes, int state, int prio)
{
    int i;
    for (i = 0; i < PROC_MAX; i++) {
        Proc *t = &k->procs[i];
        if (t->used) continue;
        memset(t, 0, sizeof(*t));
        t->used = 1;
        t->pid = (uint16_t)pid;
        t->ppid = (uint16_t)ppid;
        t->state = (uint8_t)state;
        t->prio = (uint8_t)prio;
        t->mem_bytes = (uint32_t)mem_bytes;
        kstr_copy(t->name, name, (int)sizeof(t->name));
        kstr_copy(t->desc, desc, (int)sizeof(t->desc));
        return t;
    }
    return NULL;
}

int kernel_mem_heap_free(const Kernel *k)
{
    return VFS_HEAP_SIZE - k->heap_used;
}

int kernel_mem_free_kb(const Kernel *k)
{
    return 1536 + kernel_mem_heap_free(k) / 1024;
}

uint32_t kernel_uptime_s(Kernel *k)
{
    return k->jiffies / 60;
}

void kernel_set_idle_hook(Kernel *k, void (*fn)(void *ud, int ms), void *ud)
{
    k->idle_hook = fn;
    k->idle_ud = ud;
}

void kernel_tick(Kernel *k, int frames)
{
    int f;
    for (f = 0; f < frames; f++) {
        int tries, chosen = -1;
        k->jiffies++;
        k->uptime_ms = (uint32_t)(((uint64_t)k->jiffies * 1000ULL) / 60ULL);
        /* cooperative round-robin scheduler: pick the next runnable proc */
        for (tries = 0; tries < PROC_MAX; tries++) {
            int i = k->sched_cursor % PROC_MAX;
            k->sched_cursor++;
            if (k->procs[i].used &&
                (k->procs[i].state == PROC_RUNNABLE || k->procs[i].state == PROC_RUNNING)) {
                chosen = i;
                break;
            }
        }
        if (chosen >= 0) {
            if (k->run_idx >= 0 && k->run_idx != chosen &&
                k->procs[k->run_idx].used && k->procs[k->run_idx].state == PROC_RUNNING)
                k->procs[k->run_idx].state = PROC_RUNNABLE;
            k->procs[chosen].state = PROC_RUNNING;
            k->procs[chosen].ticks++;
            k->run_idx = chosen;
        } else if (k->run_idx >= 0 && k->procs[k->run_idx].used &&
                   k->procs[k->run_idx].state == PROC_RUNNING) {
            k->procs[k->run_idx].state = PROC_RUNNABLE;
            k->run_idx = -1;
        }
    }
}

void kernel_sleep_ms(Kernel *k, int ms)
{
    int j;
    if (ms <= 0) return;
    if (k->idle_hook) k->idle_hook(k->idle_ud, ms);
    j = (ms * 60 + 999) / 1000;
    k->jiffies += (uint32_t)j;
    k->uptime_ms = (uint32_t)(((uint64_t)k->jiffies * 1000ULL) / 60ULL);
}

/* ============================================================= syscall ABI */

static char proc_scratch[4096];

const char *kernel_syscall_name(int nr)
{
    switch (nr) {
        case SYS_OPEN: return "SYS_OPEN";
        case SYS_READ: return "SYS_READ";
        case SYS_WRITE: return "SYS_WRITE";
        case SYS_CLOSE: return "SYS_CLOSE";
        case SYS_STAT: return "SYS_STAT";
        case SYS_MKDIR: return "SYS_MKDIR";
        case SYS_UNLINK: return "SYS_UNLINK";
        case SYS_PIPE: return "SYS_PIPE";
        case SYS_CHDIR: return "SYS_CHDIR";
        case SYS_GETPID: return "SYS_GETPID";
        case SYS_PS: return "SYS_PS";
        case SYS_SLEEP: return "SYS_SLEEP";
        case SYS_BEEP: return "SYS_BEEP";
        case SYS_GETTIME: return "SYS_GETTIME";
        case SYS_RENAME: return "SYS_RENAME";
        case SYS_LIST: return "SYS_LIST";
        default: return "SYS_UNKNOWN";
    }
}

int kernel_syscall_count_for(int nr)
{
    (void)nr;
    return 0;
}

static int fd_alloc(Kernel *k, int kind)
{
    int i;
    for (i = 0; i < KFD_MAX; i++) {
        if (!k->fds[i].used) {
            memset(&k->fds[i], 0, sizeof(KFile));
            k->fds[i].used = 1;
            k->fds[i].kind = (uint8_t)kind;
            k->fds[i].inode = -1;
            k->fds[i].pipe_id = -1;
            return i;
        }
    }
    return -24;   /* EMFILE */
}

static int pipe_alloc(Kernel *k)
{
    int i;
    for (i = 0; i < KPIPE_MAX; i++) {
        if (!k->pipes[i].used) {
            memset(&k->pipes[i], 0, sizeof(KPipe));
            k->pipes[i].used = 1;
            k->pipe_seq++;
            return i;
        }
    }
    return -24;
}

static int sys_open(Kernel *k, const char *path, int flags)
{
    char abs[VFS_PATH_LEN];
    int idx, fd, n;
    Vnode *node;
    if (vfs_norm(k->cwd, path, abs, (int)sizeof(abs)) < 0) return -36;
    if (vfs_is_sd(abs)) {
        if (abs[3] != 0 && !k->sd.mounted) return -19;
        fd = fd_alloc(k, FD_SD);
        if (fd < 0) return fd;
        k->fds[fd].flags = (uint8_t)flags;
        kstr_copy(k->fds[fd].path, abs, VFS_PATH_LEN);
        return fd;
    }
    idx = vfs_lookup(k, abs);
    if (idx < 0) {
        if (!(flags & O_CREAT)) return -2;
        n = vfs_touch(k, abs);
        if (n < 0) return n == -3 ? -2 : n;
        idx = vfs_lookup(k, abs);
        if (idx < 0) return -2;
    }
    node = &k->nodes[idx];
    if (node->kind == VK_DIR) return -21;
    if ((flags & O_TRUNC) && node->kind == VK_FILE && node->special == SP_NONE) {
        if (heap_realloc_data(k, node, 0) < 0) return -12;
        node->mtime = k->uptime_ms;
    }
    fd = fd_alloc(k, FD_INODE);
    if (fd < 0) return fd;
    k->fds[fd].inode = idx;
    k->fds[fd].flags = (uint8_t)flags;
    if ((flags & O_APPEND) && node->kind == VK_FILE) k->fds[fd].offset = node->size;
    kstr_copy(k->fds[fd].path, abs, VFS_PATH_LEN);
    return fd;
}

static int sys_read(Kernel *k, int fd, char *buf, int len)
{
    KFile *f;
    if (fd < 0 || fd >= KFD_MAX || !k->fds[fd].used) return -9;
    f = &k->fds[fd];
    if (len < 0) return -22;
    if (len == 0) return 0;
    if (f->kind == FD_INODE) {
        Vnode *n = &k->nodes[f->inode];
        if (n->special != SP_NONE) {
            if (n->special == SP_DEVNULL) return 0;
            if (n->special == SP_DEVRANDOM) {
                int i;
                uint32_t r = 0;
                for (i = 0; i < len; i++) {
                    if ((i & 3) == 0) r = next_rand(k);
                    buf[i] = (char)(r >> ((i & 3) * 8));
                }
                return len;
            }
            {
                int total = kernel_proc_read(k, n->special, proc_scratch, (int)sizeof(proc_scratch));
                int avail = total - f->offset;
                int cp;
                if (avail <= 0) return 0;
                cp = avail < len ? avail : len;
                memcpy(buf, proc_scratch + f->offset, (size_t)cp);
                f->offset += cp;
                return cp;
            }
        }
        {
            int avail = n->size - f->offset;
            int cp;
            if (avail <= 0) return 0;
            cp = avail < len ? avail : len;
            if (cp > 0 && n->data >= 0) memcpy(buf, k->heap + n->data + f->offset, (size_t)cp);
            f->offset += cp;
            return cp;
        }
    }
    if (f->kind == FD_PIPE_R) {
        KPipe *p = &k->pipes[f->pipe_id];
        int avail = p->len - p->rpos;
        int cp;
        if (avail <= 0) return 0;
        cp = avail < len ? avail : len;
        memcpy(buf, p->buf + p->rpos, (size_t)cp);
        p->rpos = (uint16_t)(p->rpos + cp);
        if (p->rpos >= p->len) { p->rpos = 0; p->len = 0; }
        return cp;
    }
    if (f->kind == FD_SD) {
        char rel[VFS_PATH_LEN];
        int r;
        if (f->offset > 0) return 0;
        if (!k->sd.mounted || !k->sd.read_file) return -19;
        sd_rel_path(f->path, rel, sizeof(rel));
        r = k->sd.read_file(k->sd.ud, rel, buf, len);
        if (r < 0) return -2;
        f->offset = 1;
        return r;
    }
    return -9;
}

static int sys_write(Kernel *k, int fd, const char *buf, int len)
{
    KFile *f;
    if (fd < 0 || fd >= KFD_MAX || !k->fds[fd].used) return -9;
    f = &k->fds[fd];
    if (len < 0) return -22;
    if (f->kind == FD_INODE) {
        Vnode *n = &k->nodes[f->inode];
        if (n->special != SP_NONE) return kernel_dev_write(k, n->special, buf, len);
        if (n->kind != VK_FILE) return -21;
        if (f->flags & O_APPEND) f->offset = n->size;
        {
            int need = f->offset + len;
            if (need > n->size) {
                if (heap_realloc_data(k, n, need) < 0) return -28;
            }
            if (len > 0) memcpy(k->heap + n->data + f->offset, buf, (size_t)len);
            f->offset += len;
            if (f->offset > n->size) n->size = f->offset;
            k->heap[n->data + n->size] = 0;
            n->mtime = k->uptime_ms;
        }
        return len;
    }
    if (f->kind == FD_PIPE_W) {
        KPipe *p = &k->pipes[f->pipe_id];
        int space = KPIPE_SIZE - p->len;
        int cp;
        if (p->readers == 0) return -32;
        if (space <= 0) return -28;
        cp = space < len ? space : len;
        memcpy(p->buf + p->len, buf, (size_t)cp);
        p->len = (uint16_t)(p->len + cp);
        return cp;
    }
    if (f->kind == FD_SD) {
        char rel[VFS_PATH_LEN];
        int w, app;
        if (!k->sd.mounted || !k->sd.write_file) return -19;
        sd_rel_path(f->path, rel, sizeof(rel));
        if (strcmp(rel, "/") == 0) return -21;
        app = (f->flags & O_APPEND) || f->wrote;
        w = k->sd.write_file(k->sd.ud, rel, buf, len, app);
        if (w < 0) return -13;
        f->wrote = 1;
        return len;
    }
    return -9;
}

static int sys_close(Kernel *k, int fd)
{
    KFile *f;
    if (fd < 0 || fd >= KFD_MAX || !k->fds[fd].used) return -9;
    f = &k->fds[fd];
    if (f->kind == FD_PIPE_R || f->kind == FD_PIPE_W) {
        KPipe *p = &k->pipes[f->pipe_id];
        if (f->kind == FD_PIPE_R && p->readers > 0) p->readers--;
        if (f->kind == FD_PIPE_W && p->writers > 0) p->writers--;
        if (p->readers == 0 && p->writers == 0) p->used = 0;
    }
    memset(f, 0, sizeof(*f));
    return 0;
}

static int sys_stat(Kernel *k, const char *path, KStat *st)
{
    char abs[VFS_PATH_LEN];
    int idx;
    Vnode *n;
    if (!st) return -14;
    memset(st, 0, sizeof(*st));
    if (vfs_norm(k->cwd, path, abs, (int)sizeof(abs)) < 0) return -36;
    if (vfs_is_sd(abs)) {
        if (abs[3] != 0 && !k->sd.mounted) return -2;
        st->ino = 0;
        st->mode = abs[3] == 0 ? (uint16_t)norm_perm(P_MODE_DIR) : (uint16_t)norm_perm(P_MODE_FILE);
        st->nlink = 1;
        st->size = 0;
        st->mtime = k->uptime_ms;
        st->is_dir = abs[3] == 0;
        return 0;
    }
    idx = vfs_lookup(k, abs);
    if (idx < 0) return -2;
    n = &k->nodes[idx];
    st->ino = (uint32_t)idx;
    st->mode = n->perm;
    st->nlink = (uint16_t)vfs_node_nlink(k, idx);
    st->size = (uint32_t)n->size;
    st->mtime = n->mtime;
    st->is_dir = n->kind == VK_DIR;
    st->is_exec = (n->perm & P_IXUSR) != 0;
    st->is_dev = n->kind == VK_DEV;
    return 0;
}

static int sys_mkdir(Kernel *k, const char *path, int parents)
{
    char abs[VFS_PATH_LEN];
    int rc, idx;
    if (vfs_norm(k->cwd, path, abs, (int)sizeof(abs)) < 0) return -36;
    idx = vfs_lookup(k, abs);
    if (idx >= 0) return parents ? 0 : -17;
    rc = vfs_mkdir(k, abs, parents);
    return rc < 0 ? rc : 0;
}

static int sys_unlink(Kernel *k, const char *path, int recursive)
{
    char abs[VFS_PATH_LEN];
    int rc;
    if (vfs_norm(k->cwd, path, abs, (int)sizeof(abs)) < 0) return -36;
    rc = vfs_unlink(k, abs, recursive);
    if (rc == -1) return -2;
    if (rc == -2) return -39;
    return rc < 0 ? rc : 0;
}

static int sys_pipe(Kernel *k, int *out_fds)
{
    int id, fr, fw;
    KPipe *p;
    if (!out_fds) return -14;
    id = pipe_alloc(k);
    if (id < 0) return id;
    fr = fd_alloc(k, FD_PIPE_R);
    if (fr < 0) { k->pipes[id].used = 0; return fr; }
    fw = fd_alloc(k, FD_PIPE_W);
    if (fw < 0) { memset(&k->fds[fr], 0, sizeof(KFile)); k->pipes[id].used = 0; return fw; }
    p = &k->pipes[id];
    p->readers = 1;
    p->writers = 1;
    k->fds[fr].pipe_id = id;
    k->fds[fw].pipe_id = id;
    out_fds[0] = fr;
    out_fds[1] = fw;
    return 0;
}

static int sys_chdir(Kernel *k, const char *path)
{
    char abs[VFS_PATH_LEN];
    int idx;
    if (vfs_norm(k->cwd, path, abs, (int)sizeof(abs)) < 0) return -36;
    if (vfs_is_sd(abs)) {
        if (abs[3] != 0) {
            if (!k->sd.mounted) return -19;
            kstr_copy(k->cwd, abs, VFS_PATH_LEN);
            return 0;
        }
        kstr_copy(k->cwd, abs, VFS_PATH_LEN);
        return 0;
    }
    idx = vfs_lookup(k, abs);
    if (idx < 0) return -2;
    if (k->nodes[idx].kind != VK_DIR) return -20;
    kstr_copy(k->cwd, abs, VFS_PATH_LEN);
    return 0;
}

static int sys_rename(Kernel *k, const char *src, const char *dst)
{
    char a[VFS_PATH_LEN], b[VFS_PATH_LEN];
    int rc;
    if (vfs_norm(k->cwd, src, a, (int)sizeof(a)) < 0) return -36;
    if (vfs_norm(k->cwd, dst, b, (int)sizeof(b)) < 0) return -36;
    rc = vfs_rename(k, a, b);
    return rc < 0 ? rc : 0;
}

int kernel_syscall(Kernel *k, int nr, SysRegs *r)
{
    int ret;
    if (nr < 0 || nr >= SYSCALL_MAX) nr = 0;
    switch (nr) {
        case SYS_OPEN:    ret = sys_open(k, (const char *)r->a0, (int)r->a1); break;
        case SYS_READ:    ret = sys_read(k, (int)r->a0, (char *)r->a1, (int)r->a2); break;
        case SYS_WRITE:   ret = sys_write(k, (int)r->a0, (const char *)r->a1, (int)r->a2); break;
        case SYS_CLOSE:   ret = sys_close(k, (int)r->a0); break;
        case SYS_STAT:    ret = sys_stat(k, (const char *)r->a0, (KStat *)r->a1); break;
        case SYS_MKDIR:   ret = sys_mkdir(k, (const char *)r->a0, (int)r->a1); break;
        case SYS_UNLINK:  ret = sys_unlink(k, (const char *)r->a0, (int)r->a1); break;
        case SYS_PIPE:    ret = sys_pipe(k, (int *)r->a0); break;
        case SYS_CHDIR:   ret = sys_chdir(k, (const char *)r->a0); break;
        case SYS_GETPID:  ret = k->current_pid; break;
        case SYS_PS:      ret = proc_text(k, (char *)r->a0, (int)r->a1); break;
        case SYS_SLEEP:   kernel_sleep_ms(k, (int)r->a0); ret = 0; break;
        case SYS_BEEP:    ret = kernel_beep(k, (int)r->a0, (int)r->a1); break;
        case SYS_GETTIME: ret = (int)k->uptime_ms; break;
        case SYS_RENAME:  ret = sys_rename(k, (const char *)r->a0, (const char *)r->a1); break;
        case SYS_LIST: {
            char abs[VFS_PATH_LEN];
            if (vfs_norm(k->cwd, (const char *)r->a0, abs, (int)sizeof(abs)) < 0) ret = -36;
            else ret = vfs_list(k, abs, (VfsListCb)r->a1, (void *)r->a2);
            break;
        }
        default:          ret = -38; break;   /* ENOSYS */
    }
    k->sc_calls[nr]++;
    k->sc_total++;
    if (ret < 0) k->sc_errors[nr]++;
    if (k->strace_on) {
        int slot = (k->trace_head + k->trace_count) % STRACE_MAX;
        if (k->trace_count >= STRACE_MAX) {
            k->trace_head = (k->trace_head + 1) % STRACE_MAX;
            k->trace_count = STRACE_MAX - 1;
            slot = (k->trace_head + k->trace_count) % STRACE_MAX;
        }
        k->trace[slot].nr = (uint16_t)nr;
        k->trace[slot].pid = (uint16_t)k->current_pid;
        k->trace[slot].ret = ret;
        k->trace_count++;
    }
    return ret;
}

/* ----------------------------------------------------- C syscall wrappers */

int ksys_open(Kernel *k, const char *path, int flags)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = (uintptr_t)flags; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_OPEN, &r);
}
int ksys_read(Kernel *k, int fd, char *buf, int len)
{
    SysRegs r; r.a0 = (uintptr_t)fd; r.a1 = (uintptr_t)buf; r.a2 = (uintptr_t)len; r.a3 = 0;
    return kernel_syscall(k, SYS_READ, &r);
}
int ksys_write(Kernel *k, int fd, const char *buf, int len)
{
    SysRegs r; r.a0 = (uintptr_t)fd; r.a1 = (uintptr_t)buf; r.a2 = (uintptr_t)len; r.a3 = 0;
    return kernel_syscall(k, SYS_WRITE, &r);
}
int ksys_close(Kernel *k, int fd)
{
    SysRegs r; r.a0 = (uintptr_t)fd; r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_CLOSE, &r);
}
int ksys_stat(Kernel *k, const char *path, KStat *st)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = (uintptr_t)st; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_STAT, &r);
}
int ksys_mkdir(Kernel *k, const char *path, int parents)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = (uintptr_t)parents; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_MKDIR, &r);
}
int ksys_unlink(Kernel *k, const char *path, int recursive)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = (uintptr_t)recursive; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_UNLINK, &r);
}
int ksys_pipe(Kernel *k, int fds[2])
{
    SysRegs r; r.a0 = (uintptr_t)fds; r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_PIPE, &r);
}
int ksys_chdir(Kernel *k, const char *path)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_CHDIR, &r);
}
int ksys_getpid(Kernel *k)
{
    SysRegs r; r.a0 = r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_GETPID, &r);
}
int ksys_ps(Kernel *k, char *buf, int cap)
{
    SysRegs r; r.a0 = (uintptr_t)buf; r.a1 = (uintptr_t)cap; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_PS, &r);
}
int ksys_sleep(Kernel *k, int ms)
{
    SysRegs r; r.a0 = (uintptr_t)ms; r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_SLEEP, &r);
}
int ksys_beep(Kernel *k, int freq, int ms)
{
    SysRegs r; r.a0 = (uintptr_t)freq; r.a1 = (uintptr_t)ms; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_BEEP, &r);
}
int ksys_gettime(Kernel *k)
{
    SysRegs r; r.a0 = r.a1 = r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_GETTIME, &r);
}
int ksys_rename(Kernel *k, const char *src, const char *dst)
{
    SysRegs r; r.a0 = (uintptr_t)src; r.a1 = (uintptr_t)dst; r.a2 = r.a3 = 0;
    return kernel_syscall(k, SYS_RENAME, &r);
}
int ksys_list(Kernel *k, const char *path, VfsListCb cb, void *ud)
{
    SysRegs r; r.a0 = (uintptr_t)path; r.a1 = (uintptr_t)cb; r.a2 = (uintptr_t)ud; r.a3 = 0;
    return kernel_syscall(k, SYS_LIST, &r);
}

/* ============================================================ init & files */

static const char *os_release_text =
    "NAME=\"EUNWOO-OS DS\"\n"
    "VERSION=\"1.0.0 (Mint Tieut)\"\n"
    "ID=eunwoo-os\n"
    "PRETTY_NAME=\"EUNWOO-OS DS 1.0.0\"\n"
    "KERNEL_STYLE=\"fuzix/xv6-inspired no-MMU\"\n"
    "HOME_URL=\"github.com/cheolgwongwon-crypto/eunwoo-os-ds\"\n";

static const char *passwd_text =
    "root:x:0:0:root:/root:" OS_SHELL_PATH "\n"
    "eunwoo:x:1000:1000:Eunwoo:" OS_HOME_DIR ":" OS_SHELL_PATH "\n";

static const char *bashrc_text =
    "# ~/.bashrc - EUNWOO-OS DS v1.0.0\n"
    "export PS1='eunwoo@dsi:\\w\\$ '\n"
    "export EUNWOO=king\n"
    "export EDITION='Mint Tieut'\n"
    "alias ll='ls -la'\n"
    "alias ..='cd ..'\n"
    "alias cls='clear'\n"
    "echo 'bashrc loaded - hi eunwoo!'\n";

static const char *welcome_script =
    "#!/bin/ewsh\n"
    "# welcome.sh - try: sh welcome.sh\n"
    "echo '=============================='\n"
    "echo '  Welcome to EUNWOO-OS DS v1.0'\n"
    "echo '  kernel: mint tieut microkernel'\n"
    "echo '=============================='\n";

static const char *hello_text =
    "Hello from EUNWOO-OS DS v1.0.0!\n"
    "This file lives in ramfs (kernel heap).\n"
    "Try: cat hello.txt | grep Hello\n";

static const char *demo_loop_script =
    "#!/bin/ewsh\n"
    "# demo_loop.sh - bash-style FizzBuzz with $((...)) and pipes\n"
    "for i in $(seq 1 15); do\n"
    "  if [ $((i % 15)) -eq 0 ]; then\n"
    "    echo 'FizzBuzz'\n"
    "  elif [ $((i % 3)) -eq 0 ]; then\n"
    "    echo 'Fizz'\n"
    "  elif [ $((i % 5)) -eq 0 ]; then\n"
    "    echo 'Buzz'\n"
    "  else\n"
    "    echo $i\n"
    "  fi\n"
    "done | sort | uniq -c\n";

static const char *bin_names[] = {
    "ls", "cd", "pwd", "mkdir", "touch", "rm", "cp", "mv", "cat", "echo",
    "printf", "grep", "head", "tail", "wc", "sort", "uniq", "seq", "expr",
    "tr", "cut", "uname", "whoami", "hostname", "date", "uptime", "free",
    "df", "ps", "top", "clear", "history", "help", "man", "which", "true",
    "false", "sleep", "exit", "reboot", "neofetch", "hexdump", "xxd", "beep",
    "calc", "trevor", "420", "env", "export", "unset", "alias", "unalias",
    "sh", "bash", "source", "syscalls", "strace", NULL
};

void kernel_init(Kernel *k)
{
    int i;
    HBlk *b;

    memset(k, 0, sizeof(*k));
    b = hblk_at(k, 0);
    b->size = VFS_HEAP_SIZE;
    b->next = -1;
    b->used = 0;
    k->heap_head = 0;
    k->heap_used = 0;
    k->rng_state = 0xEA7B0A5u;
    k->current_pid = 4;
    k->sched_cursor = 0;
    k->run_idx = -1;
    kstr_copy(k->cwd, OS_HOME_DIR, VFS_PATH_LEN);

    /* root inode */
    memset(&k->nodes[0], 0, sizeof(Vnode));
    k->nodes[0].used = 1;
    k->nodes[0].kind = VK_DIR;
    k->nodes[0].perm = (uint16_t)norm_perm(P_MODE_DIR);
    k->nodes[0].name[0] = 0;
    k->nodes[0].parent = k->nodes[0].child = k->nodes[0].sibling = -1;
    k->nodes[0].data = -1;
    for (i = 1; i < VFS_MAX_NODES; i++) {
        k->nodes[i].parent = k->nodes[i].child = k->nodes[i].sibling = -1;
        k->nodes[i].data = -1;
    }

    vfs_mkdir(k, "/bin", 1);
    vfs_mkdir(k, "/etc", 1);
    vfs_mkdir(k, "/home", 1);
    vfs_mkdir(k, OS_HOME_DIR, 1);
    vfs_mkdir(k, "/proc", 1);
    vfs_mkdir(k, "/dev", 1);
    vfs_mkdir(k, "/tmp", 1);
    /* /sd mount point: created directly because vfs_mkdir("/sd") routes to the
     * SD bridge, which is not attached yet (main.c attaches it after init) */
    new_node(k, 0, "sd", VK_DIR, norm_perm(P_MODE_DIR), SP_NONE);

    for (i = 0; bin_names[i]; i++) {
        char p[48];
        int idx;
        snprintf(p, sizeof(p), "/bin/%s", bin_names[i]);
        vfs_touch(k, p);
        idx = vfs_lookup(k, p);
        if (idx >= 0) k->nodes[idx].perm = (uint16_t)norm_perm(P_MODE_EXEC);
    }

    vfs_write(k, "/etc/os-release", os_release_text, kstr_len(os_release_text), 0);
    vfs_write(k, "/etc/hostname", OS_HOST_NAME "\n", (int)strlen(OS_HOST_NAME) + 1, 0);
    vfs_write(k, "/etc/passwd", passwd_text, kstr_len(passwd_text), 0);
    vfs_write(k, "/etc/shells", OS_SHELL_PATH "\n", (int)strlen(OS_SHELL_PATH) + 1, 0);

    vfs_write(k, OS_HOME_DIR "/.bashrc", bashrc_text, kstr_len(bashrc_text), 0);
    vfs_write(k, OS_HOME_DIR "/welcome.sh", welcome_script, kstr_len(welcome_script), 0);
    vfs_write(k, OS_HOME_DIR "/hello.txt", hello_text, kstr_len(hello_text), 0);
    vfs_write(k, OS_HOME_DIR "/demo_loop.sh", demo_loop_script, kstr_len(demo_loop_script), 0);
    {
        int idx = vfs_lookup(k, OS_HOME_DIR "/welcome.sh");
        if (idx >= 0) k->nodes[idx].perm = (uint16_t)norm_perm(P_MODE_EXEC);
        idx = vfs_lookup(k, OS_HOME_DIR "/demo_loop.sh");
        if (idx >= 0) k->nodes[idx].perm = (uint16_t)norm_perm(P_MODE_EXEC);
    }

    /* procfs entries */
    new_node(k, vfs_lookup(k, "/proc"), "cpuinfo", VK_FILE, norm_perm(P_MODE_FILE), SP_CPUINFO);
    new_node(k, vfs_lookup(k, "/proc"), "meminfo", VK_FILE, norm_perm(P_MODE_FILE), SP_MEMINFO);
    new_node(k, vfs_lookup(k, "/proc"), "uptime", VK_FILE, norm_perm(P_MODE_FILE), SP_UPTIME);
    new_node(k, vfs_lookup(k, "/proc"), "version", VK_FILE, norm_perm(P_MODE_FILE), SP_VERSION);
    new_node(k, vfs_lookup(k, "/proc"), "tasks", VK_FILE, norm_perm(P_MODE_FILE), SP_TASKS);
    new_node(k, vfs_lookup(k, "/proc"), "syscalls", VK_FILE, norm_perm(P_MODE_FILE), SP_SYSCALLS);
    new_node(k, vfs_lookup(k, "/proc"), "inodes", VK_FILE, norm_perm(P_MODE_FILE), SP_INODES);

    /* devfs entries */
    new_node(k, vfs_lookup(k, "/dev"), "null", VK_DEV, norm_perm(P_MODE_DEV), SP_DEVNULL);
    new_node(k, vfs_lookup(k, "/dev"), "random", VK_DEV, norm_perm(P_MODE_DEV), SP_DEVRANDOM);
    new_node(k, vfs_lookup(k, "/dev"), "speaker", VK_DEV, norm_perm(P_MODE_DEV), SP_DEVSPEAKER);

    /* proc[] table (Fuzix/xv6 style): pid, ppid, state, name, ticks, mem_bytes */
    proc_add(k, 1, 0, "init", "kernel init ramfs", 65536, PROC_RUNNING, 0);
    proc_add(k, 2, 1, "kworker", "deferred kernel work", 24576, PROC_RUNNABLE, 5);
    proc_add(k, 3, 1, "vblankd", "60Hz vblank irq", 16384, PROC_SLEEPING, 10);
    proc_add(k, 4, 1, "ewsh", "EUNWOO shell", 131072, PROC_RUNNABLE, 2);
    proc_add(k, 5, 1, "sdwatch", "sd card watcher", 12288, PROC_SLEEPING, 15);
    k->proc_next_pid = 6;
    k->run_idx = 0;
}
