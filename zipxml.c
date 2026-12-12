/* Zip reading/writing, a tiny XML scanner and other helpers shared by xlsx.c and ods.c. */
#define _GNU_SOURCE
#include "zipxml.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <zlib.h>

/* ======================= zip reading ======================= */

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static unsigned long rd32(const unsigned char *p) {
    return (unsigned long)p[0] | (unsigned long)p[1] << 8 | (unsigned long)p[2] << 16 | (unsigned long)p[3] << 24;
}

char *zip_get(const Zip *z, const char *name) {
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

int xml_next(X *x, XTok *t) {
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

int tag_is(const XTok *t, const char *name) {
    return (int)strlen(name) == t->nlen && !strncmp(t->name, name, t->nlen);
}
int is_open(const XTok *t) { return t->type == XT_OPEN || t->type == XT_EMPTY; }

static void put_utf8(Buf *b, unsigned long cp) {
    char u[4];
    if (cp < 0x80) { u[0] = (char)cp; buf_putn(b, u, 1); }
    else if (cp < 0x800) { u[0] = (char)(0xC0 | cp >> 6); u[1] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 2); }
    else if (cp < 0x10000) { u[0] = (char)(0xE0 | cp >> 12); u[1] = (char)(0x80 | ((cp >> 6) & 63)); u[2] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 3); }
    else if (cp < 0x110000) { u[0] = (char)(0xF0 | cp >> 18); u[1] = (char)(0x80 | ((cp >> 12) & 63)); u[2] = (char)(0x80 | ((cp >> 6) & 63)); u[3] = (char)(0x80 | (cp & 63)); buf_putn(b, u, 4); }
}

/* decodes &entities; and, for xlsx, Excel's _xHHHH_ escapes */
void xml_decode(Buf *b, const char *s, int n, int xl) {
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
        if (xl && s[i] == '_' && i + 6 < n && s[i + 1] == 'x' && s[i + 6] == '_' &&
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

void text_append(Buf *b, const XTok *t, int xl) {
    if (t->cdata) buf_putn(b, t->text, (size_t)t->tlen);
    else xml_decode(b, t->text, t->tlen, xl);
}

int xattr(const XTok *t, const char *name, char *out, size_t sz) {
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
            xml_decode(&b, v, (int)(ve - v), 0);
            snprintf(out, sz, "%s", b.d ? b.d : "");
            free(b.d);
            return 1;
        }
    }
    return 0;
}

void buf_reset(Buf *b) { b->len = 0; if (b->d) b->d[0] = 0; }

/* ======================= colors ======================= */

const unsigned char vx_palette[9][3] = {
    {0, 0, 0}, {0, 0, 0}, {255, 0, 0}, {0, 160, 0}, {255, 255, 0},
    {0, 0, 255}, {255, 0, 255}, {0, 255, 255}, {255, 255, 255},
};

int nearest_color(const char *rgb) {
    if (*rgb == '#') rgb++;
    size_t n = strlen(rgb);
    if (n < 6) return 0;
    unsigned long v = strtoul(rgb + n - 6, NULL, 16);
    int r = (int)(v >> 16 & 255), g = (int)(v >> 8 & 255), b = (int)(v & 255), best = 1;
    long bd = -1;
    for (int i = 1; i <= 8; i++) {
        long d = (long)(r - vx_palette[i][0]) * (r - vx_palette[i][0]) + (long)(g - vx_palette[i][1]) * (g - vx_palette[i][1]) +
                 (long)(b - vx_palette[i][2]) * (b - vx_palette[i][2]);
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

/* would this string be read back as something other than text? */
int needs_quote(const char *s) {
    double d;
    const char *st;
    return s[0] == '=' || s[0] == '\'' || parse_number(s, &d) || parse_date_literal(s, &d, &st) ||
           !strcasecmp(s, "TRUE") || !strcasecmp(s, "FALSE");
}

/* ======================= zip writing ======================= */

static void wr16(Buf *b, unsigned v) { char c[2] = { (char)(v & 255), (char)(v >> 8 & 255) }; buf_putn(b, c, 2); }
static void wr32(Buf *b, unsigned long v) { wr16(b, (unsigned)(v & 0xffff)); wr16(b, (unsigned)(v >> 16 & 0xffff)); }

void zw_init(ZipW *z) {
    memset(z, 0, sizeof *z);
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    z->dtime = (unsigned)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    z->ddate = (unsigned)((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
}

int zw_add(ZipW *z, const char *name, const char *data, int store) {
    size_t len = strlen(data), clen = len;
    unsigned char *cb = NULL;
    if (!store) {
        z_stream s;
        memset(&s, 0, sizeof s);
        if (deflateInit2(&s, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) return 0;
        uLong bound = deflateBound(&s, (uLong)len);
        cb = xmalloc(bound);
        s.next_in = (Bytef *)data;
        s.avail_in = (uInt)len;
        s.next_out = cb;
        s.avail_out = (uInt)bound;
        int r = deflate(&s, Z_FINISH);
        clen = s.total_out;
        deflateEnd(&s);
        if (r != Z_STREAM_END) { free(cb); return 0; }
    }
    z->e = xrealloc(z->e, (size_t)(z->n + 1) * sizeof(ZEnt));
    ZEnt *e = &z->e[z->n++];
    e->name = xstrdup(name);
    e->crc = crc32(0, (const Bytef *)data, (uInt)len);
    e->csize = clen;
    e->usize = len;
    e->off = z->out.len;
    e->method = store ? 0 : 8;
    Buf *b = &z->out;
    wr32(b, 0x04034b50); wr16(b, store ? 10 : 20); wr16(b, 0x0800); wr16(b, (unsigned)e->method);
    wr16(b, z->dtime); wr16(b, z->ddate);
    wr32(b, e->crc); wr32(b, e->csize); wr32(b, e->usize);
    wr16(b, (unsigned)strlen(name)); wr16(b, 0);
    buf_puts(b, name);
    if (store) buf_putn(b, data, len);
    else buf_putn(b, (const char *)cb, clen);
    free(cb);
    return 1;
}

static void zw_finish(ZipW *z) {
    Buf *b = &z->out;
    unsigned long cd = b->len;
    for (int i = 0; i < z->n; i++) {
        ZEnt *e = &z->e[i];
        wr32(b, 0x02014b50); wr16(b, 20); wr16(b, e->method ? 20 : 10); wr16(b, 0x0800); wr16(b, (unsigned)e->method);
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

void zw_free(ZipW *z) {
    for (int i = 0; i < z->n; i++) free(z->e[i].name);
    free(z->e);
    free(z->out.d);
    memset(z, 0, sizeof *z);
}

int zw_write(ZipW *z, const char *path, char *err, size_t errlen) {
    zw_finish(z);
    FILE *f = fopen(path, "wb");
    if (!f) { snprintf(err, errlen, "%s: %s", path, strerror(errno)); return 0; }
    int ok = fwrite(z->out.d, 1, z->out.len, f) == z->out.len;
    if (fclose(f) != 0) ok = 0;
    if (!ok) snprintf(err, errlen, "%s: write error", path);
    return ok;
}

void xml_esc(Buf *b, const char *s) {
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
