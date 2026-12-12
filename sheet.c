#define _GNU_SOURCE
#include "vimxel.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

Workbook *wb;
unsigned calc_gen = 1;
int default_colw = VX_DEFAULT_COLW;

/* ---------- util ---------- */

static void oom(void) { fputs("vimxel: out of memory\n", stderr); abort(); }

void *xmalloc(size_t n) { void *p = malloc(n ? n : 1); if (!p) oom(); return p; }
void *xcalloc(size_t a, size_t b) { void *p = calloc(a ? a : 1, b ? b : 1); if (!p) oom(); return p; }
void *xrealloc(void *p, size_t n) { p = realloc(p, n ? n : 1); if (!p) oom(); return p; }
char *xstrdup(const char *s) { size_t n = strlen(s) + 1; char *d = xmalloc(n); memcpy(d, s, n); return d; }

static void buf_grow(Buf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2 : 64;
    while (nc < b->len + extra + 1) nc *= 2;
    b->d = xrealloc(b->d, nc);
    b->cap = nc;
}
void buf_putn(Buf *b, const char *s, size_t n) {
    buf_grow(b, n);
    memcpy(b->d + b->len, s, n);
    b->len += n;
    b->d[b->len] = 0;
}
void buf_putc(Buf *b, char c) { buf_putn(b, &c, 1); }
void buf_puts(Buf *b, const char *s) { buf_putn(b, s, strlen(s)); }
void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    char tmp[256];
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { buf_putn(b, tmp, n); return; }
    buf_grow(b, n);
    va_start(ap, fmt);
    vsnprintf(b->d + b->len, n + 1, fmt, ap);
    va_end(ap);
    b->len += n;
}
char *buf_take(Buf *b) {
    if (!b->d) return xstrdup("");
    char *d = b->d;
    b->d = NULL; b->len = b->cap = 0;
    return d;
}

/* ---------- sheet storage ---------- */

