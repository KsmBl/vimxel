#define _GNU_SOURCE
#define _XOPEN_SOURCE_EXTENDED 1
#define NCURSES_WIDECHAR 1
#include "vimxel.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <ncurses.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define FN(k)   ((k) + 0x110000)   /* curses function keys live above unicode */
#define CTRL(c) ((c) & 0x1f)
#define ESC     27
#define MAX_UNDO 200
#define HIST     100
#define MAXVIS   1024
#define MAX_MAPS 128

enum { M_NORMAL, M_INSERT, M_VISUAL, M_VLINE, M_COMMAND, M_SEARCH };
enum { P_HEAD = 1, P_HEADCUR, P_CURSOR, P_SEL, P_ERR, P_TABACT, P_MNORM, P_MINS, P_MVIS, P_INFO, P_PICK, P_NGROUPS };
enum { P_STYLE = 32 };   /* 32 + fg*9 + bg */
enum { CLIP_NONE, CLIP_CELLS, CLIP_ROWS, CLIP_COLS };

typedef struct { char *buf; size_t len, cap, cur; } Line;
typedef struct { char *text, *fmt; CellStyle st; } CCell;

static int mode = M_NORMAL;
static char filename[4096];
static int modified, quit, colors, style_pairs;
static char msg[512];
static int msg_err;
static int count, pending;
static int vr, vc;                 /* visual anchor */
static int grid_h = 1;
static Line edit, cmd;
static int cmd_kind;
static char last_search[256];
static int last_search_back;
static int cmd_sel, cmd_r1, cmd_c1, cmd_r2, cmd_c2;   /* selection active for ':' */
static char *hist[HIST];
static int nhist, hist_pos;
static char *undo_st[MAX_UNDO], *redo_st[MAX_UNDO];
static int nundo, nredo;
static struct { int kind, h, w, r0, c0; CCell *cells; } clip;

/* options */
static int opt_autosave = 0, opt_swap = 1, opt_mouse = 1, opt_negred = 0;

/* change tracking for swap/autosave */
static unsigned long change_tick, swap_tick;
static time_t last_change, last_autosave;
static char swap_path[4200];
static volatile sig_atomic_t got_signal;
static int keep_swap;   /* user chose to quit at the swap prompt: leave the file alone */

/* formula reference picking */
static int pick_on, pick_r, pick_c, pick_ar, pick_ac;
static size_t pick_pos, pick_len;
static int tab_origin = -1;

/* layout of the last frame, for mouse hit-testing */
static int L_nv, L_vcol[MAXVIS], L_vx[MAXVIS], L_vw[MAXVIS], L_nr, L_vrow[512], L_gw;
static int L_ntab, L_tabx0[256], L_tabx1[256], L_tabi[256];
static int mouse_down, mouse_pick, drag_r, drag_c;
static double last_click_t;
static int last_click_r = -1, last_click_c = -1;

/* key mappings (non-recursive, normal & visual mode) */
static struct { int lhs; int *rhs; int n; } maps[MAX_MAPS];
static int nmaps;
static int kq[4096], kq_len;

/* color groups, changeable with :color */
static short grp_fg[P_NGROUPS], grp_bg[P_NGROUPS];

static Sheet *cur(void) { return wb->sheets[wb->cur]; }

