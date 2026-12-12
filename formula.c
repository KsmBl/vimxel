#define _GNU_SOURCE
#include "vimxel.h"

#include <ctype.h>
#include <fnmatch.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_DEPTH 100000
#define MAX_ARGS  64

/* ---------- values ---------- */

void val_free(Value *v) {
    if (v->type == V_STR) free(v->str);
    v->str = NULL;
    v->type = V_EMPTY;
}

Value val_copy(const Value *src) {
    Value v = *src;
    if (v.type == V_STR) v.str = xstrdup(src->str ? src->str : "");
    return v;
}

static Value vnum(double d) {
    Value v = {0};
    if (isnan(d) || isinf(d)) { v.type = V_ERR; v.err = "#NUM!"; return v; }
    v.type = V_NUM;
    v.num = d;
    return v;
}
static Value vbool(int b) { Value v = {0}; v.type = V_BOOL; v.num = b ? 1 : 0; return v; }
static Value verr(const char *e) { Value v = {0}; v.type = V_ERR; v.err = e; return v; }
static Value vstr(char *s) { Value v = {0}; v.type = V_STR; v.str = s; return v; }

int is_formula(const char *t) { return t && t[0] == '=' && t[1]; }

int parse_number(const char *s, double *out) {
    while (isspace((unsigned char)*s)) s++;
    const char *q = s;
    if (*q == '+' || *q == '-') q++;
    if (!isdigit((unsigned char)*q) && !(*q == '.' && isdigit((unsigned char)q[1]))) return 0;
    for (const char *t = q; *t && !isspace((unsigned char)*t) && *t != '%'; t++)
        if (!isdigit((unsigned char)*t) && !strchr(".eE+-", *t)) return 0;
    char *end;
    double d = strtod(s, &end);
    if (end == s) return 0;
    while (isspace((unsigned char)*end)) end++;
    if (*end == '%') { d /= 100; end++; while (isspace((unsigned char)*end)) end++; }
    if (*end || isnan(d) || isinf(d)) return 0;
    *out = d;
    return 1;
}

static void num_str(double d, char *buf, size_t n) {
    snprintf(buf, n, "%.15g", d);
    if (!strcmp(buf, "-0")) snprintf(buf, n, "0");
}

/* consumes v; returns malloc'd string */
static char *to_str(Value *v) {
    char tmp[64];
    switch (v->type) {
    case V_STR: { char *s = v->str; v->str = NULL; v->type = V_EMPTY; return s; }
    case V_NUM: num_str(v->num, tmp, sizeof tmp); return xstrdup(tmp);
    case V_BOOL: return xstrdup(v->num ? "TRUE" : "FALSE");
    case V_ERR: return xstrdup(v->err);
    default: return xstrdup("");
    }
}

/* consumes v; on failure *err receives the error */
static int to_num(Value *v, double *d, Value *err) {
    switch (v->type) {
    case V_EMPTY: *d = 0; return 1;
    case V_NUM: case V_BOOL: *d = v->num; return 1;
    case V_STR: {
        int ok = parse_number(v->str, d);
        val_free(v);
        if (!ok) { *err = verr("#VALUE!"); return 0; }
        return 1;
    }
    default: *err = *v; return 0;
    }
}

static int truthy(const Value *v, int *out, Value *err) {
    switch (v->type) {
    case V_EMPTY: *out = 0; return 1;
    case V_NUM: case V_BOOL: *out = v->num != 0; return 1;
    case V_STR:
        if (!strcasecmp(v->str, "TRUE")) { *out = 1; return 1; }
        if (!strcasecmp(v->str, "FALSE")) { *out = 0; return 1; }
        *err = verr("#VALUE!");
        return 0;
    default: *err = *v; return 0;
    }
}

int value_cmp(const Value *a, const Value *b) {
    int an = a->type == V_NUM || a->type == V_BOOL || a->type == V_EMPTY;
    int bn = b->type == V_NUM || b->type == V_BOOL || b->type == V_EMPTY;
    if (a->type == V_EMPTY && b->type == V_STR) return strcasecmp("", b->str);
    if (b->type == V_EMPTY && a->type == V_STR) return strcasecmp(a->str, "");
    if (an && bn) {
        double x = a->type == V_EMPTY ? 0 : a->num, y = b->type == V_EMPTY ? 0 : b->num;
        return (x > y) - (x < y);
    }
    if (a->type == V_STR && b->type == V_STR) return strcasecmp(a->str, b->str);
    if (a->type == V_ERR || b->type == V_ERR) return (a->type == V_ERR) - (b->type == V_ERR);
    return an ? -1 : 1;  /* numbers sort before text */
}

/* ---------- display ---------- */

static void fmt_num(double d, int w, char *out, size_t sz) {
    if (w < 1) w = 1;
    if (d == 0) { snprintf(out, sz, "0"); return; }
    for (int prec = 15; prec >= 1; prec--) {
        snprintf(out, sz, "%.*g", prec, d);
        if ((int)strlen(out) <= w) return;
    }
    int n = w < (int)sz - 1 ? w : (int)sz - 1;
    memset(out, '#', n);
    out[n] = 0;
}

/* ---------- dates ---------- */