Sheet *sheet_new(const char *name) {
    Sheet *s = xcalloc(1, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    return s;
}

static void cell_clear_text(Cell *c) {
    free(c->text);
    c->text = NULL;
    val_free(&c->val);
    c->gen = 0;
    c->busy = 0;
}

static void cell_clear(Cell *c) {
    cell_clear_text(c);
    free(c->fmt);
    c->fmt = NULL;
    memset(&c->st, 0, sizeof c->st);
}

int style_empty(CellStyle st) { return !st.fg && !st.bg && !st.attr && !st.neg; }

int cell_used(const Cell *c) { return c->text || c->fmt || !style_empty(c->st); }

static void row_clear(Row *row, int from) {
    for (int c = from < 0 ? 0 : from; c < row->n; c++) cell_clear(&row->c[c]);
}

void sheet_free(Sheet *s) {
    if (!s) return;
    for (int r = 0; r < s->nrows; r++) { row_clear(&s->rows[r], 0); free(s->rows[r].c); }
    free(s->rows);
    free(s->colw);
    free(s);
}

Cell *cell_get(Sheet *s, int r, int c) {
    if (r < 0 || c < 0 || r >= s->nrows) return NULL;
    Row *row = &s->rows[r];
    if (c >= row->n) return NULL;
    return &row->c[c];
}

const char *cell_text(Sheet *s, int r, int c) {
    Cell *x = cell_get(s, r, c);
    return x ? x->text : NULL;
}

static void ensure_rows(Sheet *s, int n) {
    if (n <= s->nrows) return;
    int nn = s->nrows ? s->nrows : 64;
    while (nn < n) nn *= 2;
    if (nn > VX_MAX_ROWS) nn = VX_MAX_ROWS;
    s->rows = xrealloc(s->rows, (size_t)nn * sizeof(Row));
    memset(s->rows + s->nrows, 0, (size_t)(nn - s->nrows) * sizeof(Row));
    s->nrows = nn;
}

static void ensure_cols(Row *row, int n) {
    if (n <= row->n) return;
    int nn = row->n ? row->n : 16;
    while (nn < n) nn *= 2;
    if (nn > VX_MAX_COLS) nn = VX_MAX_COLS;
    row->c = xrealloc(row->c, (size_t)nn * sizeof(Cell));
    memset(row->c + row->n, 0, (size_t)(nn - row->n) * sizeof(Cell));
    row->n = nn;
}

Cell *cell_ensure(Sheet *s, int r, int c) {
    if (r < 0 || c < 0 || r >= VX_MAX_ROWS || c >= VX_MAX_COLS) return NULL;
    ensure_rows(s, r + 1);
    ensure_cols(&s->rows[r], c + 1);
    return &s->rows[r].c[c];
}

void cell_set(Sheet *s, int r, int c, const char *text) {
    if (r < 0 || c < 0 || r >= VX_MAX_ROWS || c >= VX_MAX_COLS) return;
    calc_gen++;
    if (!text || !*text) {
        Cell *x = cell_get(s, r, c);
        if (x) cell_clear_text(x);
        return;
    }
    char *t = xstrdup(text);
    Cell *x = cell_ensure(s, r, c);
    cell_clear_text(x);
    x->text = t;
}

void cell_set_fmt(Sheet *s, int r, int c, const char *fmt) {
    Cell *x = fmt && *fmt ? cell_ensure(s, r, c) : cell_get(s, r, c);
    if (!x) return;
    char *f = fmt && *fmt ? xstrdup(fmt) : NULL;
    free(x->fmt);
    x->fmt = f;
}

void cell_set_style(Sheet *s, int r, int c, CellStyle st) {
    Cell *x = style_empty(st) ? cell_get(s, r, c) : cell_ensure(s, r, c);
    if (x) x->st = st;
}

int col_width(Sheet *s, int c) {
    if (c >= 0 && c < s->ncolw && s->colw[c] > 0) return s->colw[c];
    return default_colw;
}

static void ensure_colw(Sheet *s, int n) {
    if (n <= s->ncolw) return;
    int nn = s->ncolw ? s->ncolw : 32;
    while (nn < n) nn *= 2;
    if (nn > VX_MAX_COLS) nn = VX_MAX_COLS;
    s->colw = xrealloc(s->colw, (size_t)nn * sizeof(int));
    memset(s->colw + s->ncolw, 0, (size_t)(nn - s->ncolw) * sizeof(int));
    s->ncolw = nn;
}

void set_col_width(Sheet *s, int c, int w) {
    if (c < 0 || c >= VX_MAX_COLS) return;
    if (w < 1) w = 1;
    if (w > 200) w = 200;
    ensure_colw(s, c + 1);
    s->colw[c] = w;
}

int row_last_col(Sheet *s, int r) {
    if (r < 0 || r >= s->nrows) return -1;
    Row *row = &s->rows[r];
    for (int c = row->n - 1; c >= 0; c--)
        if (row->c[c].text) return c;
    return -1;
}

void sheet_extent(Sheet *s, int *maxr, int *maxc) {
    int mr = -1, mc = -1;
    for (int r = 0; r < s->nrows; r++) {
        int lc = row_last_col(s, r);
        if (lc >= 0) { mr = r; if (lc > mc) mc = lc; }
    }
    *maxr = mr;
    *maxc = mc;
}

/* last cell in a row holding text, a format or a style */
static int row_last_used(Sheet *s, int r) {
    if (r < 0 || r >= s->nrows) return -1;
    Row *row = &s->rows[r];
    for (int c = row->n - 1; c >= 0; c--)
        if (cell_used(&row->c[c])) return c;
    return -1;
}

static int last_used_row(Sheet *s) {
    for (int r = s->nrows - 1; r >= 0; r--)
        if (row_last_used(s, r) >= 0) return r;
    return -1;
}

/* ---------- reference fix-ups for structural edits ---------- */

typedef struct { Sheet *owner, *target; int axis, at, n; } StructCtx;

static int adj_pair(int *p1, int *p2, int at, int n, int max) {
    if (n > 0) {   /* insert n before index at */
        if (*p1 >= at) *p1 += n;
        if (p2 && *p2 >= at) *p2 += n;
        if (*p1 >= max || (p2 && *p2 >= max)) return 0;
        return 1;
    }
    int k = -n, end = at + k;   /* delete [at, end) */
    if (!p2) {
        if (*p1 >= at && *p1 < end) return 0;
        if (*p1 >= end) *p1 -= k;
        return 1;
    }
    int lo = *p1, hi = *p2, swapped = 0;
    if (lo > hi) { int t = lo; lo = hi; hi = t; swapped = 1; }
    int nlo = lo < at ? lo : (lo >= end ? lo - k : at);
    int nhi = hi < at ? hi : (hi >= end ? hi - k : at - 1);
    if (nhi < nlo) return 0;
    if (swapped) { *p1 = nhi; *p2 = nlo; } else { *p1 = nlo; *p2 = nhi; }
    return 1;
}

static int struct_cb(void *vctx, RefTok *a, RefTok *b) {
    StructCtx *x = vctx;
    Sheet *t = a->has_sheet ? wb_find_sheet(wb, a->sheet) : x->owner;
    if (t != x->target) return 1;
    if (x->axis == 0) return adj_pair(&a->row, b ? &b->row : NULL, x->at, x->n, VX_MAX_ROWS);
    return adj_pair(&a->col, b ? &b->col : NULL, x->at, x->n, VX_MAX_COLS);
}

static void rewrite_all(RefFn fn, void *ctx, Sheet **owner) {
    for (int i = 0; i < wb->n; i++) {
        Sheet *s = wb->sheets[i];
        if (owner) *owner = s;
        for (int r = 0; r < s->nrows; r++) {
            Row *row = &s->rows[r];
            for (int c = 0; c < row->n; c++) {
                Cell *x = &row->c[c];
                if (!is_formula(x->text)) continue;
                char *nt = rewrite_refs(x->text, fn, ctx);
                if (strcmp(nt, x->text)) { free(x->text); x->text = nt; }
                else free(nt);
            }
        }
    }
    calc_gen++;
}

static void fix_refs(Sheet *s, int axis, int at, int n) {
    StructCtx x = { NULL, s, axis, at, n };
    rewrite_all(struct_cb, &x, &x.owner);
}

void insert_rows(Sheet *s, int at, int n) {
    if (n <= 0 || at < 0 || at >= VX_MAX_ROWS) return;
    if (n > VX_MAX_ROWS - at) n = VX_MAX_ROWS - at;
    fix_refs(s, 0, at, n);
    int last = last_used_row(s);
    if (last >= at) {
        for (int r = VX_MAX_ROWS - n; r <= last; r++)       /* rows pushed off the end */
            if (r >= at && r < s->nrows) row_clear(&s->rows[r], 0);
        last = last_used_row(s);
        if (last >= at) {
            ensure_rows(s, last + n + 1);
            for (int r = last; r >= at; r--) {
                Row t = s->rows[r]; s->rows[r] = s->rows[r + n]; s->rows[r + n] = t;
            }
        }
    }
    calc_gen++;
}

void delete_rows(Sheet *s, int at, int n) {
    if (n <= 0 || at < 0) return;
    fix_refs(s, 0, at, -n);
    if (at < s->nrows) {
        int end = at + n > s->nrows ? s->nrows : at + n;
        for (int r = at; r < end; r++) row_clear(&s->rows[r], 0);
        int k = end - at;
        for (int r = at; r + k < s->nrows; r++) {
            Row t = s->rows[r]; s->rows[r] = s->rows[r + k]; s->rows[r + k] = t;
        }
    }
    calc_gen++;
}

void insert_cols(Sheet *s, int at, int n) {
    if (n <= 0 || at < 0 || at >= VX_MAX_COLS) return;
    if (n > VX_MAX_COLS - at) n = VX_MAX_COLS - at;
    fix_refs(s, 1, at, n);
    for (int r = 0; r < s->nrows; r++) {
        Row *row = &s->rows[r];
        int last = row_last_used(s, r);
        if (last < at) continue;
        row_clear(row, VX_MAX_COLS - n);
        last = row_last_used(s, r);
        if (last < at) continue;
        ensure_cols(row, last + n + 1);
        for (int c = last; c >= at; c--) {
            Cell t = row->c[c]; row->c[c] = row->c[c + n]; row->c[c + n] = t;
        }
    }
    int old = s->ncolw;
    if (at < old) {
        ensure_colw(s, old + n);
        int cnt = (old < s->ncolw - n ? old : s->ncolw - n) - at;
        if (cnt > 0) memmove(&s->colw[at + n], &s->colw[at], (size_t)cnt * sizeof(int));
        for (int i = 0; i < n && at + i < s->ncolw; i++) s->colw[at + i] = 0;
    }
    calc_gen++;
}

void delete_cols(Sheet *s, int at, int n) {
    if (n <= 0 || at < 0) return;
    fix_refs(s, 1, at, -n);
    for (int r = 0; r < s->nrows; r++) {
        Row *row = &s->rows[r];
        if (at >= row->n) continue;
        int end = at + n > row->n ? row->n : at + n;
        for (int c = at; c < end; c++) cell_clear(&row->c[c]);
        int k = end - at;
        for (int c = at; c + k < row->n; c++) {
            Cell t = row->c[c]; row->c[c] = row->c[c + k]; row->c[c + k] = t;
        }
    }
    if (at < s->ncolw) {
        int end = at + n > s->ncolw ? s->ncolw : at + n;
        memmove(&s->colw[at], &s->colw[end], (size_t)(s->ncolw - end) * sizeof(int));
        for (int i = s->ncolw - (end - at); i < s->ncolw; i++) s->colw[i] = 0;
    }
    calc_gen++;
}

/* ---------- workbook ---------- */

Workbook *wb_new(void) { return xcalloc(1, sizeof(Workbook)); }

void wb_free(Workbook *w) {
    if (!w) return;
    for (int i = 0; i < w->n; i++) sheet_free(w->sheets[i]);
    free(w->sheets);
    free(w);
}

Sheet *wb_add_sheet(Workbook *w, const char *name, int at) {
    Sheet *s = sheet_new(name);
    w->sheets = xrealloc(w->sheets, (size_t)(w->n + 1) * sizeof(Sheet *));
    if (at < 0 || at > w->n) at = w->n;
    memmove(w->sheets + at + 1, w->sheets + at, (size_t)(w->n - at) * sizeof(Sheet *));
    w->sheets[at] = s;
    w->n++;
    calc_gen++;
    return s;
}

void wb_remove_sheet(Workbook *w, int idx) {
    if (idx < 0 || idx >= w->n) return;
    sheet_free(w->sheets[idx]);
    memmove(w->sheets + idx, w->sheets + idx + 1, (size_t)(w->n - idx - 1) * sizeof(Sheet *));
    w->n--;
    if (w->cur >= w->n) w->cur = w->n - 1;
    if (w->cur < 0) w->cur = 0;
    calc_gen++;
}

Sheet *wb_find_sheet(Workbook *w, const char *name) {
    for (int i = 0; i < w->n; i++)
        if (!strcasecmp(w->sheets[i]->name, name)) return w->sheets[i];
    return NULL;
}

typedef struct { char old[VX_NAME_LEN]; const char *new_name; } RenameCtx;

static int rename_cb(void *vctx, RefTok *a, RefTok *b) {
    (void)b;
    RenameCtx *x = vctx;
    if (a->has_sheet && !strcasecmp(a->sheet, x->old))
        snprintf(a->sheet, sizeof a->sheet, "%s", x->new_name);
    return 1;
}

void wb_rename_sheet(Workbook *w, int idx, const char *name) {
    if (idx < 0 || idx >= w->n) return;
    RenameCtx x;
    snprintf(x.old, sizeof x.old, "%s", w->sheets[idx]->name);
    x.new_name = name;
    Workbook *saved = wb;
    wb = w;
    rewrite_all(rename_cb, &x, NULL);
    wb = saved;
    snprintf(w->sheets[idx]->name, sizeof w->sheets[idx]->name, "%s", name);
}

/* ---------- native format ---------- */

static void put_escaped(Buf *b, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '\\': buf_puts(b, "\\\\"); break;
        case '\n': buf_puts(b, "\\n"); break;
        case '\t': buf_puts(b, "\\t"); break;
        case '\r': buf_puts(b, "\\r"); break;
        default: buf_putc(b, *s);
        }
    }
}