static void setmsg(int err, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    msg_err = err;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static double now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static void clamp_cursor(Sheet *s) {
    s->cr = clampi(s->cr, 0, VX_MAX_ROWS - 1);
    s->cc = clampi(s->cc, 0, VX_MAX_COLS - 1);
    if (s->top < 0) s->top = 0;
    if (s->left < 0) s->left = 0;
}

/* ---------- utf-8 / drawing helpers ---------- */

static size_t u8_next(const char *s, size_t i) {
    if (!s[i]) return i;
    i++;
    while (((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

static size_t u8_prev(const char *s, size_t i) {
    if (i == 0) return 0;
    i--;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

static int u8_width(const char *s, size_t n) {
    mbstate_t st;
    memset(&st, 0, sizeof st);
    int w = 0;
    size_t i = 0;
    while (i < n && s[i]) {
        wchar_t wc;
        size_t k = mbrtowc(&wc, s + i, n - i, &st);
        if (k == (size_t)-1 || k == (size_t)-2) { w++; i++; memset(&st, 0, sizeof st); continue; }
        if (k == 0) break;
        int cw = wcwidth(wc);
        w += cw < 0 ? 1 : cw;
        i += k;
    }
    return w;
}

/* print at most maxw screen columns of s; control characters become spaces */
static void put_clipped(int y, int x, const char *s, int maxw) {
    if (x < 0 || x >= COLS || maxw <= 0) return;
    if (x + maxw > COLS) maxw = COLS - x;
    mbstate_t st;
    memset(&st, 0, sizeof st);
    size_t i = 0, len = strlen(s);
    int w = 0;
    while (i < len) {
        wchar_t wc;
        size_t k = mbrtowc(&wc, s + i, len - i, &st);
        int cw;
        if (k == (size_t)-1 || k == (size_t)-2 || k == 0) { k = 1; cw = 1; memset(&st, 0, sizeof st); }
        else { cw = wcwidth(wc); if (cw < 0) cw = 1; }
        if (w + cw > maxw) break;
        w += cw;
        i += k;
    }
    char *tmp = xmalloc(i + 1);
    for (size_t j = 0; j < i; j++) tmp[j] = (unsigned char)s[j] < 32 ? ' ' : s[j];
    tmp[i] = 0;
    mvaddnstr(y, x, tmp, (int)i);
    free(tmp);
}

static attr_t A(int pair) {
    if (colors) return COLOR_PAIR(pair);
    switch (pair) {
    case P_HEAD: case P_INFO: return A_BOLD;
    case P_ERR: return A_UNDERLINE;
    default: return A_REVERSE;
    }
}

static void hl(int y, int x, int n, int pair) {
    if (n <= 0) return;
    if (colors) mvchgat(y, x, n, pair == P_CURSOR ? A_BOLD : A_NORMAL, (short)pair, NULL);
    else mvchgat(y, x, n, pair == P_CURSOR ? A_REVERSE | A_BOLD : A_REVERSE, 0, NULL);
}

static attr_t style_attr(CellStyle st, const Value *v) {
    attr_t a = 0;
    int fg = st.fg;
    if (v && v->type == V_NUM && v->num < 0) {
        if (st.neg) fg = st.neg;
        else if (opt_negred) fg = 2;
    }
    if (st.attr & ST_BOLD) a |= A_BOLD;
    if (st.attr & ST_ITALIC) a |= A_ITALIC;
    if (st.attr & ST_UNDERLINE) a |= A_UNDERLINE;
    if (v && v->type == V_ERR && !fg && !st.bg) return a | A(P_ERR) | A_BOLD;
    if ((fg || st.bg) && style_pairs) a |= COLOR_PAIR(P_STYLE + fg * 9 + st.bg);
    else if (st.bg && !colors) a |= A_REVERSE;
    return a;
}

/* ---------- line editor ---------- */

static void line_reserve(Line *l, size_t n) {
    if (n + 1 <= l->cap) return;
    size_t nc = l->cap ? l->cap : 64;
    while (nc < n + 1) nc *= 2;
    l->buf = xrealloc(l->buf, nc);
    l->cap = nc;
}

static void line_set(Line *l, const char *s) {
    size_t n = strlen(s);
    line_reserve(l, n);
    memcpy(l->buf, s, n + 1);
    l->len = l->cur = n;
}

static void line_ins(Line *l, const char *s, size_t n) {
    line_reserve(l, l->len + n);
    memmove(l->buf + l->cur + n, l->buf + l->cur, l->len - l->cur + 1);
    memcpy(l->buf + l->cur, s, n);
    l->len += n;
    l->cur += n;
}

static void line_del(Line *l, size_t a, size_t b) {
    if (b <= a) return;
    memmove(l->buf + a, l->buf + b, l->len - b + 1);
    l->len -= b - a;
    if (l->cur > b) l->cur -= b - a;
    else if (l->cur > a) l->cur = a;
}

static int word_char(char c) { return isalnum((unsigned char)c) || c == '_' || ((unsigned char)c & 0x80); }

static int line_key(Line *l, int k) {
    switch (k) {
    case FN(KEY_LEFT): case FN(KEY_SLEFT): l->cur = u8_prev(l->buf, l->cur); return 1;
    case FN(KEY_RIGHT): case FN(KEY_SRIGHT): l->cur = u8_next(l->buf, l->cur); return 1;
    case FN(KEY_HOME): case CTRL('a'): l->cur = 0; return 1;
    case FN(KEY_END): case CTRL('e'): l->cur = l->len; return 1;
    case FN(KEY_BACKSPACE): case 127: case CTRL('h'):
        if (l->cur > 0) line_del(l, u8_prev(l->buf, l->cur), l->cur);
        return 1;
    case FN(KEY_DC):
        if (l->cur < l->len) line_del(l, l->cur, u8_next(l->buf, l->cur));
        return 1;
    case CTRL('w'): {
        size_t p = l->cur;
        while (p > 0 && l->buf[p - 1] == ' ') p--;
        if (p > 0 && word_char(l->buf[p - 1])) while (p > 0 && word_char(l->buf[p - 1])) p--;
        else if (p > 0) p--;
        line_del(l, p, l->cur);
        return 1;
    }
    case CTRL('u'): line_del(l, 0, l->cur); return 1;
    case CTRL('k'): line_del(l, l->cur, l->len); return 1;
    }
    if (k >= 32 && k < 0x110000 && k != 127) {
        char mb[MB_LEN_MAX];
        mbstate_t st;
        memset(&st, 0, sizeof st);
        size_t n = wcrtomb(mb, (wchar_t)k, &st);
        if (n != (size_t)-1) line_ins(l, mb, n);
        return 1;
    }
    return 0;
}

static int draw_line_edit(int y, int x, int maxw, Line *l) {
    size_t start = 0;
    while (start < l->cur && u8_width(l->buf + start, l->cur - start) > maxw - 1)
        start = u8_next(l->buf, start);
    put_clipped(y, x, l->buf + start, maxw);
    return x + u8_width(l->buf + start, l->cur - start);
}

/* ---------- undo ---------- */

static void stack_push(char **st, int *n, char *d) {
    if (*n == MAX_UNDO) {
        free(st[0]);
        memmove(st, st + 1, (MAX_UNDO - 1) * sizeof *st);
        (*n)--;
    }
    st[(*n)++] = d;
}

static void undo_clear(void) {
    for (int i = 0; i < nundo; i++) free(undo_st[i]);
    for (int i = 0; i < nredo; i++) free(redo_st[i]);
    nundo = nredo = 0;
}

static void touch(void) {
    modified = 1;
    change_tick++;
    last_change = time(NULL);
}

/* every modification starts with this */
static void undo_push(void) {
    stack_push(undo_st, &nundo, wb_serialize(wb));
    for (int i = 0; i < nredo; i++) free(redo_st[i]);
    nredo = 0;
    touch();
}

static void restore(char *d) {
    Workbook *nw = wb_deserialize(d);
    free(d);
    wb_free(wb);
    wb = nw;
    calc_gen++;
    touch();
}

static void do_undo(int n) {
    for (int i = 0; i < n; i++) {
        if (!nundo) { setmsg(1, "Already at oldest change"); return; }
        stack_push(redo_st, &nredo, wb_serialize(wb));
        restore(undo_st[--nundo]);
    }
    setmsg(0, "%d change%s undone", n, n == 1 ? "" : "s");
}

static void do_redo(int n) {
    for (int i = 0; i < n; i++) {
        if (!nredo) { setmsg(1, "Already at newest change"); return; }
        stack_push(undo_st, &nundo, wb_serialize(wb));
        restore(redo_st[--nredo]);
    }
}

/* ---------- cells with formats ---------- */

static CCell ccell_get(Sheet *s, int r, int c) {
    CCell x = { NULL, NULL, {0, 0, 0, 0} };
    Cell *cl = cell_get(s, r, c);
    if (!cl) return x;
    if (cl->text) x.text = xstrdup(cl->text);
    if (cl->fmt) x.fmt = xstrdup(cl->fmt);
    x.st = cl->st;
    return x;
}

static void ccell_free(CCell *x) { free(x->text); free(x->fmt); x->text = x->fmt = NULL; }

/* write a copied cell; formulas shift by (dr, dc) */
static void ccell_put(Sheet *s, int r, int c, const CCell *x, int dr, int dc) {
    if (r < 0 || c < 0 || r >= VX_MAX_ROWS || c >= VX_MAX_COLS) return;
    char *t = x->text ? shift_formula(x->text, dr, dc) : NULL;
    cell_set(s, r, c, t);
    cell_set_fmt(s, r, c, x->fmt);
    cell_set_style(s, r, c, x->st);
    free(t);
}

/* copy cell (sr,sc) to (r,c) within a sheet */
static void copy_cell(Sheet *s, int sr, int sc, int r, int c) {
    CCell x = ccell_get(s, sr, sc);
    ccell_put(s, r, c, &x, r - sr, c - sc);
    ccell_free(&x);
}

/* ---------- selection & clipboard ---------- */

static void sel_bounds(int *r1, int *c1, int *r2, int *c2) {
    Sheet *s = cur();
    *r1 = vr < s->cr ? vr : s->cr;
    *r2 = vr < s->cr ? s->cr : vr;
    *c1 = vc < s->cc ? vc : s->cc;
    *c2 = vc < s->cc ? s->cc : vc;
    if (mode == M_VLINE) { *c1 = 0; *c2 = VX_MAX_COLS - 1; }
}

static void clamp_to_extent(int *r2, int *c2) {
    int mr, mc;
    sheet_extent(cur(), &mr, &mc);
    if (*c2 >= VX_MAX_COLS - 1) *c2 = mc < 0 ? 0 : mc;
    if (*r2 >= VX_MAX_ROWS - 1) *r2 = mr < 0 ? 0 : mr;
}

static void clip_free(void) {
    if (clip.cells) {
        for (long i = 0; i < (long)clip.h * clip.w; i++) ccell_free(&clip.cells[i]);
        free(clip.cells);
    }
    memset(&clip, 0, sizeof clip);
}

static int yank_rect(int r1, int c1, int r2, int c2, int kind) {
    Sheet *s = cur();
    long h = r2 - r1 + 1, w = c2 - c1 + 1;
    if (h <= 0 || w <= 0) return 0;
    if (h * w > 10000000L) { setmsg(1, "Selection too large to yank"); return 0; }
    clip_free();
    clip.kind = kind;
    clip.h = (int)h;
    clip.w = (int)w;
    clip.r0 = r1;
    clip.c0 = c1;
    clip.cells = xcalloc((size_t)(h * w), sizeof(CCell));
    for (int r = r1; r <= r2; r++) {
        if (r >= s->nrows) break;
        for (int c = c1; c <= c2 && c < s->rows[r].n; c++)
            clip.cells[(long)(r - r1) * w + (c - c1)] = ccell_get(s, r, c);
    }
    return 1;
}

static int rows_width(int r1, int r2) {
    int w = 0;
    for (int r = r1; r <= r2; r++) {
        int lc = row_last_col(cur(), r);
        if (lc + 1 > w) w = lc + 1;
    }
    return w ? w : 1;
}

static int sheet_height(void) {
    int mr, mc;
    sheet_extent(cur(), &mr, &mc);
    return mr + 1 > 0 ? mr + 1 : 1;
}

static void yank_rows(int r, int n) {
    if (yank_rect(r, 0, r + n - 1, rows_width(r, r + n - 1) - 1, CLIP_ROWS))
        setmsg(0, "%d row%s yanked", n, n == 1 ? "" : "s");
}

static void yank_cols(int c, int n) {
    if (yank_rect(0, c, sheet_height() - 1, c + n - 1, CLIP_COLS))
        setmsg(0, "%d column%s yanked", n, n == 1 ? "" : "s");
}

/* clears contents, keeps formats (like Excel's Delete key) */
static void clear_cells(int r1, int c1, int r2, int c2, int yank) {
    Sheet *s = cur();
    r2 = clampi(r2, 0, VX_MAX_ROWS - 1);
    c2 = clampi(c2, 0, VX_MAX_COLS - 1);
    if (yank && !yank_rect(r1, c1, r2, c2, CLIP_CELLS)) return;
    int mr, mc;
    sheet_extent(s, &mr, &mc);
    if (r2 > mr) r2 = mr;
    if (c2 > mc) c2 = mc;
    int pushed = 0;
    for (int r = r1; r <= r2; r++)
        for (int c = c1; c <= c2; c++)
            if (cell_text(s, r, c)) {
                if (!pushed) { undo_push(); pushed = 1; }
                cell_set(s, r, c, NULL);
            }
}

/* paste clipboard tiled into r1..r2 x c1..c2 (at least clipboard-sized) */
static void put_block(int r1, int c1, int r2, int c2) {
    Sheet *s = cur();
    if (r2 - r1 + 1 < clip.h) r2 = r1 + clip.h - 1;
    if (c2 - c1 + 1 < clip.w) c2 = c1 + clip.w - 1;
    for (int r = r1; r <= r2 && r < VX_MAX_ROWS; r++)
        for (int c = c1; c <= c2 && c < VX_MAX_COLS; c++) {
            int si = (r - r1) % clip.h, sj = (c - c1) % clip.w;
            ccell_put(s, r, c, &clip.cells[(long)si * clip.w + sj], r - (clip.r0 + si), c - (clip.c0 + sj));
        }
}

static void paste(int before) {
    Sheet *s = cur();
    if (!clip.kind) { setmsg(1, "Nothing to paste"); return; }
    undo_push();
    if (clip.kind == CLIP_ROWS) {
        int at = before ? s->cr : s->cr + 1;
        insert_rows(s, at, clip.h);
        put_block(at, 0, at, 0);
        s->cr = at;
    } else if (clip.kind == CLIP_COLS) {
        int at = before ? s->cc : s->cc + 1;
        insert_cols(s, at, clip.w);
        put_block(0, at, 0, at);
        s->cc = at;
    } else {
        put_block(s->cr, s->cc, s->cr, s->cc);
    }
}

static void paste_visual(void) {
    int r1, c1, r2, c2;
    if (!clip.kind) { setmsg(1, "Nothing to paste"); return; }
    sel_bounds(&r1, &c1, &r2, &c2);
    if (mode == M_VLINE) { c1 = 0; c2 = clip.w - 1; }
    if ((long)(r2 - r1 + 1) * (c2 - c1 + 1) > 5000000L) { setmsg(1, "Selection too large"); return; }
    undo_push();
    put_block(r1, c1, r2, c2);
    cur()->cr = r1;
    cur()->cc = c1;
}

/* ---------- fills ---------- */

/* Excel Ctrl-D / Ctrl-R: copy the first row/column of the range into the rest.
   A one-row (one-column) range copies from the row above (column left). */
static void fill_range(int r1, int c1, int r2, int c2, int down) {
    Sheet *s = cur();
    if (down && r1 == r2) { if (r1 == 0) return; r1--; }
    if (!down && c1 == c2) { if (c1 == 0) return; c1--; }
    if ((long)(r2 - r1 + 1) * (c2 - c1 + 1) > 5000000L) { setmsg(1, "Range too large"); return; }
    undo_push();
    for (int r = r1; r <= r2; r++)
        for (int c = c1; c <= c2; c++) {
            if (down && r == r1) continue;
            if (!down && c == c1) continue;
            copy_cell(s, down ? r1 : r, down ? c : c1, r, c);
        }
}

static const char *series_lists[][12] = {
    { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" },
    { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" },
    { "Januar", "Februar", "M\xc3\xa4rz", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober", "November", "Dezember" },
    { "Jan", "Feb", "M\xc3\xa4r", "Apr", "Mai", "Jun", "Jul", "Aug", "Sep", "Okt", "Nov", "Dez" },
    { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" },
    { "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" },
    { "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag", "Sonntag" },
    { "Mo", "Di", "Mi", "Do", "Fr", "Sa", "So" },
};
#define NLISTS ((int)(sizeof series_lists / sizeof series_lists[0]))

static int list_len(int l) { return series_lists[l][7] ? 12 : 7; }

static int list_find(int l, const char *s) {
    for (int i = 0; i < list_len(l); i++) if (!strcasecmp(series_lists[l][i], s)) return i;
    return -1;
}

/* split "Item 12" into prefix "Item " and number 12 (with digit count) */
static int split_trailing_int(const char *s, size_t *plen, long *num, int *digits) {
    size_t n = strlen(s), i = n;
    while (i > 0 && isdigit((unsigned char)s[i - 1])) i--;
    if (i == n || n - i > 15 || i == 0) return 0;
    *plen = i;
    *num = strtol(s + i, NULL, 10);
    *digits = (int)(n - i);
    return 1;
}

/* fill one line of cells (cells[k] for k < n) from its leading seeds */
static int series_line(Sheet *s, int n, const int *rr, const int *cc) {
    int k = 0;
    while (k < n && cell_text(s, rr[k], cc[k])) k++;
    if (k == 0 || k == n) return 0;
    const char *seed[64];
    int ks = k < 64 ? k : 64;
    int allnum = 1, alldate = 1, allpref = 1, anyf = 0, list = -1;
    double nums[64];
    const char *dstyle = NULL;
    size_t plen0 = 0;
    long ints[64];
    int digits = 0;
    for (int i = 0; i < ks; i++) {
        seed[i] = cell_text(s, rr[i], cc[i]);
        double d;
        const char *st;
        if (is_formula(seed[i])) anyf = 1;
        if (!(parse_number(seed[i], &d) && !strchr(seed[i], '%'))) allnum = 0; else nums[i] = d;
        if (parse_date_literal(seed[i], &d, &st) && (!dstyle || !strcmp(st, dstyle))) { dstyle = st; if (!allnum) nums[i] = d; }
        else alldate = 0;
        size_t pl;
        int dg;
        if (split_trailing_int(seed[i], &pl, &ints[i], &dg) && (i == 0 || (pl == plen0 && !strncmp(seed[i], seed[0], pl)))) {
            if (i == 0) { plen0 = pl; digits = dg; }
        } else allpref = 0;
    }
    if (anyf) { allnum = alldate = allpref = 0; }
    if (!allnum && !alldate && !allpref && !anyf) {
        for (int l = 0; l < NLISTS && list < 0; l++) {
            int ok = 1;
            for (int i = 0; i < ks && ok; i++) if (list_find(l, seed[i]) < 0) ok = 0;
            if (ok) list = l;
        }
    }
    for (int i = k; i < n; i++) {
        char buf[256];
        const char *text = NULL;
        int src = (i - k) % ks;           /* seed whose format is reused */
        if (allnum || alldate) {
            double step = ks > 1 ? (nums[ks - 1] - nums[0]) / (ks - 1) : 1;
            double v = nums[0] + step * i;
            if (allnum) snprintf(buf, sizeof buf, "%.15g", v);
            else {
                const char *strf = !strcmp(dstyle, "date") ? "%Y-%m-%d" : !strcmp(dstyle, "datetime") ? "%Y-%m-%d %H:%M" : dstyle + 5;
                format_date(v, strf, buf, sizeof buf);
            }
            text = buf;
        } else if (allpref) {
            long step = ks > 1 ? (ints[ks - 1] - ints[0]) / (ks - 1) : 1;
            if (step == 0) step = 1;
            snprintf(buf, sizeof buf, "%.*s%0*ld", (int)plen0, seed[0], digits, ints[0] + step * i);
            text = buf;
        } else if (list >= 0) {
            int len = list_len(list), i0 = list_find(list, seed[0]);
            int step = ks > 1 ? ((list_find(list, seed[ks - 1]) - i0) % len + len) % len / (ks - 1) : 1;
            if (step == 0) step = 1;
            const char *w = series_lists[list][((i0 + step * i) % len + len) % len];
            snprintf(buf, sizeof buf, "%s", w);
            int up = 1, low = 1;
            for (const char *p = seed[0]; *p; p++) {
                if (islower((unsigned char)*p)) up = 0;
                if (isupper((unsigned char)*p)) low = 0;
            }
            for (char *p = buf; *p; p++) {
                if (up && strlen(seed[0]) > 1) *p = (char)toupper((unsigned char)*p);
                else if (low) *p = (char)tolower((unsigned char)*p);
            }
            text = buf;
        }
        if (text) {
            CCell x = ccell_get(s, rr[src], cc[src]);
            free(x.text);
            x.text = xstrdup(text);
            ccell_put(s, rr[i], cc[i], &x, 0, 0);
            ccell_free(&x);
        } else {
            copy_cell(s, rr[src], cc[src], rr[i], cc[i]);   /* repeat seeds, shifting formulas */
        }
    }
    return 1;
}

static void fill_series(int r1, int c1, int r2, int c2) {
    Sheet *s = cur();
    int down = r2 > r1;
    int n = down ? r2 - r1 + 1 : c2 - c1 + 1;
    if (n < 2) { setmsg(1, "Select the seed cells and the cells to fill"); return; }
    if (n > 1000000) { setmsg(1, "Range too large"); return; }
    int *rr = xmalloc((size_t)n * sizeof(int)), *cc = xmalloc((size_t)n * sizeof(int));
    int filled = 0;
    undo_push();
    for (int line = down ? c1 : r1; line <= (down ? c2 : r2); line++) {
        for (int i = 0; i < n; i++) { rr[i] = down ? r1 + i : line; cc[i] = down ? line : c1 + i; }
        filled += series_line(s, n, rr, cc);
    }
    free(rr);
    free(cc);
    if (!filled) setmsg(1, "Nothing to fill: put seed values in the first cells of the selection");
}

/* ---------- structural commands ---------- */

static void cmd_insert_rows(int at, int n) { undo_push(); insert_rows(cur(), at, n); }
static void cmd_insert_cols(int at, int n) { undo_push(); insert_cols(cur(), at, n); }

static void cmd_delete_rows(int at, int n) {
    yank_rows(at, n);
    undo_push();
    delete_rows(cur(), at, n);
    setmsg(0, "%d row%s deleted", n, n == 1 ? "" : "s");
}

static void cmd_delete_cols(int at, int n) {
    yank_cols(at, n);
    undo_push();
    delete_cols(cur(), at, n);
    setmsg(0, "%d column%s deleted", n, n == 1 ? "" : "s");
}

static void change_width(int c1, int c2, int delta, int absolute) {
    Sheet *s = cur();
    undo_push();
    for (int c = c1; c <= c2; c++) set_col_width(s, c, absolute ? delta : col_width(s, c) + delta);
}

static void increment(int n) {
    Sheet *s = cur();
    const char *t = cell_text(s, s->cr, s->cc);
    double d;
    const char *st;
    char buf[64];
    if (!t || is_formula(t) || strchr(t, '%')) return;
    if (parse_number(t, &d)) snprintf(buf, sizeof buf, "%.15g", d + n);
    else if (parse_date_literal(t, &d, &st) && strcmp(st, "datetime"))
        format_date(d + n, !strcmp(st, "date") ? "%Y-%m-%d" : st + 5, buf, sizeof buf);
    else return;
    undo_push();
    cell_set(s, s->cr, s->cc, buf);
}

/* ---------- motions ---------- */

static int filled(Sheet *s, int r, int c) { return cell_text(s, r, c) != NULL; }

/* Excel's Ctrl+Arrow: jump to the edge of the current data block */
static void jump_edge(int dr, int dc) {
    Sheet *s = cur();
    int mr, mc;
    sheet_extent(s, &mr, &mc);
    int limr = mr > s->cr ? mr : s->cr, limc = mc > s->cc ? mc : s->cc;
    int r = s->cr, c = s->cc;
#define INB(rr, cc) ((rr) >= 0 && (cc) >= 0 && (rr) <= limr && (cc) <= limc)
    if (!INB(r + dr, c + dc)) return;
    if (filled(s, r, c) && filled(s, r + dr, c + dc)) {
        while (INB(r + dr, c + dc) && filled(s, r + dr, c + dc)) { r += dr; c += dc; }
    } else {
        r += dr; c += dc;
        while (INB(r + dr, c + dc) && !filled(s, r, c)) { r += dr; c += dc; }
    }
#undef INB
    s->cr = r;
    s->cc = c;
}

static int eff_frow(Sheet *s) { return s->frow > 0 && s->frow < grid_h - 1 ? s->frow : 0; }

static void scroll_rows(int n) {
    Sheet *s = cur();
    int fr = eff_frow(s), avail = grid_h - fr;
    s->top += n;
    if (s->top < fr) s->top = fr;
    if (s->top > VX_MAX_ROWS - 1) s->top = VX_MAX_ROWS - 1;
    if (s->cr >= fr) {
        if (s->cr < s->top) s->cr = s->top;
        if (s->cr >= s->top + avail) s->cr = s->top + avail - 1;
    }
}

static int motion_key(int k, int n, int hadcount) {
    Sheet *s = cur();
    int mr, mc, lc, fr = eff_frow(s);
    switch (k) {
    case 'h': case FN(KEY_LEFT): case FN(KEY_BACKSPACE): case 127: case FN(KEY_BTAB): s->cc -= n; break;
    case 'l': case FN(KEY_RIGHT): case ' ': case '\t': s->cc += n; break;
    case 'j': case FN(KEY_DOWN): s->cr += n; break;
    case 'k': case FN(KEY_UP): s->cr -= n; break;
    case 'w': for (int i = 0; i < n; i++) jump_edge(0, 1); break;
    case 'b': for (int i = 0; i < n; i++) jump_edge(0, -1); break;
    case '}': for (int i = 0; i < n; i++) jump_edge(1, 0); break;
    case '{': for (int i = 0; i < n; i++) jump_edge(-1, 0); break;
    case 'G':
        if (hadcount) s->cr = n - 1;
        else { sheet_extent(s, &mr, &mc); s->cr = mr < 0 ? 0 : mr; }
        break;
    case '0': case FN(KEY_HOME): s->cc = 0; break;
    case '^': {
        Row *row = s->cr < s->nrows ? &s->rows[s->cr] : NULL;
        s->cc = 0;
        if (row) for (int c = 0; c < row->n; c++) if (row->c[c].text) { s->cc = c; break; }
        break;
    }
    case '$': case FN(KEY_END): lc = row_last_col(s, s->cr); s->cc = lc < 0 ? 0 : lc; break;
    case 'H': s->cr = (fr ? 0 : s->top) + (hadcount ? n - 1 : 0); break;
    case 'M': s->cr = s->top + (grid_h - fr) / 2; break;
    case 'L': s->cr = s->top + grid_h - fr - 1 - (hadcount ? n - 1 : 0); break;
    case CTRL('d'): s->cr += grid_h / 2; s->top += grid_h / 2; break;
    case CTRL('u'): s->cr -= grid_h / 2; s->top -= grid_h / 2; break;
    case CTRL('f'): case FN(KEY_NPAGE): s->cr += grid_h * n; s->top += grid_h * n; break;
    case CTRL('b'): case FN(KEY_PPAGE): s->cr -= grid_h * n; s->top -= grid_h * n; break;
    case CTRL('e'): scroll_rows(n); break;
    case CTRL('y'): scroll_rows(-n); break;
    default: return 0;
    }
    clamp_cursor(s);
    if (s->top > s->cr && s->cr >= fr) s->top = s->cr;
    return 1;
}

/* ---------- search ---------- */

static int cell_matches(Sheet *s, int r, int c, const char *pat) {
    const char *t = cell_text(s, r, c);
    if (!t) return 0;
    if (strcasestr(t, pat)) return 1;
    char buf[512];
    format_plain(eval_cell(s, r, c), buf, sizeof buf);
    return strcasestr(buf, pat) != NULL;
}

static void do_search(int back) {
    Sheet *s = cur();
    if (!last_search[0]) { setmsg(1, "No previous search pattern"); return; }
    int mr, mc;
    sheet_extent(s, &mr, &mc);
    if (mr >= 0) {
        long W = mc + 1, total = W * (mr + 1);
        long start = (long)(s->cr < mr ? s->cr : mr) * W + (s->cc < mc ? s->cc : mc);
        for (long i = 1; i <= total; i++) {
            long idx = back ? ((start - i) % total + total) % total : (start + i) % total;
            int r = (int)(idx / W), c = (int)(idx % W);
            if (cell_matches(s, r, c, last_search)) {
                int wrapped = back ? idx >= start : idx <= start;
                s->cr = r;
                s->cc = c;
                if (wrapped) setmsg(0, back ? "search hit TOP, continuing at BOTTOM" : "search hit BOTTOM, continuing at TOP");
                else setmsg(0, "%c%s", back ? '?' : '/', last_search);
                return;
            }
        }
    }
    setmsg(1, "Pattern not found: %s", last_search);
}

/* ---------- swap file ---------- */

static void make_swap_path(void) {
    if (filename[0]) {
        const char *slash = strrchr(filename, '/');
        if (slash) snprintf(swap_path, sizeof swap_path, "%.*s/.%s.swp", (int)(slash - filename), filename, slash + 1);
        else snprintf(swap_path, sizeof swap_path, ".%s.swp", filename);
    } else {
        const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
        char dir[4096];
        if (xdg && *xdg) snprintf(dir, sizeof dir, "%s", xdg);
        else snprintf(dir, sizeof dir, "%s/.cache", home ? home : "/tmp");
        mkdir(dir, 0700);
        size_t l = strlen(dir);
        snprintf(dir + l, sizeof dir - l, "/vimxel");
        mkdir(dir, 0700);
        snprintf(swap_path, sizeof swap_path, "%s/noname.swp", dir);
    }
}

static void swap_remove(void) {
    if (swap_path[0]) unlink(swap_path);
}

static void swap_write(void) {
    swap_tick = change_tick;
    if (!opt_swap) return;
    if (!modified) { swap_remove(); return; }
    char *d = wb_serialize(wb);
    char tmp[4300];
    snprintf(tmp, sizeof tmp, "%s.tmp", swap_path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        chmod(tmp, 0600);
        int ok = fwrite(d, 1, strlen(d), f) == strlen(d);
        if (fclose(f) != 0) ok = 0;
        if (ok) rename(tmp, swap_path); else unlink(tmp);
    }
    free(d);
}

static void set_filename(const char *path) {
    swap_remove();
    snprintf(filename, sizeof filename, "%s", path);
    make_swap_path();
    if (modified) swap_write();
}

/* returns 0 to continue, -1 to quit */
static int swap_prompt(void) {
    struct stat st;
    if (!opt_swap || stat(swap_path, &st) != 0) return 0;
    char when[64];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
    const char *lines[] = {
        "Found a swap file:", swap_path, when,
        "vimxel may have crashed, or another instance is editing this file.",
        "",
        "[R]ecover   [D]elete swap file   [E]dit anyway   [Q]uit",
    };
    for (;;) {
        erase();
        for (int i = 0; i < 6; i++) {
            if (i == 0 || i == 5) attrset(A_BOLD); else attrset(A_NORMAL);
            put_clipped(LINES / 2 - 3 + i, 2, lines[i], COLS - 4);
        }
        attrset(A_NORMAL);
        refresh();
        wint_t ch;
        if (get_wch(&ch) == ERR) continue;
        int k = tolower((int)ch);
        if (k == 'r') {
            char err[512];
            char *d = read_file(swap_path, NULL, err, sizeof err);
            if (!d) { setmsg(1, "%s", err); return 0; }
            Workbook *nw = wb_deserialize(d);
            free(d);
            wb_free(wb);
            wb = nw;
            calc_gen++;
            touch();
            setmsg(0, "Recovered from swap file. Check the data, then :w (the swap file is removed on exit)");
            return 0;
        }
        if (k == 'd') { swap_remove(); return 0; }
        if (k == 'e') return 0;
        if (k == 'q' || k == ESC) { keep_swap = 1; return -1; }
    }
}

/* ---------- files ---------- */

/* like vim: writing to another file only renames the buffer if it had no name */
static int do_write_as(const char *path, int saveas) {
    const char *target = path && *path ? path : (filename[0] ? filename : NULL);
    if (!target) { setmsg(1, "No file name (use :w file.vxl)"); return 0; }
    char err[512], tgt[4096];
    snprintf(tgt, sizeof tgt, "%s", target);
    if (!wb_save(wb, tgt, err, sizeof err)) { setmsg(1, "%s", err); return 0; }
    int csv = is_csv_path(tgt);
    int is_own = !filename[0] || saveas || !strcmp(tgt, filename);
    if (is_own) {
        if (strcmp(tgt, filename)) set_filename(tgt);
        if (!csv || wb->n == 1) { modified = 0; swap_write(); }
    }
    last_autosave = time(NULL);
    setmsg(0, "\"%s\" written%s", tgt, csv ? " (CSV: values of current tab only)" : "");
    return 1;
}

static int do_write(const char *path) { return do_write_as(path, 0); }

static void do_open(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT) { setmsg(1, "%s: %s", path, strerror(errno)); return; }
        wb_free(wb);
        wb = wb_new();
        wb_add_sheet(wb, "Sheet1", -1);
        setmsg(0, "\"%s\" [New]", path);
    } else {
        char err[512];
        Workbook *nw = wb_load(path, err, sizeof err);
        if (!nw) { setmsg(1, "%s", err); return; }
        wb_free(wb);
        wb = nw;
        setmsg(0, "\"%s\" %d tab%s", path, wb->n, wb->n == 1 ? "" : "s");
    }
    modified = 0;
    set_filename(path);
    undo_clear();
    calc_gen++;
    if (swap_prompt() < 0) quit = 1;
}

/* ---------- sort / substitute ---------- */

typedef struct { int idx; Value v; } SortItem;
static int sort_desc;

static int sort_cmp(const void *pa, const void *pb) {
    const SortItem *a = pa, *b = pb;
    int ea = a->v.type == V_EMPTY, eb = b->v.type == V_EMPTY;
    if (ea != eb) return ea - eb;                 /* blanks always last */
    int c = value_cmp(&a->v, &b->v);
    if (sort_desc) c = -c;
    return c ? c : a->idx - b->idx;
}

static void cmd_range(int *r1, int *c1, int *r2, int *c2) {
    int mr, mc;
    sheet_extent(cur(), &mr, &mc);
    if (cmd_sel) { *r1 = cmd_r1; *c1 = cmd_c1; *r2 = cmd_r2; *c2 = cmd_c2; }
    else { *r1 = 0; *c1 = 0; *r2 = mr; *c2 = mc; }
    if (*r2 > mr) *r2 = mr;
    if (*c2 > mc) *c2 = mc;
}

/* range for formatting commands: selection or the cursor cell */
static int target_range(int *r1, int *c1, int *r2, int *c2) {
    Sheet *s = cur();
    if (cmd_sel) {
        *r1 = cmd_r1; *c1 = cmd_c1; *r2 = cmd_r2; *c2 = cmd_c2;
        clamp_to_extent(r2, c2);
    } else { *r1 = *r2 = s->cr; *c1 = *c2 = s->cc; }
    if ((long)(*r2 - *r1 + 1) * (*c2 - *c1 + 1) > 2000000L) { setmsg(1, "Range too large"); return 0; }
    return 1;
}

static void do_sort(int desc) {
    Sheet *s = cur();
    int r1, c1, r2, c2;
    cmd_range(&r1, &c1, &r2, &c2);
    if (r2 <= r1 || c2 < c1) { setmsg(1, "Nothing to sort"); return; }
    int key = s->cc;
    if (key < c1 || key > c2) { setmsg(1, "Cursor column is outside the sort range"); return; }
    int h = r2 - r1 + 1, w = c2 - c1 + 1;
    SortItem *it = xcalloc(h, sizeof *it);
    for (int i = 0; i < h; i++) { it[i].idx = i; it[i].v = val_copy(eval_cell(s, r1 + i, key)); }
    sort_desc = desc;
    qsort(it, h, sizeof *it, sort_cmp);
    CCell *nc = xcalloc((size_t)h * w, sizeof(CCell));
    for (int i = 0; i < h; i++)
        for (int j = 0; j < w; j++) nc[(long)i * w + j] = ccell_get(s, r1 + it[i].idx, c1 + j);
    undo_push();
    for (int i = 0; i < h; i++)
        for (int j = 0; j < w; j++) {
            ccell_put(s, r1 + i, c1 + j, &nc[(long)i * w + j], i - it[i].idx, 0);
            ccell_free(&nc[(long)i * w + j]);
        }
    for (int i = 0; i < h; i++) val_free(&it[i].v);
    free(it);
    free(nc);
    char cn[8];
    col_name(key, cn);
    setmsg(0, "Sorted %d rows by column %s%s", h, cn, desc ? " (descending)" : "");
}

static void do_substitute(const char *spec) {
    char d = spec[0];
    const char *a = spec + 1, *b = strchr(a, d);
    if (!b || b == a) { setmsg(1, "Usage: :s/old/new/"); return; }
    char *old = strndup(a, b - a);
    const char *c = b + 1, *e = strchr(c, d);
    char *nw = e ? strndup(c, e - c) : xstrdup(c);
    Sheet *s = cur();
    int r1, c1, r2, c2, cells = 0, subs = 0;
    size_t ol = strlen(old);
    cmd_range(&r1, &c1, &r2, &c2);
    for (int r = r1; r <= r2; r++)
        for (int cc = c1; cc <= c2; cc++) {
            const char *t = cell_text(s, r, cc);
            if (!t || !strstr(t, old)) continue;
            Buf out = {0};
            const char *p = t, *q;
            while ((q = strstr(p, old))) { buf_putn(&out, p, q - p); buf_puts(&out, nw); p = q + ol; subs++; }
            buf_puts(&out, p);
            char *res = buf_take(&out);
            if (!cells) undo_push();
            cell_set(s, r, cc, res);
            free(res);
            cells++;
        }
    if (cells) setmsg(0, "%d substitution%s in %d cell%s", subs, subs == 1 ? "" : "s", cells, cells == 1 ? "" : "s");
    else setmsg(1, "Pattern not found: %s", old);
    free(old);
    free(nw);
}

/* ---------- formats & styles ---------- */

static const char *color_names[] = { "default", "black", "red", "green", "yellow", "blue", "magenta", "cyan", "white", NULL };

static int parse_color(const char *s) {
    for (int i = 0; color_names[i]; i++) if (!strcasecmp(s, color_names[i])) return i;
    if (!strcasecmp(s, "none")) return 0;
    return -1;
}

/* like Excel: a column still at the default width grows to fit a formatted number or date */
static int fit_need(Sheet *s, int r, int c) {
    Cell *x = cell_get(s, r, c);
    if (!x || !x->text) return 0;
    const char *f = cell_fmt(x);
    const Value *v = eval_cell(s, r, c);
    if (!f || v->type != V_NUM) return 0;
    char buf[256];
    int al;
    format_value(v, f, 200, buf, sizeof buf, &al);
    return u8_width(buf, strlen(buf)) + 1;
}

static int width_is_default(Sheet *s, int c) { return !(c < s->ncolw && s->colw[c] > 0); }

static void autofit(Sheet *s, int r, int c) {
    int need = fit_need(s, r, c);
    if (width_is_default(s, c) && need > col_width(s, c) && need <= 40) set_col_width(s, c, need);
}

static void do_fmt(const char *arg) {
    Sheet *s = cur();
    int r1, c1, r2, c2;
    if (!*arg) {
        Cell *x = cell_get(s, s->cr, s->cc);
        const char *f = x ? cell_fmt(x) : NULL;
        setmsg(0, "format: %s%s", f ? f : "general", x && !x->fmt && f ? " (automatic)" : "");
        return;
    }
    if (!fmt_valid(arg)) { setmsg(1, "Bad format \"%s\" (try 0.00  #,##0  0%%  \xe2\x82\xac  $  date  date:%%d.%%m.%%Y  general)", arg); return; }
    if (!target_range(&r1, &c1, &r2, &c2)) return;
    const char *f = fmt_normalize(arg);
    undo_push();
    for (int r = r1; r <= r2; r++)
        for (int c = c1; c <= c2; c++) cell_set_fmt(s, r, c, f);
    for (int c = c1; c <= c2; c++) {
        if (!width_is_default(s, c)) continue;
        int need = 0;
        for (int r = r1; r <= r2 && r < s->nrows; r++) { int n = fit_need(s, r, c); if (n > need) need = n; }
        if (need > col_width(s, c) && need <= 40) set_col_width(s, c, need);
    }
}

static void do_hl(char *arg) {
    Sheet *s = cur();
    int r1, c1, r2, c2;
    if (!*arg) {
        Cell *x = cell_get(s, s->cr, s->cc);
        CellStyle st = x ? x->st : (CellStyle){0, 0, 0, 0};
        setmsg(0, "style: fg=%s bg=%s neg=%s%s%s%s", color_names[st.fg], color_names[st.bg], color_names[st.neg],
               st.attr & ST_BOLD ? " bold" : "", st.attr & ST_ITALIC ? " italic" : "", st.attr & ST_UNDERLINE ? " underline" : "");
        return;
    }
    /* parse into a set of changes first, so a typo changes nothing */
    int set_fg = -1, set_bg = -1, set_neg = -1, add = 0, del = 0, reset = 0;
    for (char *tok = strtok(arg, " \t"); tok; tok = strtok(NULL, " \t")) {
        int col;
        char *eq = strchr(tok, '=');
        if (!strcasecmp(tok, "none") || !strcasecmp(tok, "clear") || !strcasecmp(tok, "reset")) reset = 1;
        else if (!strcasecmp(tok, "bold")) add |= ST_BOLD;
        else if (!strcasecmp(tok, "italic")) add |= ST_ITALIC;
        else if (!strcasecmp(tok, "underline") || !strcasecmp(tok, "ul")) add |= ST_UNDERLINE;
        else if (!strcasecmp(tok, "nobold")) del |= ST_BOLD;
        else if (!strcasecmp(tok, "noitalic")) del |= ST_ITALIC;
        else if (!strcasecmp(tok, "nounderline") || !strcasecmp(tok, "noul")) del |= ST_UNDERLINE;
        else if (!strcasecmp(tok, "neg")) set_neg = 2;
        else if (eq && (col = parse_color(eq + 1)) >= 0 && (!strncasecmp(tok, "fg=", 3) || !strncasecmp(tok, "bg=", 3) || !strncasecmp(tok, "neg=", 4))) {
            if (tok[0] == 'f' || tok[0] == 'F') set_fg = col;
            else if (tok[0] == 'b' || tok[0] == 'B') set_bg = col;
            else set_neg = col;
        } else if ((col = parse_color(tok)) >= 0) set_fg = col;
        else { setmsg(1, "Unknown style \"%s\" (bold italic underline RED bg=COLOR neg=COLOR none)", tok); return; }
    }
    if (!target_range(&r1, &c1, &r2, &c2)) return;
    undo_push();
    for (int r = r1; r <= r2; r++)
        for (int c = c1; c <= c2; c++) {
            Cell *x = cell_get(s, r, c);
            CellStyle st = x && !reset ? x->st : (CellStyle){0, 0, 0, 0};
            st.attr = (unsigned char)((st.attr | add) & ~del);
            if (set_fg >= 0) st.fg = (unsigned char)set_fg;
            if (set_bg >= 0) st.bg = (unsigned char)set_bg;
            if (set_neg >= 0) st.neg = (unsigned char)set_neg;
            cell_set_style(s, r, c, st);
        }
}

static void do_freeze(const char *arg) {
    Sheet *s = cur();
    int fr, fc;
    if (sscanf(arg, "%d %d", &fr, &fc) == 2) ;
    else if (sscanf(arg, "%d", &fr) == 1) fc = 0;
    else { fr = s->cr; fc = s->cc; }
    fr = clampi(fr, 0, 1000);
    fc = clampi(fc, 0, 1000);
    undo_push();
    s->frow = fr;
    s->fcol = fc;
    if (s->top < fr) s->top = fr;
    if (s->left < fc) s->left = fc;
    if (!fr && !fc) setmsg(0, "Panes unfrozen");
    else setmsg(0, "Frozen: %d row%s, %d column%s", fr, fr == 1 ? "" : "s", fc, fc == 1 ? "" : "s");
}

/* ---------- options, colors, mappings ---------- */

static void apply_mouse(void) {
    if (opt_mouse) {
        mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
        mouseinterval(0);
        printf("\033[?1002h");
    } else {
        mousemask(0, NULL);
        printf("\033[?1002l");
    }
    fflush(stdout);
}

static void do_set(char *arg) {
    if (!*arg) {
        setmsg(0, "colwidth=%d autosave=%d %sswap %smouse %snegred", default_colw, opt_autosave,
               opt_swap ? "" : "no", opt_mouse ? "" : "no", opt_negred ? "" : "no");
        return;
    }
    for (char *tok = strtok(arg, " \t"); tok; tok = strtok(NULL, " \t")) {
        char *eq = strchr(tok, '=');
        int val = eq ? atoi(eq + 1) : 0;
        if (eq) *eq = 0;
        if (!strcmp(tok, "colwidth") || !strcmp(tok, "cw")) {
            if (!eq || val < 1 || val > 200) { setmsg(1, "Usage: :set colwidth=N"); return; }
            default_colw = val;
        } else if (!strcmp(tok, "autosave") || !strcmp(tok, "as")) {
            if (!eq || val < 0) { setmsg(1, "Usage: :set autosave=SECONDS (0 = off)"); return; }
            opt_autosave = val;
        } else if (!strcmp(tok, "swap")) opt_swap = 1;
        else if (!strcmp(tok, "noswap")) { opt_swap = 0; swap_remove(); }
        else if (!strcmp(tok, "mouse")) { opt_mouse = 1; apply_mouse(); }
        else if (!strcmp(tok, "nomouse")) { opt_mouse = 0; apply_mouse(); }
        else if (!strcmp(tok, "negred")) opt_negred = 1;
        else if (!strcmp(tok, "nonegred")) opt_negred = 0;
        else { setmsg(1, "Unknown option: %s", tok); return; }
    }
}

static const char *group_names[P_NGROUPS] = {
    NULL, "header", "headercur", "cursor", "selection", "error", "tab", "normal", "insert", "visual", "info", "pick",
};

static void init_group_pairs(void) {
    if (!colors) return;
    for (int i = 1; i < P_NGROUPS; i++) init_pair((short)i, grp_fg[i], grp_bg[i]);
}

static int curses_color(const char *s, short *out) {
    char *end;
    long v = strtol(s, &end, 10);
    if (!*end && end != s && v >= -1 && v < 256) { *out = (short)v; return 1; }
    int c = parse_color(s);
    if (c < 0) return 0;
    *out = (short)(c == 0 ? -1 : c - 1);
    return 1;
}

static void do_color(char *arg) {
    char *g = strtok(arg, " \t"), *f = strtok(NULL, " \t"), *b = strtok(NULL, " \t");
    int gi = -1;
    for (int i = 1; g && i < P_NGROUPS; i++) if (!strcasecmp(g, group_names[i])) gi = i;
    short fg, bg = -1;
    if (gi < 0 || !f || !curses_color(f, &fg) || (b && !curses_color(b, &bg))) {
        setmsg(1, "Usage: :color GROUP FG [BG]  (groups: header headercur cursor selection error tab normal insert visual info pick)");
        return;
    }
    grp_fg[gi] = fg;
    grp_bg[gi] = b ? bg : grp_bg[gi];
    init_group_pairs();
}

static int named_key(const char *nm) {
    static const struct { const char *n; int k; } names[] = {
        {"CR", '\r'}, {"Enter", '\r'}, {"Return", '\r'}, {"Esc", ESC}, {"Tab", '\t'}, {"Space", ' '},
        {"BS", 127}, {"lt", '<'}, {"Bar", '|'}, {"Bslash", '\\'}, {"Del", FN(KEY_DC)},
        {"Up", FN(KEY_UP)}, {"Down", FN(KEY_DOWN)}, {"Left", FN(KEY_LEFT)}, {"Right", FN(KEY_RIGHT)},
        {"Home", FN(KEY_HOME)}, {"End", FN(KEY_END)}, {"PageUp", FN(KEY_PPAGE)}, {"PageDown", FN(KEY_NPAGE)},
        {NULL, 0},
    };
    for (int i = 0; names[i].n; i++) if (!strcasecmp(nm, names[i].n)) return names[i].k;
    if ((nm[0] == 'C' || nm[0] == 'c') && nm[1] == '-' && nm[2] && !nm[3]) return CTRL(tolower((unsigned char)nm[2]));
    if ((nm[0] == 'F' || nm[0] == 'f') && isdigit((unsigned char)nm[1])) {
        int f = atoi(nm + 1);
        if (f >= 1 && f <= 12) return FN(KEY_F(f));
    }
    return -1;
}

static int parse_keys(const char *s, int *out, int max) {
    int n = 0;
    while (*s && n < max) {
        if (*s == '<') {
            const char *e = strchr(s, '>');
            if (e && e - s - 1 < 32) {
                char nm[32];
                memcpy(nm, s + 1, e - s - 1);
                nm[e - s - 1] = 0;
                int k = named_key(nm);
                if (k >= 0) { out[n++] = k; s = e + 1; continue; }
            }
        }
        wchar_t wc;
        mbstate_t st;
        memset(&st, 0, sizeof st);
        size_t k = mbrtowc(&wc, s, MB_CUR_MAX, &st);
        if (k == 0 || k == (size_t)-1 || k == (size_t)-2) { out[n++] = (unsigned char)*s++; }
        else { out[n++] = (int)wc; s += k; }
    }
    return n;
}

static void do_map(char *arg, int unmap) {
    while (isspace((unsigned char)*arg)) arg++;
    if (!*arg) { setmsg(0, "%d mapping%s defined", nmaps, nmaps == 1 ? "" : "s"); return; }
    char *rhs = arg;
    while (*rhs && !isspace((unsigned char)*rhs)) rhs++;
    if (*rhs) { *rhs++ = 0; while (isspace((unsigned char)*rhs)) rhs++; }
    int lhs[4];
    if (parse_keys(arg, lhs, 4) != 1) { setmsg(1, "Mappings take a single key, e.g. :map Q :wq<CR>  or  :map <C-s> :w<CR>"); return; }
    for (int i = 0; i < nmaps; i++)
        if (maps[i].lhs == lhs[0]) {
            free(maps[i].rhs);
            maps[i] = maps[--nmaps];
            break;
        }
    if (unmap) return;
    if (!*rhs) { setmsg(1, "Usage: :map KEY KEYS"); return; }
    if (nmaps == MAX_MAPS) { setmsg(1, "Too many mappings"); return; }
    int tmp[512];
    int n = parse_keys(rhs, tmp, 512);
    maps[nmaps].lhs = lhs[0];
    maps[nmaps].rhs = xmalloc((size_t)n * sizeof(int));
    memcpy(maps[nmaps].rhs, tmp, (size_t)n * sizeof(int));
    maps[nmaps].n = n;
    nmaps++;
}

static void queue_front(const int *keys, int n) {
    if (kq_len + n > (int)(sizeof kq / sizeof kq[0])) return;
    memmove(kq + n, kq, (size_t)kq_len * sizeof(int));
    memcpy(kq, keys, (size_t)n * sizeof(int));
    kq_len += n;
}

/* ---------- help ---------- */

static const char *help_lines[] = {
    "vimxel - a vim-flavoured terminal spreadsheet          (j/k scroll, q closes)",
    "",
    "MOVE    h j k l / arrows    w b { }  jump to edge of data   gg G  5G  first/last/row 5",
    "        0 ^ $  row start / first / last   H M L   ^d ^u ^f ^b ^e ^y   zz zt zb",
    "EDIT    i a Enter  edit cell     s cc  replace     =  start a formula",
    "        in edit:  Esc commit   Enter commit+down   Tab commit+right   ^C cancel",
    "        in a formula after = + ( , etc: arrows pick a cell, Shift+arrows a range",
    "        x dd  clear cell(s)      u ^r  undo/redo    ^a ^x  increment/decrement",
    "ROWS    o O  insert below/above  dr  delete         yr  yank      (counts work: 3dr)",
    "COLS    A I  insert right/left   dc  delete         yc  yank      < >  width",
    "COPY    yy  yank cell     p P  paste (relative refs shift, $A$1 stays)",
    "FILL    gd  copy from cell above     gr  copy from cell left",
    "VISUAL  v V ^v  select    y  yank   d  clear   p  paste/fill   o  other corner",
    "        ^d  fill down     ^r  fill right    S  series (1,2.. Jan.. Mon.. Item 1.. dates)",
    "TABS    gt gT  next/prev  3gt  tab 3   :tabnew [name]  :tabclose  :tabname x  :tabmove N",
    "SEARCH  /text ?text  n N             :s/old/new/   replace in sheet/selection",
    "FILES   :w [file]  :saveas f  :e file  :q  :q!  :wq  ZZ ZQ    .vxl .ods .xlsx .csv .tsv",
    "OTHER   :B12  :Sheet2!A1  goto    :width N    :sort  :sort!  (by cursor column)",
    "        :freeze (rows above / cols left of cursor)  :freeze 1  :unfreeze",
    "",
    "FORMAT  :fmt 0.00   :fmt #,##0   :fmt 0%   :fmt \xe2\x82\xac   :fmt $   :fmt date   :fmt general",
    "        :fmt date:%d.%m.%Y   :fmt time   :fmt datetime   :fmt 0.0 kg",
    "STYLE   :hl bold   :hl red   :hl bg=blue   :hl italic underline   :hl neg=red   :hl none",
    "        (formats and styles apply to the cursor cell or the visual selection)",
    "",
    "FORMULA =A1+B2*2   =SUM(A1:A10)   =Sheet2!B3   ='My Tab'!C1   =A1&\" text\"   $A$1",
    "        SUM AVERAGE MIN MAX COUNT COUNTA PRODUCT MEDIAN  ROUND ROUNDUP ROUNDDOWN",
    "        ABS INT SQRT MOD POWER EXP LN LOG10 SIGN PI   IF IFERROR AND OR NOT",
    "        SUMIF COUNTIF AVERAGEIF (\">5\", \"<>x\", \"a*\")   LEN LEFT RIGHT MID UPPER",
    "        LOWER TRIM CONCAT   DATE TODAY NOW YEAR MONTH DAY WEEKDAY",
    "        typed dates: 2026-11-29  29.11.2026  2026-11-29 14:30",
    "",
    "MOUSE   click select   drag select range   double-click edit   wheel scroll   click tab",
    "        while typing a formula: click/drag inserts the reference",
    "",
    "CONFIG  ~/.config/vimxel/vimxelrc or ~/.vimxelrc, one command per line, e.g.:",
    "        set colwidth=12   set autosave=60   set nomouse   set noswap   set negred",
    "        color cursor black green     map <C-s> :w<CR>     map Q :wq<CR>",
    "SWAP    unsaved changes go to .FILE.swp every second; you can recover after a crash",
    NULL,
};

static void show_help(void) {
    int n = 0, w = 0, off = 0;
    for (; help_lines[n]; n++) { int l = u8_width(help_lines[n], strlen(help_lines[n])); if (l > w) w = l; }
    for (;;) {
        int h = LINES - 2;
        if (off > n - h) off = n - h;
        if (off < 0) off = 0;
        erase();
        for (int i = 0; i < h && off + i < n; i++) {
            attrset(off + i == 0 ? A_BOLD : A_NORMAL);
            const char *l = help_lines[off + i];
            if (isupper((unsigned char)l[0])) {
                attrset(A(P_HEAD) | A_BOLD);
                put_clipped(i + 1, 2, l, 8);
                attrset(A_NORMAL);
                put_clipped(i + 1, 10, l + (strlen(l) > 8 ? 8 : strlen(l)), COLS - 11);
            } else put_clipped(i + 1, 2, l, COLS - 3);
        }
        attrset(A_NORMAL);
        curs_set(0);
        refresh();
        wint_t ch;
        int rc = get_wch(&ch);
        if (rc == ERR) continue;
        int k = rc == KEY_CODE_YES ? FN((int)ch) : (int)ch;
        if (k == 'j' || k == FN(KEY_DOWN) || k == CTRL('e')) off++;
        else if (k == 'k' || k == FN(KEY_UP) || k == CTRL('y')) off--;
        else if (k == ' ' || k == FN(KEY_NPAGE) || k == CTRL('d') || k == CTRL('f')) off += h / 2;
        else if (k == FN(KEY_PPAGE) || k == CTRL('u') || k == CTRL('b')) off -= h / 2;
        else if (k == 'g') off = 0;
        else if (k == 'G') off = n;
        else if (k == FN(KEY_RESIZE) || k == FN(KEY_MOUSE)) continue;
        else break;
    }
    (void)w;
}

/* ---------- commands ---------- */

static void unique_sheet_name(char *out) {
    for (int i = wb->n + 1;; i++) {
        snprintf(out, VX_NAME_LEN, "Sheet%d", i);
        if (!wb_find_sheet(wb, out)) return;
    }
}

static int goto_location(const char *arg) {
    char sheet[VX_NAME_LEN];
    int has, r, c;
    if (!parse_location(arg, sheet, &has, &r, &c)) return 0;
    if (has) {
        int idx = -1;
        for (int i = 0; i < wb->n; i++) if (!strcasecmp(wb->sheets[i]->name, sheet)) idx = i;
        if (idx < 0) { setmsg(1, "No such tab: %s", sheet); return 1; }
        wb->cur = idx;
    }
    cur()->cr = r;
    cur()->cc = c;
    return 1;
}

static void exec_cmd(char *line) {
    Sheet *s = cur();
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    size_t L = strlen(p);
    while (L && isspace((unsigned char)p[L - 1])) p[--L] = 0;
    if (!*p || *p == '"' || *p == '#') return;
    if (*p == '%') p++;
    if (p[0] == 's' && p[1] && !isalnum((unsigned char)p[1]) && !isspace((unsigned char)p[1]) && p[1] != '!') {
        do_substitute(p + 1);
        return;
    }
    char *end;
    long num = strtol(p, &end, 10);
    if (end != p && !*end) { s->cr = clampi((int)num - 1, 0, VX_MAX_ROWS - 1); return; }
    if (goto_location(p)) return;

    char *arg = p;
    while (*arg && !isspace((unsigned char)*arg)) arg++;
    if (*arg) { *arg++ = 0; while (isspace((unsigned char)*arg)) arg++; }
    int bang = 0;
    L = strlen(p);
    if (L > 1 && p[L - 1] == '!') { bang = 1; p[L - 1] = 0; }
#define C(x) (!strcmp(p, x))
    if (C("w") || C("write")) {
        do_write(arg);
    } else if (C("saveas") || C("sav")) {
        if (!*arg) setmsg(1, "Usage: :saveas file");
        else do_write_as(arg, 1);
    } else if (C("wq") || C("x") || C("xit") || C("wqa") || C("xa") || C("wqall")) {
        if (do_write(arg)) quit = 1;
    } else if (C("q") || C("quit") || C("qa") || C("qall")) {
        if (modified && !bang) setmsg(1, "No write since last change (add ! to override)");
        else quit = 1;
    } else if (C("e") || C("edit") || C("o") || C("open")) {
        if (!*arg) setmsg(1, "Usage: :e file");
        else if (modified && !bang) setmsg(1, "No write since last change (add ! to override)");
        else do_open(arg);
    } else if (C("enew") || C("new")) {
        if (modified && !bang) setmsg(1, "No write since last change (add ! to override)");
        else {
            wb_free(wb); wb = wb_new(); wb_add_sheet(wb, "Sheet1", -1);
            modified = 0; set_filename(""); undo_clear();
        }
    } else if (C("tabnew") || C("tabe") || C("tabedit")) {
        char name[VX_NAME_LEN];
        if (*arg) snprintf(name, sizeof name, "%s", arg); else unique_sheet_name(name);
        if (wb_find_sheet(wb, name)) { setmsg(1, "Tab \"%s\" already exists", name); return; }
        undo_push();
        wb_add_sheet(wb, name, wb->cur + 1);
        wb->cur++;
    } else if (C("tabc") || C("tabclose") || C("tabclo")) {
        if (wb->n <= 1) { setmsg(1, "Cannot close the last tab"); return; }
        undo_push();
        wb_remove_sheet(wb, wb->cur);
    } else if (C("tabn") || C("tabnext")) {
        wb->cur = (wb->cur + 1) % wb->n;
    } else if (C("tabp") || C("tabprevious") || C("tabN") || C("tabNext")) {
        wb->cur = (wb->cur + wb->n - 1) % wb->n;
    } else if (C("tabfirst") || C("tabr") || C("tabrewind")) {
        wb->cur = 0;
    } else if (C("tablast")) {
        wb->cur = wb->n - 1;
    } else if (C("tabname") || C("tabrename") || C("tabren")) {
        if (!*arg) { setmsg(1, "Usage: :tabname NAME"); return; }
        Sheet *o = wb_find_sheet(wb, arg);
        if (o && o != s) { setmsg(1, "Tab \"%s\" already exists", arg); return; }
        undo_push();
        wb_rename_sheet(wb, wb->cur, arg);
    } else if (C("tabm") || C("tabmove")) {
        int to = *arg ? atoi(arg) - 1 : wb->n - 1;
        to = clampi(to, 0, wb->n - 1);
        undo_push();
        Sheet *t = wb->sheets[wb->cur];
        memmove(wb->sheets + wb->cur, wb->sheets + wb->cur + 1, (size_t)(wb->n - wb->cur - 1) * sizeof(Sheet *));
        memmove(wb->sheets + to + 1, wb->sheets + to, (size_t)(wb->n - 1 - to) * sizeof(Sheet *));
        wb->sheets[to] = t;
        wb->cur = to;
    } else if (C("goto") || C("go")) {
        if (!goto_location(arg)) setmsg(1, "Not a cell reference: %s", arg);
    } else if (C("width") || C("cw")) {
        int w = atoi(arg);
        if (w < 1) { setmsg(1, "Usage: :width N"); return; }
        int c1 = cmd_sel ? cmd_c1 : s->cc, c2 = cmd_sel ? cmd_c2 : s->cc, r2 = 0;
        if (c2 >= VX_MAX_COLS - 1) { c1 = 0; clamp_to_extent(&r2, &c2); }
        change_width(c1, c2, w, 1);
    } else if (C("sort")) {
        do_sort(bang);
    } else if (C("fmt") || C("format")) {
        do_fmt(arg);
    } else if (C("hl") || C("style")) {
        do_hl(arg);
    } else if (C("freeze")) {
        do_freeze(arg);
    } else if (C("unfreeze") || C("nofreeze")) {
        do_freeze("0 0");
    } else if (C("fill") || C("series")) {
        int r1, c1, r2, c2;
        if (!cmd_sel) { setmsg(1, ":fill works on a visual selection (or press S in visual mode)"); return; }
        r1 = cmd_r1; c1 = cmd_c1; r2 = cmd_r2; c2 = cmd_c2;
        clamp_to_extent(&r2, &c2);
        fill_series(r1, c1, r2, c2);
    } else if (C("set") || C("se")) {
        do_set(arg);
    } else if (C("color") || C("colour") || C("hi")) {
        do_color(arg);
    } else if (C("map") || C("nmap") || C("noremap") || C("nnoremap")) {
        do_map(arg, 0);
    } else if (C("unmap") || C("nunmap")) {
        do_map(arg, 1);
    } else if (C("help") || C("h")) {
        show_help();
    } else {
        setmsg(1, "Not an editor command: %s", p);
    }
#undef C
}

/* ---------- formula reference picking ---------- */

/* cursor sits where a reference may be typed: after = + - * / ^ & ( , : < > ; */
static int pickable(void) {
    if (!edit.len || edit.buf[0] != '=') return 0;
    if (edit.cur < edit.len && (isalnum((unsigned char)edit.buf[edit.cur]) || edit.buf[edit.cur] == '$')) return 0;
    size_t i = edit.cur;
    while (i > 0 && edit.buf[i - 1] == ' ') i--;
    if (i == 0) return 0;
    int q = 0;                                   /* not inside a "string" */
    for (size_t j = 0; j < i; j++) if (edit.buf[j] == '"') q = !q;
    return !q && strchr("=+-*/^&(,:<>;", edit.buf[i - 1]) != NULL;
}

static void pick_update(void) {
    int r1 = pick_ar < pick_r ? pick_ar : pick_r, r2 = pick_ar < pick_r ? pick_r : pick_ar;
    int c1 = pick_ac < pick_c ? pick_ac : pick_c, c2 = pick_ac < pick_c ? pick_c : pick_ac;
    char a[8], b[8], ref[48];
    col_name(c1, a);
    col_name(c2, b);
    if (r1 == r2 && c1 == c2) snprintf(ref, sizeof ref, "%s%d", a, r1 + 1);
    else snprintf(ref, sizeof ref, "%s%d:%s%d", a, r1 + 1, b, r2 + 1);
    line_del(&edit, pick_pos, pick_pos + pick_len);
    edit.cur = pick_pos;
    line_ins(&edit, ref, strlen(ref));
    pick_len = strlen(ref);
}

static void pick_begin(int r, int c) {
    if (!pick_on) { pick_on = 1; pick_pos = edit.cur; pick_len = 0; }
    pick_r = pick_ar = r;
    pick_c = pick_ac = c;
}

/* ---------- modes ---------- */

static void start_edit(const char *init, int at_start) {
    line_set(&edit, init ? init : "");
    if (at_start) edit.cur = 0;
    mode = M_INSERT;
    pick_on = 0;
}

static void commit_edit(void) {
    Sheet *s = cur();
    const char *old = cell_text(s, s->cr, s->cc);
    if (strcmp(old ? old : "", edit.buf)) {
        undo_push();
        cell_set(s, s->cr, s->cc, edit.buf);
        autofit(s, s->cr, s->cc);
    }
    mode = M_NORMAL;
    pick_on = 0;
}

static void start_cmd(int kind) {
    if (mode == M_VISUAL || mode == M_VLINE) {
        cmd_sel = 1;
        sel_bounds(&cmd_r1, &cmd_c1, &cmd_r2, &cmd_c2);
    } else cmd_sel = 0;
    cmd_kind = kind;
    mode = kind == ':' ? M_COMMAND : M_SEARCH;
    line_set(&cmd, "");
    hist_pos = nhist;
}

static void hist_add(const char *line) {
    if (!*line) return;
    if (nhist && !strcmp(hist[nhist - 1], line)) return;
    if (nhist == HIST) { free(hist[0]); memmove(hist, hist + 1, (HIST - 1) * sizeof *hist); nhist--; }
    hist[nhist++] = xstrdup(line);
}

/* commit, move, and keep editing the next cell (Excel-style data entry) */
static void commit_move(int dr, int dc) {
    Sheet *s = cur();
    commit_edit();
    if (dc > 0 && tab_origin < 0) tab_origin = s->cc;
    if (dr > 0 && tab_origin >= 0) s->cc = tab_origin;
    if (dc == 0) tab_origin = -1;
    s->cr += dr;
    s->cc += dc;
    clamp_cursor(s);
    start_edit(cell_text(s, s->cr, s->cc), 0);
}

static void insert_key(int k) {
    int dr = 0, dc = 0, ext = 0;
    switch (k) {
    case FN(KEY_UP): dr = -1; break;
    case FN(KEY_DOWN): dr = 1; break;
    case FN(KEY_LEFT): dc = -1; break;
    case FN(KEY_RIGHT): dc = 1; break;
    case FN(KEY_SR): dr = -1; ext = 1; break;
    case FN(KEY_SF): dr = 1; ext = 1; break;
    case FN(KEY_SLEFT): dc = -1; ext = 1; break;
    case FN(KEY_SRIGHT): dc = 1; ext = 1; break;
    }
    if ((dr || dc) && (pick_on || pickable())) {
        Sheet *s = cur();
        if (!pick_on) pick_begin(s->cr, s->cc);   /* like Excel: start at the edited cell */
        pick_r = clampi(pick_r + dr, 0, VX_MAX_ROWS - 1);
        pick_c = clampi(pick_c + dc, 0, VX_MAX_COLS - 1);
        if (!ext) { pick_ar = pick_r; pick_ac = pick_c; }
        pick_update();
        return;
    }
    if (k != FN(KEY_RESIZE)) pick_on = 0;
    switch (k) {
    case ESC: commit_edit(); tab_origin = -1; return;
    case '\n': case '\r': case FN(KEY_ENTER): case FN(KEY_DOWN): commit_move(1, 0); return;
    case FN(KEY_UP): commit_move(-1, 0); return;
    case '\t': commit_move(0, 1); return;
    case FN(KEY_BTAB): commit_move(0, -1); return;
    case CTRL('c'): mode = M_NORMAL; tab_origin = -1; setmsg(0, "Edit cancelled"); return;
    }
    line_key(&edit, k);
}

static void cmd_key(int k) {
    switch (k) {
    case ESC: case CTRL('c'):
        mode = M_NORMAL;
        return;
    case '\n': case '\r': case FN(KEY_ENTER): {
        char *line = xstrdup(cmd.buf);
        mode = M_NORMAL;
        if (cmd_kind == ':') { hist_add(line); exec_cmd(line); }
        else {
            if (*line) snprintf(last_search, sizeof last_search, "%s", line);
            last_search_back = cmd_kind == '?';
            do_search(last_search_back);
        }
        free(line);
        cmd_sel = 0;
        return;
    }
    case FN(KEY_BACKSPACE): case 127: case CTRL('h'):
        if (cmd.len == 0) { mode = M_NORMAL; return; }
        break;
    case FN(KEY_UP):
        if (cmd_kind == ':' && hist_pos > 0) line_set(&cmd, hist[--hist_pos]);
        return;
    case FN(KEY_DOWN):
        if (cmd_kind != ':') return;
        if (hist_pos < nhist - 1) line_set(&cmd, hist[++hist_pos]);
        else { hist_pos = nhist; line_set(&cmd, ""); }
        return;
    }
    line_key(&cmd, k);
}

static void pending_key(int p, int k, int n, int hadcount) {
    Sheet *s = cur();
    switch (p) {
    case 'g':
        if (k == 'g') s->cr = hadcount ? n - 1 : 0;
        else if (k == 't') { if (hadcount) { if (n <= wb->n) wb->cur = n - 1; } else wb->cur = (wb->cur + 1) % wb->n; }
        else if (k == 'T') { for (int i = 0; i < n; i++) wb->cur = (wb->cur + wb->n - 1) % wb->n; }
        else if (k == 'd') fill_range(s->cr, s->cc, s->cr + n - 1, s->cc, 1);
        else if (k == 'r') fill_range(s->cr, s->cc, s->cr, s->cc + n - 1, 0);
        clamp_cursor(cur());
        break;
    case 'z':
        if (k == 'z' || k == '.') s->top = s->cr - (grid_h - eff_frow(s)) / 2;
        else if (k == 't' || k == '\n' || k == '\r') s->top = s->cr;
        else if (k == 'b' || k == '-') s->top = s->cr - (grid_h - eff_frow(s)) + 1;
        if (s->top < eff_frow(s)) s->top = eff_frow(s);
        break;
    case 'd':
        if (k == 'd') clear_cells(s->cr, s->cc, s->cr + n - 1, s->cc, 1);
        else if (k == 'r') cmd_delete_rows(s->cr, n);
        else if (k == 'c') cmd_delete_cols(s->cc, n);
        break;
    case 'y':
        if (k == 'y') { if (yank_rect(s->cr, s->cc, s->cr + n - 1, s->cc, CLIP_CELLS)) setmsg(0, "%d cell%s yanked", n, n == 1 ? "" : "s"); }
        else if (k == 'r') yank_rows(s->cr, n);
        else if (k == 'c') yank_cols(s->cc, n);
        break;
    case 'c':
        if (k == 'c') start_edit("", 0);
        break;
    case 'Z':
        if (k == 'Z') { if (!modified || do_write(NULL)) quit = 1; }
        else if (k == 'Q') quit = 1;
        break;
    }
}

static int visual_key(int k) {
    Sheet *s = cur();
    int r1, c1, r2, c2, t;
    sel_bounds(&r1, &c1, &r2, &c2);
    switch (k) {
    case 'v': case CTRL('v'): mode = mode == M_VISUAL ? M_NORMAL : M_VISUAL; return 1;
    case 'V': mode = mode == M_VLINE ? M_NORMAL : M_VLINE; return 1;
    case 'o': case 'O':
        t = vr; vr = s->cr; s->cr = t;
        t = vc; vc = s->cc; s->cc = t;
        return 1;
    case 'y':
        if (mode == M_VLINE) yank_rows(r1, r2 - r1 + 1);
        else if (yank_rect(r1, c1, r2, c2, CLIP_CELLS)) setmsg(0, "%dx%d block yanked", r2 - r1 + 1, c2 - c1 + 1);
        break;
    case 'd': case 'x': case FN(KEY_DC):
        if (mode == M_VLINE) cmd_delete_rows(r1, r2 - r1 + 1);
        else clear_cells(r1, c1, r2, c2, 1);
        break;
    case 'p': case 'P':
        paste_visual();
        break;
    case CTRL('d'): case CTRL('r'): case 'S':
        clamp_to_extent(&r2, &c2);
        if (k == 'S') fill_series(r1, c1, r2, c2);
        else fill_range(r1, c1, r2, c2, k == CTRL('d'));
        break;
    case '<': case '>':
        if (mode == M_VLINE) { c1 = 0; clamp_to_extent(&r2, &c2); }
        change_width(c1, c2, k == '>' ? 1 : -1, 0);
        return 1;
    case ':': start_cmd(':'); return 1;
    default: return 0;
    }
    if (mode != M_VLINE) s->cc = c1;
    mode = M_NORMAL;
    s->cr = r1;
    return 1;
}

static void normal_key(int k) {
    Sheet *s = cur();
    int vis = mode == M_VISUAL || mode == M_VLINE;
    msg[0] = 0;
    if (k == ESC || k == CTRL('c')) { count = 0; pending = 0; if (vis) mode = M_NORMAL; return; }
    if (!pending && k >= '0' && k <= '9' && (k != '0' || count)) {
        count = count * 10 + (k - '0');
        if (count > 1000000) count = 1000000;
        return;
    }
    int hadcount = count > 0, n = hadcount ? count : 1;
    if (pending) { int p = pending; pending = 0; count = 0; pending_key(p, k, n, hadcount); return; }
    if (k == 'g' || k == 'z' || (!vis && (k == 'd' || k == 'y' || k == 'c' || k == 'Z'))) { pending = k; return; }
    count = 0;
    if (vis && visual_key(k)) return;
    if (motion_key(k, n, hadcount)) return;
    if (vis) return;

    switch (k) {
    case 'i': start_edit(cell_text(s, s->cr, s->cc), 1); break;
    case 'a': case '\n': case '\r': case FN(KEY_ENTER): case FN(KEY_F(2)):
        start_edit(cell_text(s, s->cr, s->cc), 0); break;
    case 's': case 'S': start_edit("", 0); break;
    case '=': start_edit("=", 0); break;
    case 'x': case FN(KEY_DC): clear_cells(s->cr, s->cc, s->cr, s->cc + n - 1, 1); break;
    case 'D': clear_cells(s->cr, s->cc, s->cr, VX_MAX_COLS - 1, 1); break;
    case 'p': paste(0); break;
    case 'P': paste(1); break;
    case 'o': cmd_insert_rows(s->cr + 1, n); s->cr++; break;
    case 'O': cmd_insert_rows(s->cr, n); break;
    case 'A': cmd_insert_cols(s->cc + 1, n); s->cc++; break;
    case 'I': cmd_insert_cols(s->cc, n); break;
    case '<': change_width(s->cc, s->cc, -n, 0); break;
    case '>': change_width(s->cc, s->cc, n, 0); break;
    case 'u': do_undo(n); break;
    case CTRL('r'): do_redo(n); break;
    case 'v': case CTRL('v'): vr = s->cr; vc = s->cc; mode = M_VISUAL; break;
    case 'V': vr = s->cr; vc = s->cc; mode = M_VLINE; break;
    case ':': start_cmd(':'); break;
    case '/': start_cmd('/'); break;
    case '?': start_cmd('?'); break;
    case 'n': for (int i = 0; i < n; i++) do_search(last_search_back); break;
    case 'N': for (int i = 0; i < n; i++) do_search(!last_search_back); break;
    case CTRL('a'): increment(n); break;
    case CTRL('x'): increment(-n); break;
    case CTRL('l'): clearok(curscr, TRUE); break;
    case FN(KEY_F(1)): show_help(); break;
    }
    clamp_cursor(cur());
}

static void handle_key(int k) {
    if (k == FN(KEY_RESIZE)) return;
    switch (mode) {
    case M_INSERT: insert_key(k); break;
    case M_COMMAND: case M_SEARCH: cmd_key(k); break;
    default: normal_key(k); break;
    }
}

/* ---------- mouse ---------- */

/* 1 = cell, 2 = column header, 3 = row number */
static int hit_test(int y, int x, int *r, int *c) {
    int hc = -1, hr = -1;
    for (int k = 0; k < L_nv; k++) if (x >= L_vx[k] && x < L_vx[k] + L_vw[k]) hc = L_vcol[k];
    if (y >= 2 && y - 2 < L_nr) hr = L_vrow[y - 2];
    if (hc >= 0 && hr >= 0) { *r = hr; *c = hc; return 1; }
    if (y == 1 && hc >= 0) { *c = hc; return 2; }
    if (hr >= 0 && x < L_gw) { *r = hr; return 3; }
    return 0;
}

static void handle_mouse(void) {
    MEVENT ev;
    if (getmouse(&ev) != OK) return;
    Sheet *s = cur();
    mmask_t b = ev.bstate;
    int r = 0, c = 0, hit = hit_test(ev.y, ev.x, &r, &c);
    if (b & BUTTON4_PRESSED) { scroll_rows(-3); return; }
#ifdef BUTTON5_PRESSED
    if (b & BUTTON5_PRESSED) { scroll_rows(3); return; }
#endif
    if ((b & REPORT_MOUSE_POSITION) || (mouse_down && (b & BUTTON1_RELEASED))) {
        if (b & BUTTON1_RELEASED) { mouse_down = 0; }
        if (hit != 1) { if (b & BUTTON1_RELEASED) mouse_pick = 0; return; }
        if (mouse_pick && mode == M_INSERT) {
            pick_r = r; pick_c = c;
            pick_update();
        } else if (mouse_down || (b & BUTTON1_RELEASED)) {
            if ((r != drag_r || c != drag_c) && mode == M_NORMAL) { vr = drag_r; vc = drag_c; mode = M_VISUAL; }
            if (mode == M_VISUAL) { s->cr = r; s->cc = c; }
        }
        if (b & BUTTON1_RELEASED) mouse_pick = 0;
        return;
    }
    if (b & BUTTON1_RELEASED) { mouse_down = mouse_pick = 0; return; }
    if (!(b & (BUTTON1_PRESSED | BUTTON1_CLICKED | BUTTON1_DOUBLE_CLICKED))) return;
    mouse_down = (b & BUTTON1_PRESSED) != 0;

    if (ev.y == LINES - 2) {                               /* tab bar */
        for (int i = 0; i < L_ntab; i++)
            if (ev.x >= L_tabx0[i] && ev.x < L_tabx1[i]) {
                if (mode == M_INSERT) commit_edit();
                mode = M_NORMAL;
                wb->cur = L_tabi[i];
            }
        return;
    }
    if (mode == M_INSERT && hit == 1 && (pick_on || pickable())) {
        pick_begin(r, c);
        pick_update();
        mouse_pick = 1;
        return;
    }
    if (mode == M_INSERT) commit_edit();
    if (mode == M_COMMAND || mode == M_SEARCH) mode = M_NORMAL;
    if (hit == 1) {
        double t = now_s();
        if (r == last_click_r && c == last_click_c && t - last_click_t < 0.4) {
            mode = M_NORMAL;
            s->cr = r; s->cc = c;
            start_edit(cell_text(s, r, c), 0);
            last_click_r = -1;
            return;
        }
        last_click_t = t; last_click_r = r; last_click_c = c;
        if (b & BUTTON_SHIFT) {
            if (mode == M_NORMAL) { vr = s->cr; vc = s->cc; mode = M_VISUAL; }
        } else if (mode == M_VISUAL || mode == M_VLINE) mode = M_NORMAL;
        s->cr = r; s->cc = c;
        drag_r = r; drag_c = c;
    } else if (hit == 2) {
        if (mode == M_VISUAL || mode == M_VLINE) mode = M_NORMAL;
        s->cc = c;
    } else if (hit == 3) {
        if (mode == M_VISUAL || mode == M_VLINE) mode = M_NORMAL;
        s->cr = r;
    }
}

/* ---------- drawing ---------- */

static int gutter_w(Sheet *s) {
    int d = snprintf(NULL, 0, "%d", s->top + grid_h);
    return (d < 3 ? 3 : d) + 1;
}

static int frozen_width(Sheet *s, int fc) {
    int w = 0;
    for (int c = 0; c < fc; c++) w += col_width(s, c);
    return w;
}

static int eff_fcol(Sheet *s) {
    if (s->fcol <= 0) return 0;
    return gutter_w(s) + frozen_width(s, s->fcol) < COLS - 4 ? s->fcol : 0;
}

static void scroll_fix(void) {
    Sheet *s = cur();
    grid_h = LINES - 4;
    if (grid_h < 1) grid_h = 1;
    clamp_cursor(s);
    int tr = s->cr, tc = s->cc;
    if (mode == M_INSERT && pick_on) { tr = pick_r; tc = pick_c; }
    int fr = eff_frow(s), fc = eff_fcol(s), avail = grid_h - fr;
    if (s->top < fr) s->top = fr;
    if (tr >= fr) {
        if (tr < s->top) s->top = tr;
        if (tr >= s->top + avail) s->top = tr - avail + 1;
    }
    if (s->left < fc) s->left = fc;
    if (tc >= fc) {
        if (tc < s->left) s->left = tc;
        if (tc - s->left > COLS) s->left = tc - COLS;
        int base = gutter_w(s) + frozen_width(s, fc);
        for (;;) {
            int x = base;
            for (int c = s->left; c <= tc; c++) x += col_width(s, c);
            if (x <= COLS || s->left >= tc) break;
            s->left++;
        }
    }
}

static int draw_fbar(void) {
    Sheet *s = cur();
    char ref[8], lab[40];
    int r = s->cr, c = s->cc;
    col_name(c, ref);
    snprintf(lab, sizeof lab, " %s%d ", ref, r + 1);
    attrset(A(P_HEADCUR) | A_BOLD);
    mvaddstr(0, 0, lab);
    attrset(A_NORMAL);
    int x = (int)strlen(lab) + 1;
    if (mode == M_INSERT) {
        if (pick_on) {
            char pr[48], a[8];
            col_name(pick_c, a);
            snprintf(pr, sizeof pr, " pick %s%d ", a, pick_r + 1);
            int pw = (int)strlen(pr);
            attrset(A(P_PICK) | A_BOLD);
            put_clipped(0, COLS - pw, pr, pw);
            attrset(A_NORMAL);
            return draw_line_edit(0, x, COLS - x - pw - 1, &edit);
        }
        return draw_line_edit(0, x, COLS - x, &edit);
    }
    Cell *cl = cell_get(s, r, c);
    const char *t = cl ? cl->text : NULL;
    char right[200] = "";
    int rw = 0;
    if (t && is_formula(t)) {
        char vb[128];
        format_plain(eval_cell(s, r, c), vb, sizeof vb);
        snprintf(right, sizeof right, " = %s ", vb);
    }
    if (cl && cl->fmt) {
        size_t l = strlen(right);
        snprintf(right + l, sizeof right - l, " [%s] ", fmt_normalize(cl->fmt) ? fmt_normalize(cl->fmt) : "general");
    }
    rw = u8_width(right, strlen(right));
    if (rw > COLS / 2) rw = COLS / 2;
    if (t) put_clipped(0, x, t, COLS - x - rw - 1);
    if (rw) { attrset(A(P_INFO) | A_BOLD); put_clipped(0, COLS - rw, right, rw); attrset(A_NORMAL); }
    return -1;
}

static void draw_grid(void) {
    Sheet *s = cur();
    int gw = gutter_w(s), fr = eff_frow(s), fc = eff_fcol(s);
    int *vcol = L_vcol, *vx = L_vx, *vw = L_vw, nv = 0;
    int x = gw;
    for (int c = 0; c < fc && x < COLS && nv < MAXVIS; c++) {
        int w = col_width(s, c);
        vcol[nv] = c; vx[nv] = x; vw[nv] = x + w > COLS ? COLS - x : w;
        nv++; x += w;
    }
    for (int c = s->left; c < VX_MAX_COLS && x < COLS && nv < MAXVIS; c++) {
        int w = col_width(s, c);
        vcol[nv] = c; vx[nv] = x; vw[nv] = x + w > COLS ? COLS - x : w;
        nv++; x += w;
    }
    L_nv = nv;
    L_gw = gw;
    L_nr = 0;
    for (int r = 0; r < fr && L_nr < grid_h; r++) L_vrow[L_nr++] = r;
    for (int r = s->top; L_nr < grid_h && L_nr < 512 && r < VX_MAX_ROWS; r++) L_vrow[L_nr++] = r;

    int vis = mode == M_VISUAL || mode == M_VLINE || ((mode == M_COMMAND || mode == M_SEARCH) && cmd_sel);
    int sr1 = 0, sc1 = 0, sr2 = -1, sc2 = -1;
    if (mode == M_VISUAL || mode == M_VLINE) sel_bounds(&sr1, &sc1, &sr2, &sc2);
    else if (vis) { sr1 = cmd_r1; sc1 = cmd_c1; sr2 = cmd_r2; sc2 = cmd_c2; }
    int pk = mode == M_INSERT && pick_on;
    int pr1 = pick_ar < pick_r ? pick_ar : pick_r, pr2 = pick_ar < pick_r ? pick_r : pick_ar;
    int pc1 = pick_ac < pick_c ? pick_ac : pick_c, pc2 = pick_ac < pick_c ? pick_c : pick_ac;

    /* column header */
    attrset(A(P_HEAD));
    mvhline(1, 0, ' ', COLS);
    for (int k = 0; k < nv; k++) {
        char nm[8];
        col_name(vcol[k], nm);
        int len = (int)strlen(nm), w = col_width(s, vcol[k]), off = (w - len) / 2;
        if (off < 0) off = 0;
        int curcol = vcol[k] == s->cc || (vis && vcol[k] >= sc1 && vcol[k] <= sc2);
        attrset(A(curcol ? P_HEADCUR : P_HEAD) | A_BOLD | (fc && vcol[k] == fc - 1 ? A_UNDERLINE : 0));
        if (curcol) mvhline(1, vx[k], ' ', vw[k]);
        put_clipped(1, vx[k] + off, nm, vw[k] - off);
    }
    attrset(A_NORMAL);

    for (int i = 0; i < L_nr; i++) {
        int r = L_vrow[i], y = 2 + i;
        int currow = r == s->cr || (vis && r >= sr1 && r <= sr2);
        char num[16];
        snprintf(num, sizeof num, "%*d ", gw - 1, r + 1);
        attrset(A(currow ? P_HEADCUR : P_HEAD) | (currow ? A_BOLD : 0));
        mvaddstr(y, 0, num);
        attrset(A_NORMAL);

        attr_t extra = fr && r == fr - 1 ? A_UNDERLINE : 0;   /* line under frozen rows */
        if (extra) { attrset(A_UNDERLINE); mvhline(y, gw, ' ', COLS - gw); attrset(A_NORMAL); }
        /* backgrounds first, so overflowing text can be drawn over them */
        for (int k = 0; k < nv; k++) {
            Cell *cl = cell_get(s, r, vcol[k]);
            if (cl && cl->st.bg) {
                attrset(style_attr(cl->st, NULL) | extra);
                mvhline(y, vx[k], ' ', vw[k]);
                attrset(A_NORMAL);
            }
        }
        int skip_to = -1;
        for (int k = 0; k < nv; k++) {
            if (k <= skip_to) continue;
            int c = vcol[k];
            Cell *cell = cell_get(s, r, c);
            if (!cell || !cell->text) continue;
            const Value *v = eval_cell(s, r, c);
            int w = col_width(s, c), avail = w > 1 ? w - 1 : 1, al;
            char buf[1024];
            format_value(v, cell_fmt(cell), avail, buf, sizeof buf, &al);
            int tw = u8_width(buf, strlen(buf));
            if (al < 0 && tw > avail) {            /* text spills into empty neighbours */
                int span = w, kk = k;
                while (kk + 1 < nv && span - 1 < tw && vcol[kk + 1] == vcol[kk] + 1) {
                    Cell *nx = cell_get(s, r, vcol[kk + 1]);
                    if (nx && nx->text) break;
                    kk++;
                    span += col_width(s, vcol[kk]);
                }
                skip_to = kk;
                avail = span - 1;
            }
            int shown = tw < avail ? tw : avail;
            int off = al > 0 ? avail - shown : al == 0 ? (avail - shown) / 2 : 0;
            attrset(style_attr(cell->st, v) | extra);
            put_clipped(y, vx[k] + off, buf, avail - off);
            attrset(A_NORMAL);
        }
        for (int k = 0; k < nv; k++) {
            int c = vcol[k];
            if (r == s->cr && c == s->cc) hl(y, vx[k], vw[k], P_CURSOR);
            else if (pk && r >= pr1 && r <= pr2 && c >= pc1 && c <= pc2) hl(y, vx[k], vw[k], P_PICK);
            else if (vis && r >= sr1 && r <= sr2 && c >= sc1 && c <= sc2) hl(y, vx[k], vw[k], P_SEL);
        }
    }
}

static void draw_tabs(void) {
    int y = LINES - 2;
    attrset(A_REVERSE);
    mvhline(y, 0, ' ', COLS);
    char lab[VX_NAME_LEN + 16];
    int start = 0;
    for (;;) {                                   /* scroll so the active tab is visible */
        int x = start ? 2 : 0, ok = 0;
        for (int i = start; i < wb->n; i++) {
            snprintf(lab, sizeof lab, " %d:%s ", i + 1, wb->sheets[i]->name);
            int w = u8_width(lab, strlen(lab)) + 1;
            if (i == wb->cur) { ok = x + w <= COLS; break; }
            x += w;
        }
        if (ok || start >= wb->cur) break;
        start++;
    }
    int x = 0;
    L_ntab = 0;
    if (start) { mvaddstr(y, 0, "<"); x = 2; }
    for (int i = start; i < wb->n && x < COLS; i++) {
        snprintf(lab, sizeof lab, " %d:%s ", i + 1, wb->sheets[i]->name);
        int w = u8_width(lab, strlen(lab));
        attrset(i == wb->cur ? A(P_TABACT) | A_BOLD : A_REVERSE);
        put_clipped(y, x, lab, COLS - x);
        attrset(A_REVERSE);
        if (L_ntab < 256) { L_tabx0[L_ntab] = x; L_tabx1[L_ntab] = x + w; L_tabi[L_ntab] = i; L_ntab++; }
        x += w + 1;
    }
    attrset(A_NORMAL);
}

static void sel_stats(char *out, size_t sz) {
    Sheet *s = cur();
    int r1, c1, r2, c2, mr, mc, cnt = 0, cta = 0;
    double sum = 0;
    sel_bounds(&r1, &c1, &r2, &c2);
    int h = r2 - r1 + 1, w = mode == M_VLINE ? 0 : c2 - c1 + 1;
    sheet_extent(s, &mr, &mc);
    if (r2 > mr) r2 = mr;
    if (c2 > mc) c2 = mc;
    for (int r = r1; r <= r2; r++) {
        if (r >= s->nrows) break;
        int lim = c2 < s->rows[r].n - 1 ? c2 : s->rows[r].n - 1;
        for (int c = c1; c <= lim; c++) {
            if (!s->rows[r].c[c].text) continue;
            const Value *v = eval_cell(s, r, c);
            cta++;
            if (v->type == V_NUM) { sum += v->num; cnt++; }
        }
    }
    char size[32];
    if (w) snprintf(size, sizeof size, "%dx%d", h, w); else snprintf(size, sizeof size, "%d rows", h);
    if (cnt) {
        char a[64], b[64];
        snprintf(a, sizeof a, "%.2f", sum);
        snprintf(b, sizeof b, "%.2f", sum / cnt);
        for (char *p = a; p; p = p == a ? b : NULL) {   /* 12.50 -> 12.5, 3.00 -> 3 */
            size_t l = strlen(p);
            while (l && p[l - 1] == '0') p[--l] = 0;
            if (l && p[l - 1] == '.') p[--l] = 0;
        }
        snprintf(out, sz, "%s  Sum=%s  Avg=%s  Count=%d", size, a, b, cta);
    }
    else snprintf(out, sz, "%s  Count=%d", size, cta);
}

static int draw_status(void) {
    int y = LINES - 1;
    attrset(A_NORMAL);
    mvhline(y, 0, ' ', COLS);
    if (mode == M_COMMAND || mode == M_SEARCH) {
        char k[2] = { (char)cmd_kind, 0 };
        mvaddstr(y, 0, k);
        return draw_line_edit(y, 1, COLS - 1, &cmd);
    }
    const char *tag = " NORMAL ";
    int pair = P_MNORM;
    if (mode == M_INSERT) { tag = " INSERT "; pair = P_MINS; }
    else if (mode == M_VISUAL) { tag = " VISUAL "; pair = P_MVIS; }
    else if (mode == M_VLINE) { tag = " V-LINE "; pair = P_MVIS; }
    attrset(A(pair) | A_BOLD);
    mvaddstr(y, 0, tag);
    attrset(A_NORMAL);
    int x = (int)strlen(tag) + 1;

    char right[600] = "", stats[200] = "", keys[32] = "";
    if (mode == M_VISUAL || mode == M_VLINE) sel_stats(stats, sizeof stats);
    if (count || pending) {
        int l = count ? snprintf(keys, sizeof keys, "%d", count) : 0;
        if (pending) snprintf(keys + l, sizeof keys - l, "%c", pending);
    }
    const char *fname = filename[0] ? filename : "[No Name]";
    if ((int)strlen(fname) > COLS / 3 && strrchr(fname, '/')) fname = strrchr(fname, '/') + 1;
    snprintf(right, sizeof right, "%s%s%s  %.200s%s ", keys, *keys ? "  " : "", stats,
             fname, modified ? " [+]" : "");
    int rw = u8_width(right, strlen(right));
    if (rw > COLS - x) rw = COLS - x;
    if (msg[0]) {
        if (msg_err) attrset(A(P_ERR) | A_BOLD);
        put_clipped(y, x, msg, COLS - x - rw - 1);
        attrset(A_NORMAL);
    }
    attrset(A(P_INFO));
    put_clipped(y, COLS - rw, right, rw);
    attrset(A_NORMAL);
    return -1;
}

static void draw(void) {
    erase();
    if (LINES < 5 || COLS < 20) {
        mvaddstr(0, 0, "terminal too small");
        refresh();
        return;
    }
    scroll_fix();
    int fx = draw_fbar();
    draw_grid();
    draw_tabs();
    int sx = draw_status();
    if (mode == M_INSERT) { curs_set(1); move(0, fx); }
    else if (mode == M_COMMAND || mode == M_SEARCH) { curs_set(1); move(LINES - 1, sx); }
    else curs_set(0);
    refresh();
}

/* ---------- startup & main loop ---------- */

static int g_argc;
static char **g_argv;

static void usage(void) {
    puts("usage: vimxel [file.vxl | file.ods | file.xlsx | file.csv]\n\n"
         "A vim-flavoured terminal spreadsheet. Press F1 or type :help inside.\n"
         "Config: ~/.config/vimxel/vimxelrc or ~/.vimxelrc");
}

static void load_rc(void) {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char paths[3][4096];
    int np = 0;
    if (xdg && *xdg) snprintf(paths[np++], 4096, "%s/vimxel/vimxelrc", xdg);
    if (home) {
        snprintf(paths[np++], 4096, "%s/.config/vimxel/vimxelrc", home);
        snprintf(paths[np++], 4096, "%s/.vimxelrc", home);
    }
    for (int i = 0; i < np; i++) {
        FILE *f = fopen(paths[i], "r");
        if (!f) continue;
        char line[2048], first_err[600] = "";
        int ln = 0;
        while (fgets(line, sizeof line, f)) {
            ln++;
            line[strcspn(line, "\r\n")] = 0;
            msg[0] = 0;
            msg_err = 0;
            cmd_sel = 0;
            exec_cmd(line);
            if (msg_err && !first_err[0]) snprintf(first_err, sizeof first_err, "%s:%d: %s", paths[i], ln, msg);
        }
        fclose(f);
        if (first_err[0]) setmsg(1, "%s", first_err); else msg[0] = 0;
        return;   /* only the first config file found */
    }
}

static void on_signal(int sig) { got_signal = sig; }

static void idle_tasks(void) {
    time_t now = time(NULL);
    if (change_tick != swap_tick && now - last_change >= 1) swap_write();
    if (opt_autosave > 0 && modified && filename[0] && now - last_change >= 2 && now - last_autosave >= opt_autosave) {
        if (do_write(NULL)) setmsg(0, "autosaved %s", filename);   /* on failure the error stays visible */
        last_autosave = now;
    }
}

static void run(void) {
    if (g_argc > 1 && (!strcmp(g_argv[1], "-h") || !strcmp(g_argv[1], "--help"))) { usage(); return; }
    wb = wb_new();
    wb_add_sheet(wb, "Sheet1", -1);
    if (g_argc > 1) {
        struct stat st;
        snprintf(filename, sizeof filename, "%s", g_argv[1]);
        if (stat(filename, &st) == 0) {
            char err[512];
            Workbook *nw = wb_load(filename, err, sizeof err);
            if (!nw) { fprintf(stderr, "vimxel: %s\n", err); exit(1); }
            wb_free(wb);
            wb = nw;
            setmsg(0, "\"%s\" %d tab%s", filename, wb->n, wb->n == 1 ? "" : "s");
        } else setmsg(0, "\"%s\" [New]", filename);
    } else {
        setmsg(0, "vimxel - press F1 or :help for keys");
    }
    make_swap_path();
    last_autosave = time(NULL);

    initscr();
    raw();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    set_escdelay(25);
    static const short dfg[P_NGROUPS] = { 0, COLOR_CYAN, COLOR_BLACK, COLOR_BLACK, COLOR_WHITE, COLOR_RED, COLOR_BLACK,
                                          COLOR_BLACK, COLOR_BLACK, COLOR_BLACK, COLOR_CYAN, COLOR_BLACK };
    static const short dbg[P_NGROUPS] = { 0, -1, COLOR_CYAN, COLOR_YELLOW, COLOR_BLUE, -1, COLOR_GREEN,
                                          COLOR_CYAN, COLOR_GREEN, COLOR_MAGENTA, -1, COLOR_MAGENTA };
    memcpy(grp_fg, dfg, sizeof dfg);
    memcpy(grp_bg, dbg, sizeof dbg);
    if (has_colors()) {
        colors = 1;
        start_color();
        use_default_colors();
        init_group_pairs();
        if (COLOR_PAIRS >= P_STYLE + 81) {
            style_pairs = 1;
            for (int f = 0; f < 9; f++)
                for (int b = 0; b < 9; b++)
                    init_pair((short)(P_STYLE + f * 9 + b), (short)(f ? f - 1 : -1), (short)(b ? b - 1 : -1));
        }
    }
    {
        char keep[512];
        int kerr = msg_err;
        snprintf(keep, sizeof keep, "%s", msg);
        load_rc();
        if (!msg[0]) { snprintf(msg, sizeof msg, "%s", keep); msg_err = kerr; }
    }
    apply_mouse();
    signal(SIGHUP, on_signal);
    signal(SIGTERM, on_signal);
    timeout(1000);

    if (swap_prompt() < 0) quit = 1;

    while (!quit) {
        if (got_signal) { swap_write(); break; }
        if (kq_len) {
            int k = kq[0];
            memmove(kq, kq + 1, (size_t)--kq_len * sizeof(int));
            handle_key(k);
            continue;
        }
        draw();
        wint_t ch;
        int rc = get_wch(&ch);
        if (rc == ERR) { idle_tasks(); continue; }
        int k = rc == KEY_CODE_YES ? FN((int)ch) : (int)ch;
        if (k == FN(KEY_MOUSE)) { handle_mouse(); continue; }
        if (k == CTRL('z')) {
            endwin();
            kill(getpid(), SIGTSTP);
            refresh();
            continue;
        }
        if ((mode == M_NORMAL || mode == M_VISUAL || mode == M_VLINE) && !pending) {
            int i;
            for (i = 0; i < nmaps; i++) if (maps[i].lhs == k) break;
            if (i < nmaps) { queue_front(maps[i].rhs, maps[i].n); continue; }
        }
        handle_key(k);
        if (change_tick - swap_tick > 50) swap_write();
    }
    if (opt_mouse) { printf("\033[?1002l"); fflush(stdout); }
    endwin();
    if (!got_signal && !keep_swap) swap_remove();
}

static void *app_thread(void *arg) { (void)arg; run(); return NULL; }

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    g_argc = argc;
    g_argv = argv;
    /* formulas evaluate recursively; a big stack lets long dependency chains work */
    pthread_attr_t at;
    pthread_t t;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, (size_t)512 << 20);
    if (pthread_create(&t, &at, app_thread, NULL) != 0) run();
    else pthread_join(t, NULL);
    return 0;
}
