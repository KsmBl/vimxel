/* Minimal .xlsx (Office Open XML) import/export: zip via zlib + a tiny XML scanner. */
#define _GNU_SOURCE
#include "vimxel.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <zlib.h>

/* ======================= zip reading ======================= */

typedef struct { const unsigned char *d; size_t n; } Zip;

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static unsigned long rd32(const unsigned char *p) {
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

static char *zip_get(const Zip *z, const char *name) {
    if (z->n < 22) return NULL;
    size_t i = z->n - 22, stop = z->n > 65557 ? z->n - 65557 : 0;
    for (;;) {
        if (rd32(z->d + i) == 0x06054b50) break;
        if (i == stop) return NULL;
        i--;
    }
    unsigned long cnt = rd16(z->d + i + 10), p = rd32(z->d + i + 16);
    size_t want = strlen(name);
    for (unsigned long k = 0; k < cnt; k++) {
        if (p + 46 > z->n || rd32(z->d + p) != 0x02014b50) return NULL;
        unsigned method = rd16(z->d + p + 10);
        unsigned long csize = rd32(z->d + p + 20), usize = rd32(z->d + p + 24);
        unsigned nl = rd16(z->d + p + 28), el = rd16(z->d + p + 30), cl = rd16(z->d + p + 32);
        unsigned long lho = rd32(z->d + p + 42);
        if (p + 46 + nl > z->n) return NULL;
        if (nl == want && !strncasecmp((const char *)z->d + p + 46, name, nl)) {
            if (lho + 30 > z->n || rd32(z->d + lho) != 0x04034b50) return NULL;
            size_t data = lho + 30 + rd16(z->d + lho + 26) + rd16(z->d + lho + 28);
            if (data + csize > z->n || usize > (512UL << 20)) return NULL;
            char *out = xmalloc(usize + 1);
            if (method == 0 && csize == usize) {
                memcpy(out, z->d + data, usize);
            } else if (method == 8) {
                z_stream s;
                memset(&s, 0, sizeof s);
                if (inflateInit2(&s, -15) != Z_OK) { free(out); return NULL; }
                s.next_in = (Bytef *)(z->d + data);
                s.avail_in = (uInt)csize;
                s.next_out = (Bytef *)out;
                s.avail_out = (uInt)usize;
                int r = inflate(&s, Z_FINISH);
                usize = s.total_out;
                inflateEnd(&s);
                if (r != Z_STREAM_END) { free(out); return NULL; }
            } else { free(out); return NULL; }
            out[usize] = 0;
            return out;
        }
        p += 46 + nl + el + cl;
    }
    return NULL;
}

/* ======================= tiny XML scanner ======================= */

enum { XT_END, XT_OPEN, XT_CLOSE, XT_EMPTY, XT_TEXT };

typedef struct { const char *p; } X;
typedef struct {
    int type, nlen, alen, tlen, cdata;
    const char *name, *attrs, *text;
} XTok;

static int xml_next(X *x, XTok *t) {
    const char *p = x->p, *e;
    memset(t, 0, sizeof *t);
    for (;;) {
        if (!*p) { x->p = p; return t->type = XT_END; }
        if (*p != '<') {
            e = strchr(p, '<');
            if (!e) e = p + strlen(p);
            t->text = p; t->tlen = (int)(e - p);
            x->p = e;
            return t->type = XT_TEXT;
        }
        if (!strncmp(p, "<?", 2)) { e = strstr(p, "?>"); p = e ? e + 2 : p + strlen(p); continue; }
        if (!strncmp(p, "<!--", 4)) { e = strstr(p, "-->"); p = e ? e + 3 : p + strlen(p); continue; }
        if (!strncmp(p, "<![CDATA[", 9)) {
            const char *s = p + 9;
            e = strstr(s, "]]>");
            if (!e) e = s + strlen(s);
            t->text = s; t->tlen = (int)(e - s); t->cdata = 1;
            x->p = *e ? e + 3 : e;
            return t->type = XT_TEXT;
        }
        if (p[1] == '!') { e = strchr(p, '>'); p = e ? e + 1 : p + strlen(p); continue; }
        int close = p[1] == '/';
        const char *s = p + 1 + close, *n = s;
        while (*s && !isspace((unsigned char)*s) && *s != '>' && *s != '/') s++;
        const char *nend = s, *a = s;
        char q = 0;
        while (*s && (q || *s != '>')) {
            if (q) { if (*s == q) q = 0; }
            else if (*s == '"' || *s == '\'') q = *s;
            s++;
        }
        const char *aend = s;
        int empty = aend > a && aend[-1] == '/';
        if (empty) aend--;
        const char *colon = memchr(n, ':', (size_t)(nend - n));
        if (colon) n = colon + 1;
        t->name = n; t->nlen = (int)(nend - n);
        t->attrs = a; t->alen = (int)(aend - a);
        x->p = *s ? s + 1 : s;
        return t->type = close ? XT_CLOSE : empty ? XT_EMPTY : XT_OPEN;
    }
}

static int tag_is(const XTok *t, const char *name) {
    return (int)strlen(name) == t->nlen && !strncmp(t->name, name, t->nlen);
}
static int is_open(const XTok *t) { return t->type == XT_OPEN || t->type == XT_EMPTY; }

static void put_utf8(Buf *b, unsigned long cp) {
    char u[4];
    if (cp < 0x80) { u[0] = (char)cp; buf_putn(b, u, 1); }
    else if (cp < 0x800) { u[0] = (char)(0xC0 | cp >> 6); u[1] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 2); }
    else if (cp < 0x10000) { u[0] = (char)(0xE0 | cp >> 12); u[1] = (char)(0x80 | ((cp >> 6) & 63)); u[2] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 3); }
    else if (cp < 0x110000) { u[0] = (char)(0xF0 | cp >> 18); u[1] = (char)(0x80 | ((cp >> 12) & 63)); u[2] = (char)(0x80 | ((cp >> 6) & 63)); u[3] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 4); }
}