static char *unescape(const char *s) {
    Buf b = {0};
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': buf_putc(&b, '\n'); break;
            case 't': buf_putc(&b, '\t'); break;
            case 'r': buf_putc(&b, '\r'); break;
            default: buf_putc(&b, *s);
            }
        } else buf_putc(&b, *s);
    }
    return buf_take(&b);
}

char *wb_serialize(Workbook *w) {
    Buf b = {0};
    buf_puts(&b, "# vimxel 1\n");
    buf_printf(&b, "current %d\n", w->cur);
    for (int i = 0; i < w->n; i++) {
        Sheet *s = w->sheets[i];
        buf_printf(&b, "sheet %s\n", s->name);
        buf_printf(&b, "cursor %d %d %d %d\n", s->cr, s->cc, s->top, s->left);
        if (s->frow || s->fcol) buf_printf(&b, "freeze %d %d\n", s->frow, s->fcol);
        for (int c = 0; c < s->ncolw; c++)
            if (s->colw[c] > 0)
                buf_printf(&b, "width %d %d\n", c, s->colw[c]);
        for (int r = 0; r < s->nrows; r++) {
            Row *row = &s->rows[r];
            for (int c = 0; c < row->n; c++) {
                Cell *x = &row->c[c];
                if (!cell_used(x)) continue;
                char cn[8];
                col_name(c, cn);
                if (x->text) {
                    buf_printf(&b, "cell %s%d ", cn, r + 1);
                    put_escaped(&b, x->text);
                    buf_putc(&b, '\n');
                }
                if (x->fmt) {
                    buf_printf(&b, "fmt %s%d ", cn, r + 1);
                    put_escaped(&b, x->fmt);
                    buf_putc(&b, '\n');
                }
                if (!style_empty(x->st))
                    buf_printf(&b, "style %s%d %d %d %d %d\n", cn, r + 1, x->st.fg, x->st.bg, x->st.attr, x->st.neg);
            }
        }
    }
    return buf_take(&b);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

Workbook *wb_deserialize(const char *data) {
    Workbook *w = wb_new();
    Sheet *s = NULL;
    int cur = 0;
    const char *p = data;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char *line = xmalloc(len + 1);
        memcpy(line, p, len);
        line[len] = 0;
        if (len && line[len - 1] == '\r') line[--len] = 0;

        if (!strncmp(line, "sheet ", 6)) {
            s = wb_add_sheet(w, line + 6, -1);
        } else if (!strncmp(line, "current ", 8)) {
            cur = atoi(line + 8);
        } else if (s && !strncmp(line, "cursor ", 7)) {
            sscanf(line + 7, "%d %d %d %d", &s->cr, &s->cc, &s->top, &s->left);
            s->cr = clampi(s->cr, 0, VX_MAX_ROWS - 1);
            s->cc = clampi(s->cc, 0, VX_MAX_COLS - 1);
            s->top = clampi(s->top, 0, VX_MAX_ROWS - 1);
            s->left = clampi(s->left, 0, VX_MAX_COLS - 1);
        } else if (s && !strncmp(line, "freeze ", 7)) {
            sscanf(line + 7, "%d %d", &s->frow, &s->fcol);
            s->frow = clampi(s->frow, 0, 1000);
            s->fcol = clampi(s->fcol, 0, 1000);
        } else if (s && (!strncmp(line, "fmt ", 4) || !strncmp(line, "style ", 6))) {
            int isfmt = line[0] == 'f';
            char *ref = line + (isfmt ? 4 : 6), *sp = strchr(ref, ' ');
            int r, c;
            if (sp) {
                *sp = 0;
                if (parse_cell_ref(ref, &r, &c)) {
                    if (isfmt) {
                        char *t = unescape(sp + 1);
                        cell_set_fmt(s, r, c, t);
                        free(t);
                    } else {
                        int a[4] = {0};
                        sscanf(sp + 1, "%d %d %d %d", &a[0], &a[1], &a[2], &a[3]);
                        CellStyle st = { (unsigned char)clampi(a[0], 0, 8), (unsigned char)clampi(a[1], 0, 8),
                                         (unsigned char)(a[2] & 7), (unsigned char)clampi(a[3], 0, 8) };
                        cell_set_style(s, r, c, st);
                    }
                }
            }
        } else if (s && !strncmp(line, "width ", 6)) {
            int c, wd;
            if (sscanf(line + 6, "%d %d", &c, &wd) == 2) set_col_width(s, c, wd);
        } else if (s && !strncmp(line, "cell ", 5)) {
            char *ref = line + 5, *sp = strchr(ref, ' ');
            if (sp) {
                *sp = 0;
                int r, c;
                if (parse_cell_ref(ref, &r, &c)) {
                    char *t = unescape(sp + 1);
                    cell_set(s, r, c, t);
                    free(t);
                }
            }
        }
        free(line);
        p = e ? e + 1 : p + len;
    }
    if (!w->n) wb_add_sheet(w, "Sheet1", -1);
    w->cur = clampi(cur, 0, w->n - 1);
    return w;
}