static long days_from_civil(long y, unsigned m, unsigned d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

static void civil_from_days(long z, int *y, int *m, int *d) {
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long yy = (long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned dd = doy - (153 * mp + 2) / 5 + 1;
    unsigned mm = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yy + (mm <= 2));
    *m = (int)mm;
    *d = (int)dd;
}

#define SERIAL_1970 25569   /* Excel serial of 1970-01-01 */

double date_serial(int y, int m, int d) {
    y += (int)floor((m - 1) / 12.0);
    m = ((m - 1) % 12 + 12) % 12 + 1;
    return (double)(days_from_civil(y, (unsigned)m, 1) + (d - 1) + SERIAL_1970);
}

void serial_ymd(double serial, int *y, int *m, int *d) {
    civil_from_days((long)floor(serial) - SERIAL_1970, y, m, d);
}

void format_date(double serial, const char *strf, char *out, size_t sz) {
    if (!(serial > -600000 && serial < 3000000)) { snprintf(out, sz, "#DATE!"); return; }
    double days = floor(serial);
    long secs = lround((serial - days) * 86400);
    if (secs >= 86400) { days++; secs -= 86400; }
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    int y, m, d;
    serial_ymd(days, &y, &m, &d);
    tm.tm_year = y - 1900;
    tm.tm_mon = m - 1;
    tm.tm_mday = d;
    tm.tm_hour = (int)(secs / 3600);
    tm.tm_min = (int)(secs / 60 % 60);
    tm.tm_sec = (int)(secs % 60);
    long z = (long)days - SERIAL_1970;
    tm.tm_wday = (int)(((z % 7) + 11) % 7);   /* 1970-01-01 was a Thursday */
    tm.tm_yday = (int)(days - date_serial(y, 1, 1));
    if (!strftime(out, sz, strf, &tm)) out[0] = 0;
}

static int valid_ymd(int y, int m, int d) {
    if (m < 1 || m > 12 || d < 1 || d > 31 || y < 1 || y > 9999) return 0;
    int yy, mm, dd;
    serial_ymd(date_serial(y, m, d), &yy, &mm, &dd);
    return yy == y && mm == m && dd == d;
}

/* "2026-11-29", "2026-11-29 14:30", "29.11.2026" */
int parse_date_literal(const char *s, double *serial, const char **style) {
    int y, m, d, hh = 0, mi = 0, n = 0;
    while (isspace((unsigned char)*s)) s++;
    if (!isdigit((unsigned char)*s)) return 0;
    if (sscanf(s, "%4d-%2d-%2d%n", &y, &m, &d, &n) == 3 && n == 10) {
        const char *rest = s + n;
        int n2 = 0;
        if (*rest == ' ' && sscanf(rest, " %2d:%2d%n", &hh, &mi, &n2) == 2) {
            rest += n2;
            if (hh > 23 || mi > 59) return 0;
            if (style) *style = "datetime";
        } else if (style) *style = "date";
        while (isspace((unsigned char)*rest)) rest++;
        if (*rest || !valid_ymd(y, m, d)) return 0;
    } else if (sscanf(s, "%2d.%2d.%4d%n", &d, &m, &y, &n) == 3 && n >= 8 && n <= 10 && y >= 1000) {
        const char *rest = s + n;
        while (isspace((unsigned char)*rest)) rest++;
        if (*rest || !valid_ymd(y, m, d)) return 0;
        if (style) *style = "date:%d.%m.%Y";
    } else return 0;
    *serial = date_serial(y, m, d) + (hh * 60 + mi) / 1440.0;
    return 1;
}

/* ---------- number formats ---------- */

typedef FmtInfo Fmt;

const char *fmt_normalize(const char *f) {
    if (!f || !*f || !strcasecmp(f, "general") || !strcasecmp(f, "none")) return NULL;
    if (!strcmp(f, "%") || !strcasecmp(f, "pct")) return "0%";
    if (!strcmp(f, "\xe2\x82\xac") || !strcasecmp(f, "eur")) return "#,##0.00 \xe2\x82\xac";
    if (!strcmp(f, "$") || !strcasecmp(f, "usd")) return "$#,##0.00";
    if (!strcmp(f, ",")) return "#,##0.00";
    if (!strcasecmp(f, "int")) return "#,##0";
    return f;
}

static int fmt_parse(const char *f, Fmt *x) {
    memset(x, 0, sizeof *x);
    if (!f) return 0;
    if (!strcmp(f, "date")) { x->kind = 2; x->strf = "%Y-%m-%d"; return 1; }
    if (!strncmp(f, "date:", 5) && f[5]) { x->kind = 2; x->strf = f + 5; return 1; }
    if (!strcmp(f, "time")) { x->kind = 2; x->strf = "%H:%M"; return 1; }
    if (!strcmp(f, "datetime")) { x->kind = 2; x->strf = "%Y-%m-%d %H:%M"; return 1; }
    size_t i = strcspn(f, "0#");
    if (!f[i] || i >= sizeof x->prefix) return 0;
    memcpy(x->prefix, f, i);
    size_t j = i;
    int after_dot = 0;
    while (f[j] && strchr("0#,.", f[j])) {
        if (f[j] == '.') { if (after_dot) return 0; after_dot = 1; }
        else if (f[j] == ',') { if (!after_dot) x->thou = 1; }
        else if (after_dot) x->dec++;
        j++;
    }
    if (f[j] == '%') { x->pct = 1; j++; }
    if (strlen(f + j) >= sizeof x->suffix || strpbrk(f + j, "0#")) return 0;
    strcpy(x->suffix, f + j);
    if (x->dec > 15) x->dec = 15;
    x->kind = 1;
    return 1;
}

int fmt_info(const char *f, FmtInfo *fi) {
    return fmt_parse(fmt_normalize(f), fi);
}

int fmt_valid(const char *f) {
    Fmt x;
    const char *n = fmt_normalize(f);
    return !n || fmt_parse(n, &x);
}

static void fmt_apply(double d, const Fmt *f, char *out, size_t sz) {
    if (f->kind == 2) { format_date(d, f->strf, out, sz); return; }
    if (f->pct) d *= 100;
    char num[400], grp[540];
    snprintf(num, sizeof num, "%.*f", f->dec, fabs(d));
    int neg = d < 0 && strspn(num, "0.") != strlen(num);
    const char *p = num;
    if (f->thou) {
        size_t il = strcspn(num, ".");
        size_t k = 0;
        for (size_t i = 0; i < il; i++) {
            if (i && (il - i) % 3 == 0) grp[k++] = ',';
            grp[k++] = num[i];
        }
        strcpy(grp + k, num + il);
        p = grp;
    }
    snprintf(out, sz, "%s%s%s%s%s", neg ? "-" : "", f->prefix, p, f->pct ? "%" : "", f->suffix);
}

static void xl_lit(Buf *b, const char *s) {
    if (!*s) return;
    int plain = 1;
    for (const char *p = s; *p; p++) if (!strchr("$-+() ", *p)) plain = 0;
    if (plain) { buf_puts(b, s); return; }
    buf_putc(b, '"');
    for (const char *p = s; *p; p++) if (*p != '"') buf_putc(b, *p);
    buf_putc(b, '"');
}

/* our format spec (+ optional negative color 1..8) -> Excel formatCode; 0 = General */
int fmt_to_excel(const char *fmt, int neg, char *out, size_t sz) {
    static const char *colors[] = { NULL, "Black", "Red", "Green", "Yellow", "Blue", "Magenta", "Cyan", "White" };
    Buf b = {0};
    Fmt f;
    const char *n = fmt_normalize(fmt);
    int ok = n && fmt_parse(n, &f);
    if (!ok) {
        if (!neg) { out[0] = 0; return 0; }
        buf_puts(&b, "General");
    } else if (f.kind == 2) {
        for (const char *p = f.strf; *p; p++) {
            if (*p == '%' && p[1]) {
                p++;
                switch (*p) {
                case 'Y': buf_puts(&b, "yyyy"); break;
                case 'y': buf_puts(&b, "yy"); break;
                case 'm': buf_puts(&b, "mm"); break;
                case 'd': buf_puts(&b, "dd"); break;
                case 'e': buf_puts(&b, "d"); break;
                case 'b': case 'h': buf_puts(&b, "mmm"); break;
                case 'B': buf_puts(&b, "mmmm"); break;
                case 'a': buf_puts(&b, "ddd"); break;
                case 'A': buf_puts(&b, "dddd"); break;
                case 'H': buf_puts(&b, "hh"); break;
                case 'M': buf_puts(&b, "mm"); break;
                case 'S': buf_puts(&b, "ss"); break;
                case 'p': buf_puts(&b, "AM/PM"); break;
                case 'F': buf_puts(&b, "yyyy-mm-dd"); break;
                case 'R': buf_puts(&b, "hh:mm"); break;
                case 'T': buf_puts(&b, "hh:mm:ss"); break;
                default: buf_putc(&b, '\\'); buf_putc(&b, *p);
                }
            } else if (strchr("-/:., ", *p)) buf_putc(&b, *p);
            else { buf_putc(&b, '\\'); buf_putc(&b, *p); }
        }
        neg = 0;
    } else {
        xl_lit(&b, f.prefix);
        buf_puts(&b, f.thou ? "#,##0" : "0");
        if (f.dec) { buf_putc(&b, '.'); for (int i = 0; i < f.dec; i++) buf_putc(&b, '0'); }
        if (f.pct) buf_putc(&b, '%');
        xl_lit(&b, f.suffix);
    }
    if (neg >= 1 && neg <= 8) {
        char *base = xstrdup(b.d);
        buf_printf(&b, ";[%s]-%s", colors[neg], base);
        free(base);
    }
    snprintf(out, sz, "%s", b.d);
    free(b.d);
    return 1;
}

static size_t u8len(const char *s);

const char *cell_fmt(const Cell *c) {
    if (c->fmt) return fmt_normalize(c->fmt);
    if (!c->text) return NULL;
    const char *style;
    double d;
    if (c->text[0] != '=' && parse_date_literal(c->text, &d, &style)) return style;
    if (!strncasecmp(c->text, "=DATE(", 6) || !strncasecmp(c->text, "=TODAY(", 7)) return "date";
    if (!strncasecmp(c->text, "=NOW(", 5)) return "datetime";
    return NULL;
}

/* align: -1 left, 0 center, 1 right */
void format_value(const Value *v, const char *fmt, int w, char *out, size_t sz, int *align) {
    Fmt f;
    if (v->type == V_NUM && fmt && fmt_parse(fmt, &f)) {
        *align = 1;
        fmt_apply(v->num, &f, out, sz);
        if ((int)u8len(out) > w) {
            int n = w < (int)sz - 1 ? w : (int)sz - 1;
            memset(out, '#', n);
            out[n] = 0;
        }
        return;
    }
    switch (v->type) {
    case V_NUM: *align = 1; fmt_num(v->num, w, out, sz); break;
    case V_STR: *align = -1; snprintf(out, sz, "%s", v->str); break;
    case V_BOOL: *align = 0; snprintf(out, sz, "%s", v->num ? "TRUE" : "FALSE"); break;
    case V_ERR: *align = 0; snprintf(out, sz, "%s", v->err); break;
    default: *align = -1; out[0] = 0;
    }
}

void format_plain(const Value *v, char *out, size_t sz) {
    switch (v->type) {
    case V_NUM: num_str(v->num, out, sz); break;
    case V_STR: snprintf(out, sz, "%s", v->str); break;
    case V_BOOL: snprintf(out, sz, "%s", v->num ? "TRUE" : "FALSE"); break;
    case V_ERR: snprintf(out, sz, "%s", v->err); break;
    default: out[0] = 0;
    }
}

/* ---------- references ---------- */

void col_name(int c, char *out) {
    char tmp[8];
    int n = 0;
    c++;
    while (c > 0 && n < 7) { tmp[n++] = 'A' + (c - 1) % 26; c = (c - 1) / 26; }
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

static int scan_ref_plain(const char *s, RefTok *t) {
    int i = 0, c = 0, nl = 0, nd = 0;
    long r = 0;
    t->absc = t->absr = 0;
    if (s[i] == '$') { t->absc = 1; i++; }
    while (isalpha((unsigned char)s[i]) && nl < 4) { c = c * 26 + (toupper((unsigned char)s[i]) - 'A' + 1); i++; nl++; }
    if (nl == 0 || nl > 3) return 0;
    if (s[i] == '$') { t->absr = 1; i++; }
    if (!isdigit((unsigned char)s[i])) return 0;
    while (isdigit((unsigned char)s[i])) { r = r * 10 + (s[i] - '0'); i++; if (++nd > 7) return 0; }
    if (isalnum((unsigned char)s[i]) || s[i] == '_' || s[i] == '(' || s[i] == '!') return 0;
    if (r < 1 || r > VX_MAX_ROWS || c > VX_MAX_COLS) return 0;
    t->col = c - 1;
    t->row = (int)r - 1;
    return i;
}

static int ident_char(char ch) { return isalnum((unsigned char)ch) || ch == '_' || ch == '.'; }

/* [Sheet!]A1 or 'Sheet name'!A1 */
static int scan_ref_full(const char *s, RefTok *t) {
    int i = 0;
    t->has_sheet = 0;
    t->sheet[0] = 0;
    if (s[0] == '\'') {
        int j = 1, k = 0;
        for (;;) {
            if (!s[j]) return 0;
            if (s[j] == '\'') {
                if (s[j + 1] == '\'') { if (k < VX_NAME_LEN - 1) t->sheet[k++] = '\''; j += 2; continue; }
                break;
            }
            if (k < VX_NAME_LEN - 1) t->sheet[k++] = s[j];
            j++;
        }
        t->sheet[k] = 0;
        j++;
        if (s[j] != '!') return 0;
        i = j + 1;
        t->has_sheet = 1;
    } else {
        int j = 0;
        while (ident_char(s[j])) j++;
        if (j > 0 && s[j] == '!' && j < VX_NAME_LEN) {
            memcpy(t->sheet, s, j);
            t->sheet[j] = 0;
            t->has_sheet = 1;
            i = j + 1;
        }
    }
    int n = scan_ref_plain(s + i, t);
    return n ? i + n : 0;
}

int parse_cell_ref(const char *s, int *r, int *c) {
    RefTok t;
    while (isspace((unsigned char)*s)) s++;
    int n = scan_ref_plain(s, &t);
    if (!n) return 0;
    s += n;
    while (isspace((unsigned char)*s)) s++;
    if (*s) return 0;
    *r = t.row;
    *c = t.col;
    return 1;
}

int parse_location(const char *s, char *sheet, int *has_sheet, int *r, int *c) {
    RefTok t;
    while (isspace((unsigned char)*s)) s++;
    int n = scan_ref_full(s, &t);
    if (!n) return 0;
    s += n;
    while (isspace((unsigned char)*s)) s++;
    if (*s) return 0;
    *has_sheet = t.has_sheet;
    if (sheet) snprintf(sheet, VX_NAME_LEN, "%s", t.sheet);
    *r = t.row;
    *c = t.col;
    return 1;
}

static void emit_sheet(Buf *b, const char *name) {
    RefTok t;
    int q = !*name || isdigit((unsigned char)name[0]) || scan_ref_plain(name, &t) == (int)strlen(name);
    for (const char *p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.') q = 1;
    if (q) {
        buf_putc(b, '\'');
        for (const char *p = name; *p; p++) {
            if (*p == '\'') buf_putc(b, '\'');
            buf_putc(b, *p);
        }
        buf_putc(b, '\'');
    } else buf_puts(b, name);
    buf_putc(b, '!');
}

static void emit_ref(Buf *b, const RefTok *t) {
    char cn[8];
    if (t->has_sheet) emit_sheet(b, t->sheet);
    col_name(t->col, cn);
    if (t->absc) buf_putc(b, '$');
    buf_puts(b, cn);
    if (t->absr) buf_putc(b, '$');
    buf_printf(b, "%d", t->row + 1);
}

char *rewrite_refs(const char *f, RefFn fn, void *ctx) {
    Buf b = {0};
    int i = 0;
    while (f[i]) {
        char ch = f[i];
        if (ch == '"') {                       /* string literal: copy verbatim */
            buf_putc(&b, f[i++]);
            while (f[i]) {
                if (f[i] == '"') {
                    if (f[i + 1] == '"') { buf_putn(&b, "\"\"", 2); i += 2; continue; }
                    break;
                }
                buf_putc(&b, f[i++]);
            }
            if (f[i]) buf_putc(&b, f[i++]);
            continue;
        }
        int prev_ident = i > 0 && ident_char(f[i - 1]);
        if (!prev_ident && (ch == '\'' || ch == '$' || ch == '_' || isalpha((unsigned char)ch))) {
            RefTok a, bt;
            int n = scan_ref_full(f + i, &a);
            if (n > 0) {
                int j = i + n, m = 0;
                if (f[j] == ':') m = scan_ref_plain(f + j + 1, &bt);
                if (m) bt.has_sheet = 0;
                if (!fn(ctx, &a, m ? &bt : NULL)) buf_puts(&b, "#REF!");
                else {
                    emit_ref(&b, &a);
                    if (m) { buf_putc(&b, ':'); emit_ref(&b, &bt); }
                }
                i = j + (m ? 1 + m : 0);
                continue;
            }
            if (ch == '\'') {                  /* quoted name that isn't a ref */
                buf_putc(&b, f[i++]);
                while (f[i] && f[i] != '\'') buf_putc(&b, f[i++]);
                if (f[i]) buf_putc(&b, f[i++]);
                continue;
            }
            while (f[i] && (ident_char(f[i]) || f[i] == '$')) buf_putc(&b, f[i++]);
            continue;
        }
        buf_putc(&b, f[i++]);
    }
    return buf_take(&b);
}

/* ---------- OpenDocument formula syntax ---------- */

static void odf_ref(Buf *b, const RefTok *t, int with_sheet) {
    char cn[8];
    if (with_sheet && t->has_sheet) {
        const char *n = t->sheet;
        int q = !*n || isdigit((unsigned char)n[0]);
        for (const char *p = n; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_') q = 1;
        buf_putc(b, '$');
        if (q) {
            buf_putc(b, '\'');
            for (const char *p = n; *p; p++) { if (*p == '\'') buf_putc(b, '\''); buf_putc(b, *p); }
            buf_putc(b, '\'');
        } else buf_puts(b, n);
    }
    buf_putc(b, '.');
    col_name(t->col, cn);
    if (t->absc) buf_putc(b, '$');
    buf_puts(b, cn);
    if (t->absr) buf_putc(b, '$');
    buf_printf(b, "%d", t->row + 1);
}

/* "=SUM(A1:A3,Data!B2)" -> "of:=SUM([.A1:.A3];[$Data.B2])" */
char *formula_to_odf(const char *f) {
    Buf b = {0};
    buf_puts(&b, "of:=");
    int i = f[0] == '=' ? 1 : 0;
    while (f[i]) {
        char ch = f[i];
        if (ch == '"') {
            buf_putc(&b, f[i++]);
            while (f[i]) {
                if (f[i] == '"') {
                    if (f[i + 1] == '"') { buf_putn(&b, "\"\"", 2); i += 2; continue; }
                    break;
                }
                buf_putc(&b, f[i++]);
            }
            if (f[i]) buf_putc(&b, f[i++]);
            continue;
        }
        int prev_ident = i > 0 && ident_char(f[i - 1]);
        if (!prev_ident && (ch == '\'' || ch == '$' || ch == '_' || isalpha((unsigned char)ch))) {
            RefTok a, bt;
            int n = scan_ref_full(f + i, &a);
            if (n > 0) {
                int j = i + n, m = 0;
                if (f[j] == ':') m = scan_ref_plain(f + j + 1, &bt);
                buf_putc(&b, '[');
                odf_ref(&b, &a, 1);
                if (m) { bt.has_sheet = 0; buf_putc(&b, ':'); odf_ref(&b, &bt, 0); }
                buf_putc(&b, ']');
                i = j + (m ? 1 + m : 0);
                continue;
            }
            while (f[i] && (ident_char(f[i]) || f[i] == '$')) buf_putc(&b, f[i++]);
            continue;
        }
        buf_putc(&b, ch == ',' ? ';' : ch);
        i++;
    }
    return buf_take(&b);
}

typedef struct { int dr, dc; } ShiftCtx;

static int shift_one(RefTok *t, const ShiftCtx *x) {
    if (!t->absr) t->row += x->dr;
    if (!t->absc) t->col += x->dc;
    return t->row >= 0 && t->col >= 0 && t->row < VX_MAX_ROWS && t->col < VX_MAX_COLS;
}

static int shift_cb(void *vctx, RefTok *a, RefTok *b) {
    ShiftCtx *x = vctx;
    if (!shift_one(a, x)) return 0;
    if (b && !shift_one(b, x)) return 0;
    return 1;
}

char *shift_formula(const char *text, int dr, int dc) {
    if (!is_formula(text) || (dr == 0 && dc == 0)) return xstrdup(text);
    ShiftCtx x = { dr, dc };
    return rewrite_refs(text, shift_cb, &x);
}

/* ---------- parser / evaluator ---------- */

typedef struct {
    const char *s;
    int i;
    Sheet *sh;
    int skip;   /* >0: parse only, don't evaluate references (lazy IF) */
    int bad;
} P;

typedef struct {
    int is_range;
    Sheet *sh;
    int r1, c1, r2, c2;
    Value v;
} Arg;

static Value expr(P *p);
static Value call(P *p, const char *name);

static void ws(P *p) { while (isspace((unsigned char)p->s[p->i])) p->i++; }
static Value syntax(P *p) { p->bad = 1; return verr("#ERR!"); }

static Sheet *resolve(P *p, const RefTok *t) {
    return t->has_sheet ? wb_find_sheet(wb, t->sheet) : p->sh;
}

static Value ref_value(P *p, Sheet *s, int r, int c) {
    if (p->skip) return vnum(0);
    if (!s) return verr("#REF!");
    return val_copy(eval_cell(s, r, c));
}

static const char *known_err(const char *s, int *len) {
    static const char *errs[] = { "#REF!", "#DIV/0!", "#VALUE!", "#NAME?", "#NUM!", "#N/A",
                                  "#CYCLE!", "#ERR!", "#ARGS!", "#DEPTH!", NULL };
    for (int i = 0; errs[i]; i++) {
        size_t n = strlen(errs[i]);
        if (!strncasecmp(s, errs[i], n)) { *len = (int)n; return errs[i]; }
    }
    return NULL;
}

static Value primary(P *p) {
    ws(p);
    const char *s = p->s + p->i;
    char ch = *s;
    if (!ch) return syntax(p);

    if (isdigit((unsigned char)ch) || ch == '.') {
        char *end;
        double d = strtod(s, &end);
        if (end == s) return syntax(p);
        p->i += (int)(end - s);
        return vnum(d);
    }
    if (ch == '"') {
        Buf b = {0};
        int j = 1;
        for (;;) {
            if (!s[j]) { free(b.d); return syntax(p); }
            if (s[j] == '"') {
                if (s[j + 1] == '"') { buf_putc(&b, '"'); j += 2; continue; }
                j++;
                break;
            }
            buf_putc(&b, s[j++]);
        }
        p->i += j;
        return vstr(buf_take(&b));
    }
    if (ch == '(') {
        p->i++;
        Value v = expr(p);
        ws(p);
        if (p->s[p->i] != ')') { val_free(&v); return syntax(p); }
        p->i++;
        return v;
    }
    if (ch == '#') {
        int len;
        const char *e = known_err(s, &len);
        if (!e) return syntax(p);
        p->i += len;
        return verr(e);
    }
    if (ch == '\'' || ch == '$' || ch == '_' || isalpha((unsigned char)ch)) {
        RefTok a, b;
        int n = scan_ref_full(s, &a);
        if (n > 0) {
            int m = s[n] == ':' ? scan_ref_plain(s + n + 1, &b) : 0;
            Sheet *sh = resolve(p, &a);
            if (m) {
                p->i += n + 1 + m;
                if (a.row == b.row && a.col == b.col) return ref_value(p, sh, a.row, a.col);
                return p->skip ? vnum(0) : verr("#VALUE!");
            }
            p->i += n;
            return ref_value(p, sh, a.row, a.col);
        }
        int j = 0;
        while (ident_char(s[j])) j++;
        if (j == 0 || j >= 32) return syntax(p);
        char name[32];
        for (int k = 0; k < j; k++) name[k] = (char)toupper((unsigned char)s[k]);
        name[j] = 0;
        p->i += j;
        ws(p);
        if (p->s[p->i] == '(') { p->i++; return call(p, name); }
        if (!strcmp(name, "TRUE")) return vbool(1);
        if (!strcmp(name, "FALSE")) return vbool(0);
        return verr("#NAME?");
    }
    return syntax(p);
}

static Value arith(Value a, Value b, char op) {
    double x, y;
    Value e;
    if (a.type == V_ERR) { val_free(&b); return a; }
    if (b.type == V_ERR) { val_free(&a); return b; }
    if (!to_num(&a, &x, &e)) { val_free(&b); return e; }
    if (!to_num(&b, &y, &e)) return e;
    switch (op) {
    case '+': return vnum(x + y);
    case '-': return vnum(x - y);
    case '*': return vnum(x * y);
    case '/': return y == 0 ? verr("#DIV/0!") : vnum(x / y);
    case '^': return vnum(pow(x, y));
    }
    return verr("#ERR!");
}

static Value postfix(P *p) {
    Value v = primary(p);
    for (;;) {
        ws(p);
        if (p->s[p->i] != '%') break;
        p->i++;
        v = arith(v, vnum(100), '/');
    }
    return v;
}

static Value unary(P *p) {
    ws(p);
    char ch = p->s[p->i];
    if (ch == '-' || ch == '+') {
        p->i++;
        Value v = unary(p);
        if (ch == '+') return v;
        return arith(vnum(0), v, '-');
    }
    return postfix(p);
}

static Value power(P *p) {
    Value l = unary(p);
    for (;;) {
        ws(p);
        if (p->s[p->i] != '^') break;
        p->i++;
        l = arith(l, unary(p), '^');
    }
    return l;
}

static Value term(P *p) {
    Value l = power(p);
    for (;;) {
        ws(p);
        char ch = p->s[p->i];
        if (ch != '*' && ch != '/') break;
        p->i++;
        l = arith(l, power(p), ch);
    }
    return l;
}

static Value additive(P *p) {
    Value l = term(p);
    for (;;) {
        ws(p);
        char ch = p->s[p->i];
        if (ch != '+' && ch != '-') break;
        p->i++;
        l = arith(l, term(p), ch);
    }
    return l;
}

static Value concat(P *p) {
    Value l = additive(p);
    for (;;) {
        ws(p);
        if (p->s[p->i] != '&') break;
        p->i++;
        Value r = additive(p);
        if (l.type == V_ERR) { val_free(&r); continue; }
        if (r.type == V_ERR) { val_free(&l); l = r; continue; }
        char *a = to_str(&l), *b = to_str(&r);
        size_t la = strlen(a), lb = strlen(b);
        char *c = xmalloc(la + lb + 1);
        memcpy(c, a, la);
        memcpy(c + la, b, lb + 1);
        free(a); free(b);
        val_free(&l); val_free(&r);
        l = vstr(c);
    }
    return l;
}

static int cmp_op(int op, int c) {
    switch (op) {
    case 0: return c == 0;
    case 1: return c != 0;
    case 2: return c < 0;
    case 3: return c <= 0;
    case 4: return c > 0;
    default: return c >= 0;
    }
}

static Value comparison(P *p) {
    Value l = concat(p);
    for (;;) {
        ws(p);
        const char *s = p->s + p->i;
        int op, len = 2;
        if (s[0] == '<' && s[1] == '>') op = 1;
        else if (s[0] == '<' && s[1] == '=') op = 3;
        else if (s[0] == '>' && s[1] == '=') op = 5;
        else if (s[0] == '<') { op = 2; len = 1; }
        else if (s[0] == '>') { op = 4; len = 1; }
        else if (s[0] == '=') { op = 0; len = 1; }
        else break;
        p->i += len;
        Value r = concat(p);
        if (l.type == V_ERR) { val_free(&r); continue; }
        if (r.type == V_ERR) { val_free(&l); l = r; continue; }
        int c = value_cmp(&l, &r);
        val_free(&l); val_free(&r);
        l = vbool(cmp_op(op, c));
    }
    return l;
}

static Value expr(P *p) { return comparison(p); }

/* ---------- function arguments ---------- */

static void free_args(Arg *a, int n) {
    for (int i = 0; i < n; i++)
        if (!a[i].is_range) val_free(&a[i].v);
}

static int parse_args(P *p, Arg *args, int max) {
    int n = 0;
    ws(p);
    if (p->s[p->i] == ')') { p->i++; return 0; }
    for (;;) {
        if (n >= max) { free_args(args, n); syntax(p); return -1; }
        Arg *a = &args[n];
        memset(a, 0, sizeof *a);
        ws(p);
        const char *s = p->s + p->i;
        RefTok t1, t2;
        int k = scan_ref_full(s, &t1), isref = 0;
        if (k > 0) {
            int j = k, m = 0;
            if (s[j] == ':' && (m = scan_ref_plain(s + j + 1, &t2))) j += 1 + m;
            int q = j;
            while (isspace((unsigned char)s[q])) q++;
            if (s[q] == ',' || s[q] == ')') {
                isref = 1;
                a->is_range = 1;
                a->sh = resolve(p, &t1);
                a->r1 = t1.row; a->c1 = t1.col;
                a->r2 = m ? t2.row : t1.row;
                a->c2 = m ? t2.col : t1.col;
                if (a->r1 > a->r2) { int t = a->r1; a->r1 = a->r2; a->r2 = t; }
                if (a->c1 > a->c2) { int t = a->c1; a->c1 = a->c2; a->c2 = t; }
                p->i += q;
            }
        }
        if (!isref) a->v = expr(p);
        n++;
        ws(p);
        char ch = p->s[p->i];
        if (ch == ',') { p->i++; continue; }
        if (ch == ')') { p->i++; return n; }
        free_args(args, n);
        syntax(p);
        return -1;
    }
}

typedef void (*ValFn)(void *ctx, const Value *v, int from_ref);

static void each_value(P *p, Arg *a, ValFn fn, void *ctx) {
    if (!a->is_range) { fn(ctx, &a->v, 0); return; }
    if (!a->sh) { Value e = verr("#REF!"); fn(ctx, &e, 1); return; }
    if (p->skip) return;
    Sheet *s = a->sh;
    int r2 = a->r2 < s->nrows - 1 ? a->r2 : s->nrows - 1;
    for (int r = a->r1; r <= r2; r++) {
        int n = s->rows[r].n;
        int c2 = a->c2 < n - 1 ? a->c2 : n - 1;
        for (int c = a->c1; c <= c2; c++) {
            if (!s->rows[r].c[c].text) continue;
            fn(ctx, eval_cell(s, r, c), 1);
        }
    }
}

static Value scalar(P *p, Arg *a) {
    if (!a->is_range) { Value v = a->v; a->v.type = V_EMPTY; a->v.str = NULL; return v; }
    if (!a->sh) return verr("#REF!");
    if (a->r1 == a->r2 && a->c1 == a->c2) return ref_value(p, a->sh, a->r1, a->c1);
    return p->skip ? vnum(0) : verr("#VALUE!");
}

static int arg_num(P *p, Arg *a, double *d, Value *err) {
    Value v = scalar(p, a);
    return to_num(&v, d, err);
}

static char *arg_str(P *p, Arg *a, Value *err) {
    Value v = scalar(p, a);
    if (v.type == V_ERR) { *err = v; return NULL; }
    return to_str(&v);
}

/* ---------- aggregates ---------- */

typedef struct {
    double sum, prod, min, max;
    int count, counta, count_mode, has_err;
    Value err;
    double *vals; int nvals, cap, collect;
} Agg;

static void agg_cb(void *vc, const Value *v, int from_ref) {
    Agg *g = vc;
    double d;
    if (g->has_err) return;
    switch (v->type) {
    case V_EMPTY:
        if (from_ref) return;
        d = 0;
        break;
    case V_NUM:
        d = v->num;
        break;
    case V_BOOL:
        if (from_ref) { g->counta++; return; }
        d = v->num;
        break;
    case V_STR:
        if (from_ref) { g->counta++; return; }
        if (parse_number(v->str, &d)) break;
        if (g->count_mode) { g->counta++; return; }
        g->err = verr("#VALUE!");
        g->has_err = 1;
        return;
    default:
        if (g->count_mode) { g->counta++; return; }
        g->err = *v;
        g->has_err = 1;
        return;
    }
    g->sum += d;
    g->prod *= d;
    if (!g->count || d < g->min) g->min = d;
    if (!g->count || d > g->max) g->max = d;
    g->count++;
    g->counta++;
    if (g->collect) {
        if (g->nvals == g->cap) { g->cap = g->cap ? g->cap * 2 : 64; g->vals = xrealloc(g->vals, g->cap * sizeof(double)); }
        g->vals[g->nvals++] = d;
    }
}

static int dcmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

typedef struct { int any, all, some, has_err; Value err; } Logic;

static void logic_cb(void *vc, const Value *v, int from_ref) {
    Logic *g = vc;
    int t;
    if (g->has_err) return;
    switch (v->type) {
    case V_NUM: case V_BOOL: t = v->num != 0; break;
    case V_STR:
        if (from_ref) return;
        if (!strcasecmp(v->str, "TRUE")) t = 1;
        else if (!strcasecmp(v->str, "FALSE")) t = 0;
        else { g->has_err = 1; g->err = verr("#VALUE!"); return; }
        break;
    case V_ERR: g->has_err = 1; g->err = *v; return;
    default: return;
    }
    g->any = 1;
    if (!t) g->all = 0;
    if (t) g->some = 1;
}

typedef struct { Buf b; int has_err; Value err; } Cat;

static void cat_cb(void *vc, const Value *v, int from_ref) {
    (void)from_ref;
    Cat *g = vc;
    char tmp[64];
    if (g->has_err) return;
    switch (v->type) {
    case V_ERR: g->has_err = 1; g->err = *v; return;
    case V_STR: buf_puts(&g->b, v->str); break;
    case V_NUM: num_str(v->num, tmp, sizeof tmp); buf_puts(&g->b, tmp); break;
    case V_BOOL: buf_puts(&g->b, v->num ? "TRUE" : "FALSE"); break;
    default: break;
    }
}

/* ---------- criteria (COUNTIF / SUMIF) ---------- */

typedef struct { int op, isnum, wild; double num; char *str; } Crit;

static void crit_init(Crit *c, const Value *v) {
    memset(c, 0, sizeof *c);
    if (v->type == V_NUM || v->type == V_BOOL) { c->isnum = 1; c->num = v->num; return; }
    const char *s = v->type == V_STR ? v->str : "";
    if (!strncmp(s, "<>", 2)) { c->op = 1; s += 2; }
    else if (!strncmp(s, "<=", 2)) { c->op = 3; s += 2; }
    else if (!strncmp(s, ">=", 2)) { c->op = 5; s += 2; }
    else if (*s == '<') { c->op = 2; s++; }
    else if (*s == '>') { c->op = 4; s++; }
    else if (*s == '=') { c->op = 0; s++; }
    double d;
    if (parse_number(s, &d)) { c->isnum = 1; c->num = d; return; }
    c->str = xstrdup(s);
    c->wild = strpbrk(s, "*?") != NULL;
}

static int crit_match(const Crit *c, const Value *v) {
    if (v->type == V_ERR) return 0;
    if (c->isnum) {
        double d;
        if (v->type == V_NUM || v->type == V_BOOL) d = v->num;
        else if (v->type == V_STR && parse_number(v->str, &d)) ;
        else return c->op == 1;
        return cmp_op(c->op, (d > c->num) - (d < c->num));
    }
    char tmp[64];
    const char *s;
    if (v->type == V_STR) s = v->str;
    else if (v->type == V_EMPTY) s = "";
    else if (v->type == V_BOOL) s = v->num ? "TRUE" : "FALSE";
    else { if (c->op >= 2) return 0; num_str(v->num, tmp, sizeof tmp); s = tmp; }
    if (c->wild && c->op <= 1) {
        int m = fnmatch(c->str, s, FNM_CASEFOLD) == 0;
        return c->op == 0 ? m : !m;
    }
    return cmp_op(c->op, strcasecmp(s, c->str));
}

/* ---------- utf-8 helpers ---------- */

static size_t u8len(const char *s) {
    size_t n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}

static size_t u8off(const char *s, size_t chars) {
    size_t i = 0;
    while (s[i] && chars) {
        i++;
        while (((unsigned char)s[i] & 0xC0) == 0x80) i++;
        chars--;
    }
    return i;
}

/* ---------- functions ---------- */

static Value fn_if(P *p) {
    Value c = expr(p), cerr = {0}, a = vbool(0), b = vbool(0);
    int t = 0, bad = 0;
    if (c.type == V_ERR) { cerr = c; bad = 1; }
    else if (!truthy(&c, &t, &cerr)) bad = 1;
    val_free(&c);
    ws(p);
    if (p->s[p->i] == ',') {
        p->i++;
        int sk = bad || !t;
        p->skip += sk;
        a = expr(p);
        p->skip -= sk;
        ws(p);
        if (p->s[p->i] == ',') {
            p->i++;
            sk = bad || t;
            p->skip += sk;
            b = expr(p);
            p->skip -= sk;
            ws(p);
        }
    }
    if (p->s[p->i] != ')') { val_free(&a); val_free(&b); return syntax(p); }
    p->i++;
    if (bad) { val_free(&a); val_free(&b); return cerr; }
    if (t) { val_free(&b); return a; }
    val_free(&a);
    return b;
}

static Value fn_iferror(P *p) {
    Value v = expr(p), alt = verr("#ARGS!");
    ws(p);
    int iserr = v.type == V_ERR;
    if (p->s[p->i] == ',') {
        p->i++;
        p->skip += !iserr;
        alt = expr(p);
        p->skip -= !iserr;
        ws(p);
    }
    if (p->s[p->i] != ')') { val_free(&v); val_free(&alt); return syntax(p); }
    p->i++;
    if (iserr) return alt;
    val_free(&alt);
    return v;
}

static Value dispatch(P *p, const char *nm, Arg *a, int n) {
#define IS(x) (!strcmp(nm, x))
#define ARGS(lo, hi) do { if (n < (lo) || n > (hi)) return verr("#ARGS!"); } while (0)
    Value e;
    double x, y;

    if (IS("SUM") || IS("AVERAGE") || IS("AVG") || IS("MIN") || IS("MAX") || IS("PRODUCT") ||
        IS("COUNT") || IS("COUNTA") || IS("MEDIAN")) {
        Agg g;
        memset(&g, 0, sizeof g);
        g.prod = 1;
        g.count_mode = IS("COUNT") || IS("COUNTA");
        g.collect = IS("MEDIAN");
        for (int i = 0; i < n; i++) each_value(p, &a[i], agg_cb, &g);
        if (g.has_err) { free(g.vals); return g.err; }
        if (IS("SUM")) return vnum(g.sum);
        if (IS("AVERAGE") || IS("AVG")) return g.count ? vnum(g.sum / g.count) : verr("#DIV/0!");
        if (IS("MIN")) return vnum(g.count ? g.min : 0);
        if (IS("MAX")) return vnum(g.count ? g.max : 0);
        if (IS("PRODUCT")) return vnum(g.count ? g.prod : 0);
        if (IS("COUNT")) return vnum(g.count);
        if (IS("COUNTA")) return vnum(g.counta);
        /* MEDIAN */
        if (!g.nvals) { free(g.vals); return verr("#NUM!"); }
        qsort(g.vals, g.nvals, sizeof(double), dcmp);
        double m = g.nvals % 2 ? g.vals[g.nvals / 2] : (g.vals[g.nvals / 2 - 1] + g.vals[g.nvals / 2]) / 2;
        free(g.vals);
        return vnum(m);
    }

    if (IS("ABS") || IS("INT") || IS("SQRT") || IS("EXP") || IS("LN") || IS("LOG10") || IS("SIGN")) {
        ARGS(1, 1);
        if (!arg_num(p, &a[0], &x, &e)) return e;
        if (IS("ABS")) return vnum(fabs(x));
        if (IS("INT")) return vnum(floor(x));
        if (IS("SIGN")) return vnum((x > 0) - (x < 0));
        if (IS("SQRT")) return x < 0 ? verr("#NUM!") : vnum(sqrt(x));
        if (IS("EXP")) return vnum(exp(x));
        if (x <= 0) return verr("#NUM!");
        return vnum(IS("LN") ? log(x) : log10(x));
    }

    if (IS("ROUND") || IS("ROUNDUP") || IS("ROUNDDOWN")) {
        ARGS(1, 2);
        double digits = 0;
        if (!arg_num(p, &a[0], &x, &e)) return e;
        if (n > 1 && !arg_num(p, &a[1], &digits, &e)) return e;
        double m = pow(10, trunc(digits));
        char tmp[64];
        snprintf(tmp, sizeof tmp, "%.15g", x * m);   /* kill binary noise: 2.675*100 */
        y = strtod(tmp, NULL);
        if (IS("ROUND")) y = round(y);
        else if (IS("ROUNDUP")) y = y >= 0 ? ceil(y) : floor(y);
        else y = trunc(y);
        return vnum(y / m);
    }

    if (IS("MOD") || IS("POWER")) {
        ARGS(2, 2);
        if (!arg_num(p, &a[0], &x, &e)) return e;
        if (!arg_num(p, &a[1], &y, &e)) return e;
        if (IS("POWER")) return vnum(pow(x, y));
        if (y == 0) return verr("#DIV/0!");
        return vnum(x - y * floor(x / y));
    }

    if (IS("PI")) { ARGS(0, 0); return vnum(M_PI); }

    if (IS("TODAY") || IS("NOW")) {
        ARGS(0, 0);
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        double dd = date_serial(tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
        if (IS("NOW")) dd += (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec) / 86400.0;
        return vnum(dd);
    }

    if (IS("DATE")) {
        ARGS(3, 3);
        double yy, mm, dd;
        if (!arg_num(p, &a[0], &yy, &e) || !arg_num(p, &a[1], &mm, &e) || !arg_num(p, &a[2], &dd, &e)) return e;
        if (yy < 0 || yy > 9999) return verr("#NUM!");
        return vnum(date_serial((int)yy, (int)mm, (int)dd));
    }

    if (IS("YEAR") || IS("MONTH") || IS("DAY") || IS("WEEKDAY")) {
        ARGS(1, 1);
        if (!arg_num(p, &a[0], &x, &e)) return e;
        if (!(x > -600000 && x < 3000000)) return verr("#NUM!");
        int yy, mm, dd;
        serial_ymd(x, &yy, &mm, &dd);
        if (IS("YEAR")) return vnum(yy);
        if (IS("MONTH")) return vnum(mm);
        if (IS("DAY")) return vnum(dd);
        long z = (long)floor(x) - SERIAL_1970;
        return vnum((((z % 7) + 11) % 7) + 1);   /* 1 = Sunday */
    }

    if (IS("AND") || IS("OR")) {
        Logic g = { 0, 1, 0, 0, {0} };
        for (int i = 0; i < n; i++) each_value(p, &a[i], logic_cb, &g);
        if (g.has_err) return g.err;
        if (!g.any) return verr("#VALUE!");
        return vbool(IS("AND") ? g.all : g.some);
    }

    if (IS("NOT")) {
        ARGS(1, 1);
        Value v = scalar(p, &a[0]);
        int t;
        if (!truthy(&v, &t, &e)) { val_free(&v); return e; }
        val_free(&v);
        return vbool(!t);
    }

    if (IS("LEN") || IS("UPPER") || IS("LOWER") || IS("TRIM")) {
        ARGS(1, 1);
        char *s = arg_str(p, &a[0], &e);
        if (!s) return e;
        if (IS("LEN")) { double l = (double)u8len(s); free(s); return vnum(l); }
        if (IS("TRIM")) {
            char *w = s, *r = s;
            while (*r == ' ') r++;
            while (*r) {
                if (*r == ' ') { while (*r == ' ') r++; if (*r) *w++ = ' '; }
                else *w++ = *r++;
            }
            *w = 0;
            return vstr(s);
        }
        for (char *q = s; *q; q++)
            if (!((unsigned char)*q & 0x80)) *q = IS("UPPER") ? (char)toupper(*q) : (char)tolower(*q);
        return vstr(s);
    }

    if (IS("LEFT") || IS("RIGHT")) {
        ARGS(1, 2);
        char *s = arg_str(p, &a[0], &e);
        double k = 1;
        if (!s) return e;
        if (n > 1 && !arg_num(p, &a[1], &k, &e)) { free(s); return e; }
        if (k < 0) { free(s); return verr("#VALUE!"); }
        size_t len = u8len(s), kk = k > (double)len ? len : (size_t)k;
        if (IS("LEFT")) { s[u8off(s, kk)] = 0; return vstr(s); }
        char *r = xstrdup(s + u8off(s, len - kk));
        free(s);
        return vstr(r);
    }

    if (IS("MID")) {
        ARGS(3, 3);
        char *s = arg_str(p, &a[0], &e);
        double st, k;
        if (!s) return e;
        if (!arg_num(p, &a[1], &st, &e) || !arg_num(p, &a[2], &k, &e)) { free(s); return e; }
        if (st < 1 || k < 0) { free(s); return verr("#VALUE!"); }
        size_t off = u8off(s, (size_t)st - 1);
        size_t end = off + u8off(s + off, (size_t)k);
        char *r = strndup(s + off, end - off);
        free(s);
        return vstr(r);
    }

    if (IS("CONCAT") || IS("CONCATENATE")) {
        Cat g;
        memset(&g, 0, sizeof g);
        for (int i = 0; i < n; i++) each_value(p, &a[i], cat_cb, &g);
        if (g.has_err) { free(g.b.d); return g.err; }
        return vstr(buf_take(&g.b));
    }

    if (IS("COUNTIF") || IS("SUMIF") || IS("AVERAGEIF")) {
        int cnt_only = IS("COUNTIF");
        ARGS(2, cnt_only ? 2 : 3);
        if (!a[0].is_range) return verr("#VALUE!");
        if (!a[0].sh) return verr("#REF!");
        if (n == 3 && !a[2].is_range) return verr("#VALUE!");
        if (n == 3 && !a[2].sh) return verr("#REF!");
        Value cv = scalar(p, &a[1]);
        if (cv.type == V_ERR) return cv;
        Crit cr;
        crit_init(&cr, &cv);
        val_free(&cv);
        Sheet *ss = a[0].sh, *sum_sh = n == 3 ? a[2].sh : ss;
        int sr = n == 3 ? a[2].r1 : a[0].r1, sc = n == 3 ? a[2].c1 : a[0].c1;
        double sum = 0;
        int count = 0, ncount = 0;
        if (!p->skip) {
            int r2 = a[0].r2 < ss->nrows - 1 ? a[0].r2 : ss->nrows - 1;
            for (int r = a[0].r1; r <= r2; r++) {
                int c2 = a[0].c2 < ss->rows[r].n - 1 ? a[0].c2 : ss->rows[r].n - 1;
                for (int c = a[0].c1; c <= c2; c++) {
                    if (!ss->rows[r].c[c].text) continue;
                    if (!crit_match(&cr, eval_cell(ss, r, c))) continue;
                    count++;
                    if (cnt_only) continue;
                    const Value *sv = eval_cell(sum_sh, sr + (r - a[0].r1), sc + (c - a[0].c1));
                    if (sv->type == V_ERR) { const char *er = sv->err; free(cr.str); return verr(er); }
                    if (sv->type == V_NUM) { sum += sv->num; ncount++; }
                }
            }
        }
        free(cr.str);
        if (cnt_only) return vnum(count);
        if (IS("SUMIF")) return vnum(sum);
        return ncount ? vnum(sum / ncount) : verr("#DIV/0!");
    }

    return verr("#NAME?");
#undef IS
#undef ARGS
}

static Value call(P *p, const char *name) {
    if (!strcmp(name, "IF")) return fn_if(p);
    if (!strcmp(name, "IFERROR")) return fn_iferror(p);
    Arg *args = xcalloc(MAX_ARGS, sizeof(Arg));
    int n = parse_args(p, args, MAX_ARGS);
    Value r;
    if (n < 0) r = verr("#ERR!");
    else {
        r = dispatch(p, name, args, n);
        free_args(args, n);
    }
    free(args);
    return r;
}

/* ---------- cell evaluation ---------- */

static int eval_depth;

static Value literal_value(const char *t) {
    double d;
    if (t[0] == '\'') return vstr(xstrdup(t + 1));
    if (parse_number(t, &d)) return vnum(d);
    if (parse_date_literal(t, &d, NULL)) return vnum(d);
    if (!strcasecmp(t, "TRUE")) return vbool(1);
    if (!strcasecmp(t, "FALSE")) return vbool(0);
    return vstr(xstrdup(t));
}

static Value compute(Sheet *s, const char *text) {
    if (!is_formula(text)) return literal_value(text);
    if (eval_depth > MAX_DEPTH) return verr("#DEPTH!");
    eval_depth++;
    P p = { text + 1, 0, s, 0, 0 };
    Value v = expr(&p);
    ws(&p);
    if (p.bad || p.s[p.i]) { val_free(&v); v = verr("#ERR!"); }
    eval_depth--;
    if (v.type == V_EMPTY) v = vnum(0);
    return v;
}

const Value *eval_cell(Sheet *s, int r, int c) {
    static const Value empty = { V_EMPTY, 0, NULL, NULL };
    static const Value cycle = { V_ERR, 0, NULL, "#CYCLE!" };
    Cell *cell = cell_get(s, r, c);
    if (!cell || !cell->text) return &empty;
    if (cell->gen == calc_gen) return cell->busy ? &cycle : &cell->val;
    val_free(&cell->val);
    cell->gen = calc_gen;
    cell->busy = 1;
    Value v = compute(s, cell->text);
    cell->val = v;
    cell->busy = 0;
    return &cell->val;
}