/* decodes &entities; and Excel's _xHHHH_ escapes */
static void xml_decode(Buf *b, const char *s, int n) {
    for (int i = 0; i < n; i++) {
        if (s[i] == '&') {
            const char *e = memchr(s + i, ';', (size_t)(n - i));
            if (e && e - (s + i) < 12) {
                const char *ent = s + i + 1;
                int el = (int)(e - ent);
                if (el == 3 && !strncmp(ent, "amp", 3)) buf_putc(b, '&');
                else if (el == 2 && !strncmp(ent, "lt", 2)) buf_putc(b, '<');
                else if (el == 2 && !strncmp(ent, "gt", 2)) buf_putc(b, '>');
                else if (el == 4 && !strncmp(ent, "quot", 4)) buf_putc(b, '"');
                else if (el == 4 && !strncmp(ent, "apos", 4)) buf_putc(b, '\'');
                else if (ent[0] == '#') put_utf8(b, ent[1] == 'x' || ent[1] == 'X' ? strtoul(ent + 2, NULL, 16) : strtoul(ent + 1, NULL, 10));
                else buf_putn(b, s + i, (size_t)(el + 2));
                i += el + 1;
                continue;
            }
        }
        if (s[i] == '_' && i + 6 < n && s[i + 1] == 'x' && s[i + 6] == '_' &&
            isxdigit((unsigned char)s[i + 2]) && isxdigit((unsigned char)s[i + 3]) &&
            isxdigit((unsigned char)s[i + 4]) && isxdigit((unsigned char)s[i + 5])) {
            char hex[5] = { s[i + 2], s[i + 3], s[i + 4], s[i + 5], 0 };
            put_utf8(b, strtoul(hex, NULL, 16));
            i += 6;
            continue;
        }
        buf_putc(b, s[i]);
    }
}

static void text_append(Buf *b, const XTok *t) {
    if (t->cdata) buf_putn(b, t->text, (size_t)t->tlen);
    else xml_decode(b, t->text, t->tlen);
}

static int xattr(const XTok *t, const char *name, char *out, size_t sz) {
    const char *p = t->attrs, *end = t->attrs + t->alen;
    size_t nl = strlen(name);
    while (p < end) {
        while (p < end && isspace((unsigned char)*p)) p++;
        const char *an = p;
        while (p < end && *p != '=' && !isspace((unsigned char)*p)) p++;
        const char *ane = p;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p != '=') break;
        p++;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || (*p != '"' && *p != '\'')) break;
        char q = *p++;
        const char *v = p;
        while (p < end && *p != q) p++;
        const char *ve = p;
        if (p < end) p++;
        const char *ln = memchr(an, ':', (size_t)(ane - an));
        ln = ln ? ln + 1 : an;
        if ((size_t)(ane - ln) == nl && !strncmp(ln, name, nl)) {
            Buf b = {0};
            xml_decode(&b, v, (int)(ve - v));
            snprintf(out, sz, "%s", b.d ? b.d : "");
            free(b.d);
            return 1;
        }
    }
    return 0;
}

static void buf_reset(Buf *b) { b->len = 0; if (b->d) b->d[0] = 0; }

/* ======================= colors ======================= */

static const unsigned char palette[9][3] = {
    {0, 0, 0}, {0, 0, 0}, {255, 0, 0}, {0, 160, 0}, {255, 255, 0},
    {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255},
};

