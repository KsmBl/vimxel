/* Shared helpers for the zip+XML office formats (.xlsx, .ods). */
#ifndef ZIPXML_H
#define ZIPXML_H

#include "vimxel.h"

/* ---------- zip reading ---------- */

typedef struct { const unsigned char *d; size_t n; } Zip;
char *zip_get(const Zip *z, const char *name);   /* malloc'd, NUL-terminated; NULL if missing */

/* ---------- tiny XML scanner (namespace prefixes are stripped from names) ---------- */

enum { XT_END, XT_OPEN, XT_CLOSE, XT_EMPTY, XT_TEXT };

typedef struct { const char *p; } X;
typedef struct {
    int type, nlen, alen, tlen, cdata;
    const char *name, *attrs, *text;
} XTok;

int xml_next(X *x, XTok *t);
int tag_is(const XTok *t, const char *name);
int is_open(const XTok *t);                       /* <tag> or <tag/> */
void xml_decode(Buf *b, const char *s, int n, int xl_escapes);
void text_append(Buf *b, const XTok *t, int xl_escapes);
int xattr(const XTok *t, const char *name, char *out, size_t sz);
void xml_esc(Buf *b, const char *s);
void buf_reset(Buf *b);

/* ---------- colors ---------- */

extern const unsigned char vx_palette[9][3];      /* index 1..8 = our cell colors */
int nearest_color(const char *rgb);               /* "#RRGGBB", "RRGGBB" or "AARRGGBB" -> 1..8 */

/* would this text be read back as something other than text? (then it needs a leading ') */
int needs_quote(const char *s);

/* ---------- zip writing ---------- */

typedef struct { char *name; unsigned long crc, csize, usize, off; int method; } ZEnt;
typedef struct { Buf out; ZEnt *e; int n; unsigned dtime, ddate; } ZipW;

void zw_init(ZipW *z);
int zw_add(ZipW *z, const char *name, const char *data, int store);   /* store: no compression */
int zw_write(ZipW *z, const char *path, char *err, size_t errlen);    /* finish + write file */
void zw_free(ZipW *z);

#endif