/* ---------- CSV ---------- */

int is_csv_path(const char *path) {
    size_t n = strlen(path);
    return n >= 4 && (!strcasecmp(path + n - 4, ".csv") || !strcasecmp(path + n - 4, ".tsv"));
}

static void csv_field(Buf *b, const char *s, char delim) {
    int q = s[0] == ' ' || strchr(s, '"') || strchr(s, '\n') || strchr(s, '\r') || strchr(s, delim);
    if (!q) { buf_puts(b, s); return; }
    buf_putc(b, '"');
    for (; *s; s++) {
        if (*s == '"') buf_putc(b, '"');
        buf_putc(b, *s);
    }
    buf_putc(b, '"');
}

static char *csv_serialize(Sheet *s, char delim) {
    Buf b = {0};
    int maxr, maxc;
    sheet_extent(s, &maxr, &maxc);
    for (int r = 0; r <= maxr; r++) {
        for (int c = 0; c <= maxc; c++) {
            if (c) buf_putc(&b, delim);
            char tmp[512];
            format_plain(eval_cell(s, r, c), tmp, sizeof tmp);
            const Value *v = eval_cell(s, r, c);
            csv_field(&b, v->type == V_STR ? v->str : tmp, delim);
        }
        buf_putc(&b, '\n');
    }
    return buf_take(&b);
}