static int nearest_color(const char *rgb) {
    size_t n = strlen(rgb);
    if (n < 6) return 0;
    unsigned long v = strtoul(rgb + n - 6, NULL, 16);
    int r = (int)(v >> 16 & 255), g = (int)(v >> 8 & 255), b = (int)(v & 255), best = 1;
    long bd = -1;
    for (int i = 1; i <= 8; i++) {
        long d = (long)(r - palette[i][0]) * (r - palette[i][0]) + (long)(g - palette[i][1]) * (g - palette[i][1]) +
                 (long)(b - palette[i][2]) * (b - palette[i][2]);
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

/* ======================= number formats ======================= */

static const char *builtin_fmt(int id) {
    switch (id) {
    case 1: return "0";
    case 2: return "0.00";
    case 3: case 37: case 38: return "#,##0";
    case 4: case 39: case 40: return "#,##0.00";
    case 9: return "0%";
    case 10: return "0.00%";
    case 14: return "date";
    case 15: return "date:%d-%b-%y";
    case 16: return "date:%d-%b";
    case 17: return "date:%b-%y";
    case 18: case 19: case 20: case 21: case 45: case 46: case 47: return "time";
    case 22: return "datetime";
    default: return NULL;
    }
}

/* Excel formatCode -> our spec (best effort) */
static char *from_excel(const char *code) {
    if (!strcasecmp(code, "General") || !strcmp(code, "@")) return NULL;
    int isdate = 0;
    char q = 0;
    for (const char *p = code; *p && (q || *p != ';'); p++) {
        if (*p == '"') { q = !q; continue; }
        if (q) continue;
        if (*p == '\\') { if (p[1]) p++; continue; }
        if (*p == '[') { while (*p && *p != ']') p++; if (!*p) break; continue; }
        char l = (char)tolower((unsigned char)*p);
        if (l == 'y' || l == 'd' || l == 'h' || l == 's') isdate = 1;
        if (l == 'e' && (p[1] == '+' || p[1] == '-')) return NULL;   /* scientific */
    }
    Buf b = {0};
    char prev = 0;
    const char *p = code;
    if (isdate) buf_puts(&b, "date:");
    while (*p && *p != ';') {
        char c = *p;
        if (c == '"') {
            p++;
            while (*p && *p != '"') { if (isdate && *p == '%') buf_putc(&b, '%'); buf_putc(&b, *p++); }
            if (*p) p++;
            continue;
        }
        if (c == '\\') { if (p[1]) { if (isdate && p[1] == '%') buf_putc(&b, '%'); buf_putc(&b, p[1]); p += 2; } else p++; continue; }
        if (c == '_' || c == '*') { p += p[1] ? 2 : 1; continue; }
        if (c == '[') {
            if (p[1] == '$') { p += 2; while (*p && *p != '-' && *p != ']') buf_putc(&b, *p++); }
            while (*p && *p != ']') p++;
            if (*p) p++;
            continue;
        }
        if (isdate) {
            char l = (char)tolower((unsigned char)c);
            if (strchr("ydmhs", l)) {
                int k = 0;
                while (tolower((unsigned char)p[k]) == l) k++;
                const char *nx = p + k;
                while (*nx && !isalpha((unsigned char)*nx)) nx++;
                if (l == 'y') buf_puts(&b, k >= 3 ? "%Y" : "%y");
                else if (l == 'd') buf_puts(&b, k >= 4 ? "%A" : k == 3 ? "%a" : "%d");
                else if (l == 'h') buf_puts(&b, "%H");
                else if (l == 's') buf_puts(&b, "%S");
                else if (prev == 'h' || tolower((unsigned char)*nx) == 's') buf_puts(&b, "%M");
                else buf_puts(&b, k >= 4 ? "%B" : k == 3 ? "%b" : "%m");
                prev = l;
                p += k;
                continue;
            }
            if (!strncasecmp(p, "AM/PM", 5)) { buf_puts(&b, "%p"); p += 5; continue; }
            if (c == '0' && prev == 's') { p++; continue; }   /* fractional seconds */
            if (c == '%') buf_putc(&b, '%');
            buf_putc(&b, c);
            p++;
            continue;
        }
        if (strchr("0#,.%", c)) buf_putc(&b, c);
        else if (c == '?') buf_putc(&b, '#');
        else buf_putc(&b, c);
        p++;
    }
    char *r = buf_take(&b);
    if (!strcmp(r, "date:%Y-%m-%d")) { free(r); return xstrdup("date"); }
    if (!fmt_valid(r) || !fmt_normalize(r)) { free(r); return NULL; }
    return r;
}

/* ======================= reading ======================= */

typedef struct { char **v; int n, cap; } StrList;

static void sl_push(StrList *l, char *s) {
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 256; l->v = xrealloc(l->v, (size_t)l->cap * sizeof(char *)); }
    l->v[l->n++] = s;
}

static void sl_free(StrList *l) {
    for (int i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
}

static StrList parse_sst(const char *xml) {
    StrList l = {0};
    if (!xml) return l;
    X x = { xml };
    XTok t;
    Buf b = {0};
    int in_si = 0, in_t = 0, rph = 0;
    while (xml_next(&x, &t) != XT_END) {
        if (tag_is(&t, "si")) {
            if (t.type == XT_OPEN) { in_si = 1; buf_reset(&b); }
            else if (t.type == XT_EMPTY) sl_push(&l, xstrdup(""));
            else if (t.type == XT_CLOSE) { in_si = 0; sl_push(&l, xstrdup(b.d ? b.d : "")); }
        } else if (tag_is(&t, "rPh")) {
            if (t.type == XT_OPEN) rph = 1; else if (t.type == XT_CLOSE) rph = 0;
        } else if (tag_is(&t, "t")) {
            if (t.type == XT_OPEN) in_t = 1; else if (t.type == XT_CLOSE) in_t = 0;
        } else if (t.type == XT_TEXT && in_si && in_t && !rph) {
            text_append(&b, &t);
        }
    }
    free(b.d);
    return l;
}

typedef struct { char *fmt; CellStyle st; } Xf;
typedef struct { Xf *v; int n; } Xfs;

static Xfs parse_styles(const char *xml) {
    Xfs out = {0};
    if (!xml) return out;
    struct { int id; char *fmt; } nf[256];
    int nnf = 0;
    CellStyle fonts[1024];
    unsigned char fills[1024];
    int nfont = 0, nfill = 0, in_fonts = 0, in_fills = 0, in_font = 0, in_fill = 0, solid = 0, in_xfs = 0;
    X x = { xml };
    XTok t;
    char v[256];
    while (xml_next(&x, &t) != XT_END) {
        if (tag_is(&t, "numFmt") && is_open(&t) && nnf < 256) {
            char code[256];
            if (xattr(&t, "numFmtId", v, sizeof v) && xattr(&t, "formatCode", code, sizeof code)) {
                nf[nnf].id = atoi(v);
                nf[nnf].fmt = from_excel(code);
                nnf++;
            }
        } else if (tag_is(&t, "fonts")) {
            in_fonts = t.type == XT_OPEN;
        } else if (tag_is(&t, "fills")) {
            in_fills = t.type == XT_OPEN;
        } else if (tag_is(&t, "cellXfs")) {
            in_xfs = t.type == XT_OPEN;
        } else if (in_fonts && tag_is(&t, "font")) {
            if (is_open(&t) && nfont < 1024) { memset(&fonts[nfont], 0, sizeof fonts[0]); nfont++; }
            in_font = t.type == XT_OPEN;
        } else if (in_font && nfont && is_open(&t) && (tag_is(&t, "b") || tag_is(&t, "i") || tag_is(&t, "u"))) {
            if (xattr(&t, "val", v, sizeof v) && (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "none"))) continue;
            fonts[nfont - 1].attr |= tag_is(&t, "b") ? ST_BOLD : tag_is(&t, "i") ? ST_ITALIC : ST_UNDERLINE;
        } else if (in_font && nfont && is_open(&t) && tag_is(&t, "color")) {
            if (xattr(&t, "rgb", v, sizeof v)) {
                int c = nearest_color(v);
                fonts[nfont - 1].fg = (unsigned char)(c == 1 ? 0 : c);   /* black text -> terminal default */
            }
        } else if (in_fills && tag_is(&t, "fill")) {
            if (is_open(&t) && nfill < 1024) fills[nfill++] = 0;
            in_fill = t.type == XT_OPEN;
            solid = 0;
        } else if (in_fill && is_open(&t) && tag_is(&t, "patternFill")) {
            solid = xattr(&t, "patternType", v, sizeof v) && !strcmp(v, "solid");
        } else if (in_fill && solid && nfill && is_open(&t) && tag_is(&t, "fgColor")) {
            if (xattr(&t, "rgb", v, sizeof v)) {
                int c = nearest_color(v);
                fills[nfill - 1] = (unsigned char)(c == 8 ? 0 : c);    /* white fill -> default */
            }
        } else if (in_xfs && is_open(&t) && tag_is(&t, "xf")) {
            Xf xf;
            memset(&xf, 0, sizeof xf);
            int id = xattr(&t, "numFmtId", v, sizeof v) ? atoi(v) : 0;
            const char *f = builtin_fmt(id);
            for (int i = 0; i < nnf; i++) if (nf[i].id == id) f = nf[i].fmt;
            xf.fmt = f ? xstrdup(f) : NULL;
            int fo = xattr(&t, "fontId", v, sizeof v) ? atoi(v) : 0;
            int fi = xattr(&t, "fillId", v, sizeof v) ? atoi(v) : 0;
            if (fo >= 0 && fo < nfont) { xf.st.attr = fonts[fo].attr; xf.st.fg = fonts[fo].fg; }
            if (fi >= 0 && fi < nfill) xf.st.bg = fills[fi];
            out.v = xrealloc(out.v, (size_t)(out.n + 1) * sizeof(Xf));
            out.v[out.n++] = xf;
        }
    }
    for (int i = 0; i < nnf; i++) free(nf[i].fmt);
    return out;
}

static void strip_xlfn(char *s) {
    static const char *pre[] = { "_xlfn.", "_xlws.", NULL };
    for (int k = 0; pre[k]; k++) {
        size_t n = strlen(pre[k]);
        char *p;
        while ((p = strstr(s, pre[k]))) memmove(p, p + n, strlen(p + n) + 1);
    }
}

/* would this string be read back as something other than text? */
static int needs_quote(const char *s) {
    double d;
    const char *st;
    return s[0] == '=' || s[0] == '\'' || parse_number(s, &d) || parse_date_literal(s, &d, &st) ||
           !strcasecmp(s, "TRUE") || !strcasecmp(s, "FALSE");
}

typedef struct { char *text; int r, c, si; } Shared;

static void parse_sheet(Sheet *s, const char *xml, StrList *sst, Xfs *xfs) {
    X x = { xml };
    XTok t;
    Shared *sh = NULL;
    int nsh = 0, row = -1, col = -1;
    int in_c = 0, in_f = 0, in_v = 0, in_is = 0, in_t = 0, rph = 0;
    int cr = 0, cc = 0, cs = -1, has_f = 0, f_shared = 0, f_master = 0, f_si = -1;
    char ctype[16] = "n", v[256];
    Buf fb = {0}, vb = {0}, ib = {0};

    while (xml_next(&x, &t) != XT_END) {
        if (!in_c) {
            if (is_open(&t) && tag_is(&t, "pane")) {
                if (xattr(&t, "state", v, sizeof v) && (!strcmp(v, "frozen") || !strcmp(v, "frozenSplit"))) {
                    if (xattr(&t, "xSplit", v, sizeof v)) s->fcol = (int)atof(v);
                    if (xattr(&t, "ySplit", v, sizeof v)) s->frow = (int)atof(v);
                }
            } else if (is_open(&t) && tag_is(&t, "col")) {
                char mn[16], mx[16], wd[32];
                if (xattr(&t, "min", mn, sizeof mn) && xattr(&t, "max", mx, sizeof mx) && xattr(&t, "width", wd, sizeof wd)) {
                    int a = atoi(mn) - 1, b = atoi(mx) - 1, w = (int)lround(atof(wd));
                    if (a >= 0 && b - a < 1024)
                        for (int c = a; c <= b; c++) set_col_width(s, c, w < 1 ? 1 : w);
                }
            } else if (is_open(&t) && tag_is(&t, "row")) {
                row = xattr(&t, "r", v, sizeof v) ? atoi(v) - 1 : row + 1;
                col = -1;
            } else if (is_open(&t) && tag_is(&t, "c")) {
                if (!(xattr(&t, "r", v, sizeof v) && parse_cell_ref(v, &cr, &cc))) { cr = row < 0 ? 0 : row; cc = col + 1; }
                col = cc;
                if (!xattr(&t, "t", ctype, sizeof ctype)) strcpy(ctype, "n");
                cs = xattr(&t, "s", v, sizeof v) ? atoi(v) : -1;
                buf_reset(&fb); buf_reset(&vb); buf_reset(&ib);
                has_f = f_shared = f_master = 0;
                f_si = -1;
                if (t.type == XT_OPEN) { in_c = 1; continue; }
                goto finish;   /* <c .../> carries only a style */
            }
            continue;
        }
        if (tag_is(&t, "f")) {
            if (is_open(&t)) {
                has_f = 1;
                f_shared = xattr(&t, "t", v, sizeof v) && !strcmp(v, "shared");
                f_si = xattr(&t, "si", v, sizeof v) ? atoi(v) : -1;
                f_master = xattr(&t, "ref", v, sizeof v);
                in_f = t.type == XT_OPEN;
            } else if (t.type == XT_CLOSE) in_f = 0;
            continue;
        }
        if (tag_is(&t, "v")) { in_v = t.type == XT_OPEN; continue; }
        if (tag_is(&t, "is")) { in_is = t.type == XT_OPEN; continue; }
        if (tag_is(&t, "rPh")) { rph = t.type == XT_OPEN; continue; }
        if (tag_is(&t, "t")) { in_t = t.type == XT_OPEN; continue; }
        if (t.type == XT_TEXT) {
            if (in_f) text_append(&fb, &t);
            else if (in_v) text_append(&vb, &t);
            else if (in_is && in_t && !rph) text_append(&ib, &t);
            continue;
        }
        if (t.type != XT_CLOSE || !tag_is(&t, "c")) continue;
        in_c = in_f = in_v = in_is = in_t = rph = 0;
    finish: {
            char *text = NULL;
            const char *vs = vb.d ? vb.d : "";
            if (has_f && fb.len) {
                Buf b = {0};
                buf_putc(&b, '=');
                buf_puts(&b, fb.d);
                text = buf_take(&b);
                strip_xlfn(text);
                if (f_shared && f_master && f_si >= 0) {
                    sh = xrealloc(sh, (size_t)(nsh + 1) * sizeof *sh);
                    sh[nsh].text = xstrdup(text); sh[nsh].r = cr; sh[nsh].c = cc; sh[nsh].si = f_si;
                    nsh++;
                }
            } else if (has_f && f_shared && f_si >= 0) {
                for (int i = 0; i < nsh; i++)
                    if (sh[i].si == f_si) { text = shift_formula(sh[i].text, cr - sh[i].r, cc - sh[i].c); break; }
            }
            if (!text) {
                const char *str = NULL;
                if (!strcmp(ctype, "s")) { int i = atoi(vs); if (vb.len && i >= 0 && i < sst->n) str = sst->v[i]; }
                else if (!strcmp(ctype, "inlineStr")) str = ib.d ? ib.d : "";
                else if (!strcmp(ctype, "str") || !strcmp(ctype, "e")) str = vs;
                else if (!strcmp(ctype, "b")) text = xstrdup(atoi(vs) ? "TRUE" : "FALSE");
                else if (vb.len) {
                    char num[64];
                    double d = strtod(vs, NULL);
                    snprintf(num, sizeof num, "%.15g", d);
                    text = xstrdup(num);
                }
                if (str && *str) {
                    Buf b = {0};
                    if (needs_quote(str) && strcmp(ctype, "e")) buf_putc(&b, '\'');
                    buf_puts(&b, str);
                    text = buf_take(&b);
                }
            }
            if (text) cell_set(s, cr, cc, text);
            free(text);
            if (cs >= 0 && cs < xfs->n) {
                if (xfs->v[cs].fmt) cell_set_fmt(s, cr, cc, xfs->v[cs].fmt);
                if (!style_empty(xfs->v[cs].st)) cell_set_style(s, cr, cc, xfs->v[cs].st);
            }
        }
    }
    for (int i = 0; i < nsh; i++) free(sh[i].text);
    free(sh);
    free(fb.d); free(vb.d); free(ib.d);
}

static int rel_target(const char *rels, const char *rid, char *out, size_t sz) {
    if (!rels) return 0;
    X x = { rels };
    XTok t;
    char id[128];
    while (xml_next(&x, &t) != XT_END)
        if (is_open(&t) && tag_is(&t, "Relationship") && xattr(&t, "Id", id, sizeof id) && !strcmp(id, rid))
            return xattr(&t, "Target", out, sz);
    return 0;
}

Workbook *xlsx_load(const char *path, char *err, size_t errlen) {
    size_t n;
    char *raw = read_file(path, &n, err, errlen);
    if (!raw) return NULL;
    Zip z = { (const unsigned char *)raw, n };
    char *wbx = zip_get(&z, "xl/workbook.xml");
    if (!wbx) { snprintf(err, errlen, "%s: not a readable .xlsx file", path); free(raw); return NULL; }
    char *rels = zip_get(&z, "xl/_rels/workbook.xml.rels");
    char *sstx = zip_get(&z, "xl/sharedStrings.xml");
    char *styx = zip_get(&z, "xl/styles.xml");
    StrList sst = parse_sst(sstx);
    Xfs xfs = parse_styles(styx);
    Workbook *w = wb_new();
    X x = { wbx };
    XTok t;
    int active = 0;
    while (xml_next(&x, &t) != XT_END) {
        char name[256], rid[128], target[512], full[600];
        if (is_open(&t) && tag_is(&t, "workbookView") && xattr(&t, "activeTab", name, sizeof name)) active = atoi(name);
        if (!(is_open(&t) && tag_is(&t, "sheet"))) continue;
        if (!xattr(&t, "name", name, sizeof name)) snprintf(name, sizeof name, "Sheet%d", w->n + 1);
        Sheet *s = wb_add_sheet(w, name, -1);
        if (xattr(&t, "id", rid, sizeof rid) && rel_target(rels, rid, target, sizeof target)) {
            if (target[0] == '/') snprintf(full, sizeof full, "%s", target + 1);
            else snprintf(full, sizeof full, "xl/%s", target);
            char *sx = zip_get(&z, full);
            if (sx) { parse_sheet(s, sx, &sst, &xfs); free(sx); }
        }
    }
    if (!w->n) wb_add_sheet(w, "Sheet1", -1);
    w->cur = active >= 0 && active < w->n ? active : 0;
    sl_free(&sst);
    for (int i = 0; i < xfs.n; i++) free(xfs.v[i].fmt);
    free(xfs.v);
    free(wbx); free(rels); free(sstx); free(styx); free(raw);
    calc_gen++;
    return w;
}

/* ======================= zip writing ======================= */

typedef struct { char *name; unsigned long crc, csize, usize, off; } ZEnt;
typedef struct { Buf out; ZEnt *e; int n; unsigned dtime, ddate; } ZipW;

static void wr16(Buf *b, unsigned v) { char c[2] = { (char)(v & 255), (char)(v >> 8 & 255) }; buf_putn(b, c, 2); }
static void wr32(Buf *b, unsigned long v) { wr16(b, (unsigned)(v & 0xffff)); wr16(b, (unsigned)(v >> 16 & 0xffff)); }

static int zw_add(ZipW *z, const char *name, const char *data) {
    size_t len = strlen(data);
    z_stream s;
    memset(&s, 0, sizeof s);
    if (deflateInit2(&s, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 0;
    uLong bound = deflateBound(&s, (uLong)len);
    unsigned char *cb = xmalloc(bound);
    s.next_in = (Bytef *)data;
    s.avail_in = (uInt)len;
    s.next_out = cb;
    s.avail_out = (uInt)bound;
    int r = deflate(&s, Z_FINISH);
    size_t clen = s.total_out;
    deflateEnd(&s);
    if (r != Z_STREAM_END) { free(cb); return 0; }
    z->e = xrealloc(z->e, (size_t)(z->n + 1) * sizeof(ZEnt));
    ZEnt *e = &z->e[z->n++];
    e->name = xstrdup(name);
    e->crc = crc32(0, (const Bytef *)data, (uInt)len);
    e->csize = clen;
    e->usize = len;
    e->off = z->out.len;
    Buf *b = &z->out;
    wr32(b, 0x04034b50); wr16(b, 20); wr16(b, 0x0800); wr16(b, 8);
    wr16(b, z->dtime); wr16(b, z->ddate);
    wr32(b, e->crc); wr32(b, e->csize); wr32(b, e->usize);
    wr16(b, (unsigned)strlen(name)); wr16(b, 0);
    buf_puts(b, name);
    buf_putn(b, (const char *)cb, clen);
    free(cb);
    return 1;
}

static void zw_finish(ZipW *z) {
    Buf *b = &z->out;
    unsigned long cd = b->len;
    for (int i = 0; i < z->n; i++) {
        ZEnt *e = &z->e[i];
        wr32(b, 0x02014b50); wr16(b, 20); wr16(b, 20); wr16(b, 0x0800); wr16(b, 8);
        wr16(b, z->dtime); wr16(b, z->ddate);
        wr32(b, e->crc); wr32(b, e->csize); wr32(b, e->usize);
        wr16(b, (unsigned)strlen(e->name)); wr16(b, 0); wr16(b, 0); wr16(b, 0); wr16(b, 0);
        wr32(b, 0); wr32(b, e->off);
        buf_puts(b, e->name);
    }
    unsigned long cdsize = b->len - cd;
    wr32(b, 0x06054b50); wr16(b, 0); wr16(b, 0);
    wr16(b, (unsigned)z->n); wr16(b, (unsigned)z->n);
    wr32(b, cdsize); wr32(b, cd); wr16(b, 0);
}

/* ======================= writing ======================= */

static void esc(Buf *b, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '&') buf_puts(b, "&amp;");
        else if (c == '<') buf_puts(b, "&lt;");
        else if (c == '>') buf_puts(b, "&gt;");
        else if (c == '"') buf_puts(b, "&quot;");
        else if (c < 32 && c != '\t' && c != '\n' && c != '\r') continue;
        else buf_putc(b, (char)c);
    }
}

typedef struct { char *fmt; CellStyle st; } StyKey;
typedef struct { StyKey *v; int n; } Styles;

static int sty_index(Styles *S, const char *fmt, CellStyle st) {
    if (!fmt && style_empty(st)) return 0;
    for (int i = 0; i < S->n; i++) {
        StyKey *k = &S->v[i];
        if (((!k->fmt && !fmt) || (k->fmt && fmt && !strcmp(k->fmt, fmt))) && !memcmp(&k->st, &st, sizeof st)) return i + 1;
    }
    S->v = xrealloc(S->v, (size_t)(S->n + 1) * sizeof(StyKey));
    S->v[S->n].fmt = fmt ? xstrdup(fmt) : NULL;
    S->v[S->n].st = st;
    return ++S->n;
}

static const char *xl_error(const char *e) {
    static const char *ok[] = { "#REF!", "#DIV/0!", "#VALUE!", "#NAME?", "#NUM!", "#N/A", NULL };
    for (int i = 0; ok[i]; i++) if (!strcmp(e, ok[i])) return e;
    return "#VALUE!";
}

static char *sheet_xml(Sheet *s, int selected, Styles *S) {
    Buf b = {0};
    buf_puts(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                 "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
                 "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">");
    buf_printf(&b, "<sheetViews><sheetView workbookViewId=\"0\"%s>", selected ? " tabSelected=\"1\"" : "");
    if (s->frow || s->fcol) {
        char cn[8];
        col_name(s->fcol, cn);
        const char *pane = s->frow && s->fcol ? "bottomRight" : s->frow ? "bottomLeft" : "topRight";
        buf_puts(&b, "<pane");
        if (s->fcol) buf_printf(&b, " xSplit=\"%d\"", s->fcol);
        if (s->frow) buf_printf(&b, " ySplit=\"%d\"", s->frow);
        buf_printf(&b, " topLeftCell=\"%s%d\" activePane=\"%s\" state=\"frozen\"/>", cn, s->frow + 1, pane);
    }
    buf_puts(&b, "</sheetView></sheetViews><sheetFormatPr defaultRowHeight=\"15\"/>");
    int anyw = 0;
    for (int c = 0; c < s->ncolw; c++) {
        if (s->colw[c] <= 0) continue;
        if (!anyw) { buf_puts(&b, "<cols>"); anyw = 1; }
        buf_printf(&b, "<col min=\"%d\" max=\"%d\" width=\"%d\" customWidth=\"1\"/>", c + 1, c + 1, s->colw[c]);
    }
    if (anyw) buf_puts(&b, "</cols>");
    buf_puts(&b, "<sheetData>");
    for (int r = 0; r < s->nrows; r++) {
        Row *row = &s->rows[r];
        int any = 0;
        for (int c = 0; c < row->n; c++) {
            Cell *x = &row->c[c];
            if (!cell_used(x)) continue;
            if (!any) { buf_printf(&b, "<row r=\"%d\">", r + 1); any = 1; }
            char cn[8];
            col_name(c, cn);
            int si = sty_index(S, cell_fmt(x), x->st);
            buf_printf(&b, "<c r=\"%s%d\"", cn, r + 1);
            if (si) buf_printf(&b, " s=\"%d\"", si);
            if (!x->text) { buf_puts(&b, "/>"); continue; }
            const Value *v = eval_cell(s, r, c);
            const char *type = v->type == V_STR ? (is_formula(x->text) ? "str" : "inlineStr")
                             : v->type == V_BOOL ? "b" : v->type == V_ERR ? "e" : NULL;
            if (type) buf_printf(&b, " t=\"%s\"", type);
            buf_putc(&b, '>');
            if (is_formula(x->text)) { buf_puts(&b, "<f>"); esc(&b, x->text + 1); buf_puts(&b, "</f>"); }
            switch (v->type) {
            case V_NUM: buf_printf(&b, "<v>%.17g</v>", v->num); break;
            case V_BOOL: buf_printf(&b, "<v>%d</v>", v->num != 0); break;
            case V_ERR: buf_printf(&b, "<v>%s</v>", xl_error(v->err)); break;
            case V_STR:
                if (is_formula(x->text)) { buf_puts(&b, "<v>"); esc(&b, v->str); buf_puts(&b, "</v>"); }
                else { buf_puts(&b, "<is><t xml:space=\"preserve\">"); esc(&b, v->str); buf_puts(&b, "</t></is>"); }
                break;
            default: if (is_formula(x->text)) buf_puts(&b, "<v>0</v>"); break;
            }
            buf_puts(&b, "</c>");
        }
        if (any) buf_puts(&b, "</row>");
    }
    buf_puts(&b, "</sheetData></worksheet>");
    return buf_take(&b);
}

static char *styles_xml(Styles *S) {
    Buf b = {0}, nf = {0}, fonts = {0}, fills = {0}, xfs = {0};
    int nnf = 0, nfont = 1, nfill = 2;
    struct { unsigned char attr, fg; } fk[1024];
    unsigned char bk[1024];
    int nfk = 0, nbk = 0;
    buf_puts(&fonts, "<font><sz val=\"11\"/><name val=\"Calibri\"/><family val=\"2\"/></font>");
    buf_puts(&fills, "<fill><patternFill patternType=\"none\"/></fill><fill><patternFill patternType=\"gray125\"/></fill>");
    buf_puts(&xfs, "<xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\"/>");
    for (int i = 0; i < S->n; i++) {
        StyKey *k = &S->v[i];
        char code[300];
        int numid = 0, fontid = 0, fillid = 0;
        if (fmt_to_excel(k->fmt, k->st.neg, code, sizeof code)) {
            numid = 164 + nnf++;
            buf_printf(&nf, "<numFmt numFmtId=\"%d\" formatCode=\"", numid);
            esc(&nf, code);
            buf_puts(&nf, "\"/>");
        }
        if (k->st.attr || k->st.fg) {
            int j;
            for (j = 0; j < nfk; j++) if (fk[j].attr == k->st.attr && fk[j].fg == k->st.fg) break;
            if (j == nfk && nfk < 1024) {
                fk[nfk].attr = k->st.attr; fk[nfk].fg = k->st.fg; nfk++;
                buf_puts(&fonts, "<font>");
                if (k->st.attr & ST_BOLD) buf_puts(&fonts, "<b/>");
                if (k->st.attr & ST_ITALIC) buf_puts(&fonts, "<i/>");
                if (k->st.attr & ST_UNDERLINE) buf_puts(&fonts, "<u/>");
                buf_puts(&fonts, "<sz val=\"11\"/>");
                if (k->st.fg) {
                    const unsigned char *p = palette[k->st.fg];
                    buf_printf(&fonts, "<color rgb=\"FF%02X%02X%02X\"/>", p[0], p[1], p[2]);
                }
                buf_puts(&fonts, "<name val=\"Calibri\"/><family val=\"2\"/></font>");
                nfont++;
            }
            fontid = j + 1;
        }
        if (k->st.bg) {
            int j;
            for (j = 0; j < nbk; j++) if (bk[j] == k->st.bg) break;
            if (j == nbk && nbk < 1024) {
                bk[nbk++] = k->st.bg;
                const unsigned char *p = palette[k->st.bg];
                buf_printf(&fills, "<fill><patternFill patternType=\"solid\"><fgColor rgb=\"FF%02X%02X%02X\"/>"
                                   "<bgColor indexed=\"64\"/></patternFill></fill>", p[0], p[1], p[2]);
                nfill++;
            }
            fillid = j + 2;
        }
        buf_printf(&xfs, "<xf numFmtId=\"%d\" fontId=\"%d\" fillId=\"%d\" borderId=\"0\" xfId=\"0\"%s%s%s/>",
                   numid, fontid, fillid, numid ? " applyNumberFormat=\"1\"" : "",
                   fontid ? " applyFont=\"1\"" : "", fillid ? " applyFill=\"1\"" : "");
    }
    buf_puts(&b, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                 "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">");
    if (nnf) buf_printf(&b, "<numFmts count=\"%d\">%s</numFmts>", nnf, nf.d);
    buf_printf(&b, "<fonts count=\"%d\">%s</fonts>", nfont, fonts.d);
    buf_printf(&b, "<fills count=\"%d\">%s</fills>", nfill, fills.d);
    buf_puts(&b, "<borders count=\"1\"><border><left/><right/><top/><bottom/><diagonal/></border></borders>"
                 "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\"/></cellStyleXfs>");
    buf_printf(&b, "<cellXfs count=\"%d\">%s</cellXfs>", S->n + 1, xfs.d);
    buf_puts(&b, "<cellStyles count=\"1\"><cellStyle name=\"Normal\" xfId=\"0\" builtinId=\"0\"/></cellStyles>"
                 "</styleSheet>");
    free(nf.d); free(fonts.d); free(fills.d); free(xfs.d);
    return buf_take(&b);
}

int xlsx_save(Workbook *w, const char *path, char *err, size_t errlen) {
    ZipW z;
    memset(&z, 0, sizeof z);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    z.dtime = (unsigned)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    z.ddate = (unsigned)((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);

    Styles S = {0};
    Buf ct = {0}, wbx = {0}, rels = {0};
    char name[64];
    int ok = 1;

    buf_puts(&ct, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                  "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
                  "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
                  "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
                  "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
                  "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>");
    buf_printf(&wbx, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                     "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
                     "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
                     "<bookViews><workbookView activeTab=\"%d\"/></bookViews><sheets>", w->cur);
    buf_puts(&rels, "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">");

    for (int i = 0; i < w->n && ok; i++) {
        buf_printf(&ct, "<Override PartName=\"/xl/worksheets/sheet%d.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>", i + 1);
        buf_puts(&wbx, "<sheet name=\"");
        esc(&wbx, w->sheets[i]->name);
        buf_printf(&wbx, "\" sheetId=\"%d\" r:id=\"rId%d\"/>", i + 1, i + 1);
        buf_printf(&rels, "<Relationship Id=\"rId%d\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet%d.xml\"/>", i + 1, i + 1);
        char *sx = sheet_xml(w->sheets[i], i == w->cur, &S);
        snprintf(name, sizeof name, "xl/worksheets/sheet%d.xml", i + 1);
        ok = zw_add(&z, name, sx);
        free(sx);
    }
    buf_puts(&ct, "</Types>");
    buf_puts(&wbx, "</sheets><calcPr calcId=\"191029\" fullCalcOnLoad=\"1\"/></workbook>");
    buf_printf(&rels, "<Relationship Id=\"rId%d\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/></Relationships>", w->n + 1);
    char *sty = styles_xml(&S);
    ok = ok && zw_add(&z, "[Content_Types].xml", ct.d)
            && zw_add(&z, "_rels/.rels",
                      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
                      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
                      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
                      "</Relationships>")
            && zw_add(&z, "xl/workbook.xml", wbx.d)
            && zw_add(&z, "xl/_rels/workbook.xml.rels", rels.d)
            && zw_add(&z, "xl/styles.xml", sty);
    free(sty); free(ct.d); free(wbx.d); free(rels.d);
    for (int i = 0; i < S.n; i++) free(S.v[i].fmt);
    free(S.v);
    if (ok) {
        zw_finish(&z);
        FILE *f = fopen(path, "wb");
        if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); ok = 0; }
        else {
            if (fwrite(z.out.d, 1, z.out.len, f) != z.out.len) ok = 0;
            if (fclose(f) != 0) ok = 0;
            if (!ok) snprintf(err, errlen, "%s: write error", path);
        }
    } else snprintf(err, errlen, "%s: compression failed", path);
    for (int i = 0; i < z.n; i++) free(z.e[i].name);
    free(z.e);
    free(z.out.d);
    return ok;
}