static char csv_detect(const char *d) {
    int comma = 0, semi = 0, tab = 0, inq = 0;
    for (const char *p = d; *p && (inq || *p != '\n'); p++) {
        if (*p == '"') inq = !inq;
        else if (!inq && *p == ',') comma++;
        else if (!inq && *p == ';') semi++;
        else if (!inq && *p == '\t') tab++;
    }
    if (tab > comma && tab > semi) return '\t';
    if (semi > comma) return ';';
    return ',';
}

static void csv_flush(Sheet *s, Buf *f, int r, int c) {
    char *t = buf_take(f);
    if (*t) cell_set(s, r, c, t);
    free(t);
}

static void csv_parse(Sheet *s, const char *d) {
    char delim = csv_detect(d);
    Buf f = {0};
    int r = 0, c = 0, inq = 0, dirty = 0;
    const char *p = d;
    while (*p) {
        if (inq) {
            if (*p == '"') {
                if (p[1] == '"') { buf_putc(&f, '"'); p += 2; continue; }
                inq = 0; p++; continue;
            }
            buf_putc(&f, *p++);
            continue;
        }
        if (*p == '"') { inq = 1; dirty = 1; p++; continue; }
        if (*p == delim) { csv_flush(s, &f, r, c); c++; p++; dirty = 1; continue; }
        if (*p == '\r') { p++; continue; }
        if (*p == '\n') { csv_flush(s, &f, r, c); r++; c = 0; p++; dirty = 0; continue; }
        buf_putc(&f, *p++);
        dirty = 1;
    }
    if (dirty || f.len) csv_flush(s, &f, r, c);
    free(f.d);
}

/* ---------- files ---------- */

char *read_file(const char *path, size_t *len, char *err, size_t errlen) {
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return NULL; }
    Buf b = {0};
    char tmp[65536];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) buf_putn(&b, tmp, n);
    int bad = ferror(f);
    fclose(f);
    if (bad) { free(b.d); snprintf(err, errlen, "%s: read error", path); return NULL; }
    if (len) *len = b.len;
    return buf_take(&b);
}

int is_xlsx_path(const char *path) {
    size_t n = strlen(path);
    return n >= 5 && !strcasecmp(path + n - 5, ".xlsx");
}

int wb_save(Workbook *w, const char *path, char *err, size_t errlen) {
    if (is_xlsx_path(path)) return xlsx_save(w, path, err, errlen);
    if (is_ods_path(path)) return ods_save(w, path, err, errlen);
    char *data;
    if (is_csv_path(path)) {
        size_t n = strlen(path);
        data = csv_serialize(w->sheets[w->cur], !strcasecmp(path + n - 4, ".tsv") ? '\t' : ',');
    } else {
        data = wb_serialize(w);
    }
    FILE *f = fopen(path, "wb");
    if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); free(data); return 0; }
    size_t len = strlen(data);
    int ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    free(data);
    if (!ok) { snprintf(err, errlen, "%s: write error", path); return 0; }
    return 1;
}

/* Imported column widths come from proportional fonts: widen columns whose formatted
   numbers and dates would otherwise show as ### in a terminal. */
static void fit_numbers(Workbook *w) {
    for (int i = 0; w && i < w->n; i++) {
        Sheet *s = w->sheets[i];
        for (int r = 0; r < s->nrows; r++)
            for (int c = 0; c < s->rows[r].n; c++) {
                Cell *x = &s->rows[r].c[c];
                const char *f = x->text ? cell_fmt(x) : NULL;
                if (!f) continue;
                const Value *v = eval_cell(s, r, c);
                if (v->type != V_NUM) continue;
                char buf[256];
                int al, need = 1;
                format_value(v, f, 200, buf, sizeof buf, &al);
                for (const char *p = buf; *p; p++) if (((unsigned char)*p & 0xC0) != 0x80) need++;
                if (need > col_width(s, c) && need <= 40) set_col_width(s, c, need);
            }
    }
}

Workbook *wb_load(const char *path, char *err, size_t errlen) {
    if (is_xlsx_path(path) || is_ods_path(path)) {
        Workbook *w = is_xlsx_path(path) ? xlsx_load(path, err, errlen) : ods_load(path, err, errlen);
        Workbook *saved = wb;
        wb = w;                       /* formulas resolve tab names through the global workbook */
        fit_numbers(w);
        wb = saved;
        return w;
    }
    char *data = read_file(path, NULL, err, errlen);
    if (!data) return NULL;
    Workbook *w;
    if (!is_csv_path(path) && (!*data || !strncmp(data, "# vimxel", 8))) {
        w = wb_deserialize(data);
    } else {
        /* sheet named after the file */
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        char name[VX_NAME_LEN];
        snprintf(name, sizeof name, "%s", base);
        char *dot = strrchr(name, '.');
        if (dot && dot != name) *dot = 0;
        w = wb_new();
        csv_parse(wb_add_sheet(w, name[0] ? name : "Sheet1", -1), data);
    }
    free(data);
    return w;
}
