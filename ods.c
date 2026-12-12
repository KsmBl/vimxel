/* OpenDocument spreadsheet (.ods) import/export: values, formulas, number formats,
   cell styles, column widths, freeze panes and the active tab. */
#define _GNU_SOURCE
#include "zipxml.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CM_PER_CHAR 0.226     /* LibreOffice's default 2.26cm column ~ vimxel's 10 characters */
#define MAX_COLS_READ 1024    /* trailing "repeated" columns can claim the whole sheet width */

int is_ods_path(const char *path) {
    size_t n = strlen(path);
    return n >= 4 && (!strcasecmp(path + n - 4, ".ods") || !strcasecmp(path + n - 4, ".osd"));
}

/* ======================= formulas ======================= */

static void our_sheet(Buf *b, const char *name) {
    int r, c;
    int q = !*name || isdigit((unsigned char)name[0]) || parse_cell_ref(name, &r, &c);
    for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.') q = 1;
    if (q) {
        buf_putc(b, '\'');
        for (const char *p = name; *p; p++) { if (*p == '\'') buf_putc(b, '\''); buf_putc(b, *p); }
        buf_putc(b, '\'');
    } else buf_puts(b, name);
    buf_putc(b, '!');
}

/* "[$Sheet1.A1:.B3]" contents -> "Sheet1!A1:B3" */
static void odf_bracket(Buf *out, const char *s, size_t n) {
    int part = 0;
    size_t i = 0;
    while (i <= n) {
        size_t j = i;
        int q = 0;
        while (j < n && (q || s[j] != ':')) { if (s[j] == '\'') q = !q; j++; }
        /* one part: [$]['sheet' | sheet]. cell */
        const char *p = s + i, *e = s + j;
        Buf sheet = {0};
        int has_sheet = 0;
        if (p < e && *p == '$') p++;
        if (p < e && *p == '\'') {
            p++;
            while (p < e) {
                if (*p == '\'') { if (p + 1 < e && p[1] == '\'') { buf_putc(&sheet, '\''); p += 2; continue; } p++; break; }
                buf_putc(&sheet, *p++);
            }
            has_sheet = 1;
        } else {
            const char *dot = e > p ? memchr(p, '.', (size_t)(e - p)) : NULL;
            if (dot && dot > p) { buf_putn(&sheet, p, (size_t)(dot - p)); p = dot; has_sheet = 1; }
        }
        if (p < e && *p == '.') p++;
        if (part) buf_putc(out, ':');
        else if (has_sheet) our_sheet(out, sheet.d);
        if (p >= e || memchr(p, '#', (size_t)(e - p))) buf_puts(out, "#REF!");
        else buf_putn(out, p, (size_t)(e - p));
        free(sheet.d);
        part++;
        i = j + 1;
    }
}

/* "of:=SUM([.A1:.A3];1)" -> "=SUM(A1:A3,1)" */
static char *odf_to_formula(const char *f) {
    const char *colon = strchr(f, ':'), *eq = strchr(f, '=');
    int excel = colon && eq && colon < eq && !strncmp(f, "msoxl:", 6);
    const char *p = eq ? eq + 1 : f;
    Buf b = {0};
    buf_putc(&b, '=');
    if (excel) { buf_puts(&b, p); return buf_take(&b); }
    while (*p) {
        if (*p == '"') {
            buf_putc(&b, *p++);
            while (*p) {
                if (*p == '"') { if (p[1] == '"') { buf_puts(&b, "\"\""); p += 2; continue; } break; }
                buf_putc(&b, *p++);
            }
            if (*p) buf_putc(&b, *p++);
        } else if (*p == '[') {
            const char *s = ++p;
            int q = 0;
            while (*p && (q || *p != ']')) { if (*p == '\'') q = !q; p++; }
            odf_bracket(&b, s, (size_t)(p - s));
            if (*p) p++;
        } else if (*p == ';') {
            buf_putc(&b, ',');
            p++;
        } else if (!strncasecmp(p, "COM.MICROSOFT.", 14)) {
            p += 14;
        } else if (!strncasecmp(p, "ORG.OPENOFFICE.", 15)) {
            p += 15;
        } else buf_putc(&b, *p++);
    }
    return buf_take(&b);
}

/* ======================= styles (reading) ======================= */

typedef struct { char *name, *fmt, *map_pos; int color; } NumStyle;
typedef struct {
    char *name, *parent, *data;
    CellStyle st;
    int resolved;
    char *rfmt;          /* resolved format */
    CellStyle rst;       /* resolved style */
} CStyle;
typedef struct { char *name; int width; } ColStyle;
typedef struct {
    NumStyle *ns; int nns;
    CStyle *cs; int ncs;
    ColStyle *co; int nco;
} Styles;

static double length_cm(const char *v) {
    char *end;
    double d = strtod(v, &end);
    if (!strncmp(end, "mm", 2)) return d / 10;
    if (!strncmp(end, "in", 2)) return d * 2.54;
    if (!strncmp(end, "pt", 2)) return d / 72 * 2.54;
    if (!strncmp(end, "pc", 2)) return d / 6 * 2.54;
    return d;   /* cm */
}

static int odf_color(const char *v, int is_bg) {
    if (!*v || !strcmp(v, "transparent")) return 0;
    int c = nearest_color(v);
    if (!is_bg && c == 1) return 0;   /* black text -> terminal default */
    if (is_bg && c == 8) return 0;    /* white fill -> default */
    return c;
}

static void parse_styles(const char *xml, Styles *S) {
    if (!xml) return;
    X x = { xml };
    XTok t;
    char v[256];
    NumStyle *ns = NULL;          /* number style being read */
    int nkind = 0;                /* 1 numeric, 2 date/time, 3 unsupported */
    int core = 0, in_text = 0;
    Buf spec = {0};
    CStyle *cs = NULL;
    ColStyle *co = NULL;
    while (xml_next(&x, &t) != XT_END) {
        if (is_open(&t) && (tag_is(&t, "number-style") || tag_is(&t, "currency-style") || tag_is(&t, "percentage-style") ||
                            tag_is(&t, "date-style") || tag_is(&t, "time-style") || tag_is(&t, "boolean-style") || tag_is(&t, "text-style"))) {
            if (!xattr(&t, "name", v, sizeof v)) continue;
            S->ns = xrealloc(S->ns, (size_t)(S->nns + 1) * sizeof(NumStyle));
            ns = &S->ns[S->nns++];
            memset(ns, 0, sizeof *ns);
            ns->name = xstrdup(v);
            nkind = tag_is(&t, "date-style") || tag_is(&t, "time-style") ? 2
                  : tag_is(&t, "boolean-style") || tag_is(&t, "text-style") ? 3 : 1;
            core = 0;
            buf_reset(&spec);
            if (t.type == XT_EMPTY) ns = NULL;
            continue;
        }
        if (ns) {
            if (t.type == XT_CLOSE && (tag_is(&t, "number-style") || tag_is(&t, "currency-style") || tag_is(&t, "percentage-style") ||
                                       tag_is(&t, "date-style") || tag_is(&t, "time-style") || tag_is(&t, "boolean-style") || tag_is(&t, "text-style"))) {
                char *f = NULL;
                if (nkind == 1 && core && spec.d) f = xstrdup(spec.d);
                else if (nkind == 2 && spec.d && strchr(spec.d, '%')) {
                    Buf d = {0};
                    if (!strcmp(spec.d, "%Y-%m-%d")) buf_puts(&d, "date");
                    else if (!strcmp(spec.d, "%H:%M")) buf_puts(&d, "time");
                    else { buf_puts(&d, "date:"); buf_puts(&d, spec.d); }
                    f = buf_take(&d);
                }
                if (f && (!fmt_valid(f) || !fmt_normalize(f))) { free(f); f = NULL; }
                ns->fmt = f;
                ns = NULL;
                in_text = 0;
                continue;
            }
            if (tag_is(&t, "text") || tag_is(&t, "currency-symbol")) {
                in_text = t.type == XT_OPEN;
                continue;
            }
            if (t.type == XT_TEXT && in_text) {
                Buf lit = {0};
                text_append(&lit, &t, 0);
                for (char *p = lit.d; p && *p; p++) {
                    if (nkind == 2 && *p == '%') buf_putc(&spec, '%');
                    buf_putc(&spec, *p);
                }
                free(lit.d);
                continue;
            }
            if (!is_open(&t)) continue;
            if (tag_is(&t, "number")) {
                if (!xattr(&t, "decimal-places", v, sizeof v)) { nkind = 3; continue; }   /* "General" */
                int dec = atoi(v);
                int grp = xattr(&t, "grouping", v, sizeof v) && !strcmp(v, "true");
                buf_puts(&spec, grp ? "#,##0" : "0");
                if (dec > 0) { buf_putc(&spec, '.'); for (int i = 0; i < dec && i < 15; i++) buf_putc(&spec, '0'); }
                core = 1;
            } else if (tag_is(&t, "scientific-number") || tag_is(&t, "fraction")) {
                nkind = 3;
            } else if (nkind == 2) {
                int lng = xattr(&t, "style", v, sizeof v) && !strcmp(v, "long");
                int textual = xattr(&t, "textual", v, sizeof v) && !strcmp(v, "true");
                if (tag_is(&t, "year")) buf_puts(&spec, lng ? "%Y" : "%y");
                else if (tag_is(&t, "month")) buf_puts(&spec, textual ? (lng ? "%B" : "%b") : "%m");
                else if (tag_is(&t, "day")) buf_puts(&spec, "%d");
                else if (tag_is(&t, "day-of-week")) buf_puts(&spec, lng ? "%A" : "%a");
                else if (tag_is(&t, "hours")) buf_puts(&spec, "%H");
                else if (tag_is(&t, "minutes")) buf_puts(&spec, "%M");
                else if (tag_is(&t, "seconds")) buf_puts(&spec, "%S");
                else if (tag_is(&t, "am-pm")) buf_puts(&spec, "%p");
            }
            if (tag_is(&t, "text-properties") && xattr(&t, "color", v, sizeof v)) ns->color = odf_color(v, 0);
            if (tag_is(&t, "map") && xattr(&t, "condition", v, sizeof v) &&
                (!strncmp(v, "value()>=0", 10) || !strncmp(v, "value()>0", 9)) && xattr(&t, "apply-style-name", v, sizeof v)) {
                free(ns->map_pos);
                ns->map_pos = xstrdup(v);
            }
            continue;
        }

        if (is_open(&t) && tag_is(&t, "style")) {
            char fam[64] = "";
            xattr(&t, "family", fam, sizeof fam);
            cs = NULL;
            co = NULL;
            if (!xattr(&t, "name", v, sizeof v)) continue;
            if (!strcmp(fam, "table-cell")) {
                S->cs = xrealloc(S->cs, (size_t)(S->ncs + 1) * sizeof(CStyle));
                cs = &S->cs[S->ncs++];
                memset(cs, 0, sizeof *cs);
                cs->name = xstrdup(v);
                if (xattr(&t, "parent-style-name", v, sizeof v)) cs->parent = xstrdup(v);
                if (xattr(&t, "data-style-name", v, sizeof v)) cs->data = xstrdup(v);
            } else if (!strcmp(fam, "table-column")) {
                S->co = xrealloc(S->co, (size_t)(S->nco + 1) * sizeof(ColStyle));
                co = &S->co[S->nco++];
                co->name = xstrdup(v);
                co->width = 0;
            }
            if (t.type == XT_EMPTY) cs = NULL, co = NULL;
            continue;
        }
        if (t.type == XT_CLOSE && tag_is(&t, "style")) { cs = NULL; co = NULL; continue; }
        if (cs && is_open(&t) && tag_is(&t, "table-cell-properties") && xattr(&t, "background-color", v, sizeof v))
            cs->st.bg = (unsigned char)odf_color(v, 1);
        if (cs && is_open(&t) && tag_is(&t, "text-properties")) {
            if (xattr(&t, "font-weight", v, sizeof v) && (!strcmp(v, "bold") || atoi(v) >= 600)) cs->st.attr |= ST_BOLD;
            if (xattr(&t, "font-style", v, sizeof v) && (!strcmp(v, "italic") || !strcmp(v, "oblique"))) cs->st.attr |= ST_ITALIC;
            if (xattr(&t, "text-underline-style", v, sizeof v) && strcmp(v, "none")) cs->st.attr |= ST_UNDERLINE;
            if (xattr(&t, "color", v, sizeof v)) cs->st.fg = (unsigned char)odf_color(v, 0);
        }
        if (co && is_open(&t) && tag_is(&t, "table-column-properties") && xattr(&t, "column-width", v, sizeof v)) {
            double cm = length_cm(v);
            co->width = fabs(cm - 2.258) < 0.03 ? 0 : (int)lround(cm / CM_PER_CHAR);   /* 0 = default */
        }
    }
    free(spec.d);
}

static NumStyle *find_ns(Styles *S, const char *name) {
    for (int i = 0; name && i < S->nns; i++) if (!strcmp(S->ns[i].name, name)) return &S->ns[i];
    return NULL;
}

static CStyle *find_cs(Styles *S, const char *name) {
    for (int i = 0; name && i < S->ncs; i++) if (!strcmp(S->cs[i].name, name)) return &S->cs[i];
    return NULL;
}

/* cell style name -> our format + style, following parent styles */
static CStyle *resolve(Styles *S, const char *name) {
    CStyle *c = find_cs(S, name);
    if (!c || c->resolved) return c;
    c->resolved = 1;
    const char *data = NULL;
    CellStyle st = {0, 0, 0, 0};
    int depth = 0;
    for (CStyle *p = c; p && depth < 10; p = find_cs(S, p->parent), depth++) {
        if (!data && p->data) data = p->data;
        if (!st.fg) st.fg = p->st.fg;
        if (!st.bg) st.bg = p->st.bg;
        st.attr |= p->st.attr;
    }
    NumStyle *ns = find_ns(S, data);
    if (ns) {
        NumStyle *pos = ns->map_pos ? find_ns(S, ns->map_pos) : NULL;
        if (pos) {
            if (pos->fmt) c->rfmt = xstrdup(pos->fmt);
            st.neg = (unsigned char)ns->color;
        } else if (ns->fmt) c->rfmt = xstrdup(ns->fmt);
    }
    c->rst = st;
    return c;
}

static void styles_free(Styles *S) {
    for (int i = 0; i < S->nns; i++) { free(S->ns[i].name); free(S->ns[i].fmt); free(S->ns[i].map_pos); }
    for (int i = 0; i < S->ncs; i++) { free(S->cs[i].name); free(S->cs[i].parent); free(S->cs[i].data); free(S->cs[i].rfmt); }
    for (int i = 0; i < S->nco; i++) free(S->co[i].name);
    free(S->ns); free(S->cs); free(S->co);
}

/* ======================= content (reading) ======================= */

typedef struct { int col, rep; char *text, *fmt; CellStyle st; } PCell;
typedef struct { PCell *v; int n, cap; } PRow;

static void prow_push(PRow *r, PCell c) {
    if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 32; r->v = xrealloc(r->v, (size_t)r->cap * sizeof(PCell)); }
    r->v[r->n++] = c;
}

static void prow_clear(PRow *r) {
    for (int i = 0; i < r->n; i++) { free(r->v[i].text); free(r->v[i].fmt); }
    r->n = 0;
}

/* "2026-01-15" or "2026-01-15T10:30:00" -> text for the cell, plus a default format */
static char *date_text(const char *v, const char **deffmt) {
    int y, m, d, hh = 0, mi = 0;
    double ss = 0;
    if (sscanf(v, "%d-%d-%d", &y, &m, &d) != 3) return NULL;
    const char *tp = strchr(v, 'T');
    if (tp) sscanf(tp + 1, "%d:%d:%lf", &hh, &mi, &ss);
    char buf[64];
    if (!tp || (hh == 0 && mi == 0 && ss == 0)) {
        snprintf(buf, sizeof buf, "%04d-%02d-%02d", y, m, d);   /* stays a readable date literal */
        *deffmt = NULL;
    } else {
        snprintf(buf, sizeof buf, "%.15g", date_serial(y, m, d) + (hh * 3600 + mi * 60 + ss) / 86400.0);
        *deffmt = "datetime";
    }
    return xstrdup(buf);
}

/* "PT13H45M00S" -> fraction of a day */
static char *time_text(const char *v) {
    double h = 0, m = 0, s = 0, val;
    const char *p = strchr(v, 'T');
    if (!p) return NULL;
    p++;
    while (*p) {
        char *end;
        val = strtod(p, &end);
        if (end == p) break;
        if (*end == 'H') h = val; else if (*end == 'M') m = val; else if (*end == 'S') s = val;
        p = *end ? end + 1 : end;
    }
    char buf[64];
    snprintf(buf, sizeof buf, "%.15g", (h * 3600 + m * 60 + s) / 86400.0);
    return xstrdup(buf);
}

static void parse_settings(Workbook *w, const char *xml) {
    if (!xml) return;
    X x = { xml };
    XTok t;
    char v[256], item[64] = "", entry[VX_NAME_LEN * 2] = "", active[VX_NAME_LEN * 2] = "";
    int in_tables = 0, in_item = 0, hmode = 0, vmode = 0, hpos = 0, vpos = 0;
    Buf val = {0};
    while (xml_next(&x, &t) != XT_END) {
        if (tag_is(&t, "config-item-map-named") && is_open(&t))
            in_tables = xattr(&t, "name", v, sizeof v) && !strcmp(v, "Tables");
        else if (tag_is(&t, "config-item-map-named") && t.type == XT_CLOSE) in_tables = 0;
        else if (in_tables && tag_is(&t, "config-item-map-entry") && is_open(&t)) {
            if (!xattr(&t, "name", entry, sizeof entry)) entry[0] = 0;
            hmode = vmode = hpos = vpos = 0;
        } else if (in_tables && tag_is(&t, "config-item-map-entry") && t.type == XT_CLOSE) {
            Sheet *s = entry[0] ? wb_find_sheet(w, entry) : NULL;
            if (s) {
                if (vmode == 2 && vpos > 0 && vpos < 1000) s->frow = vpos;
                if (hmode == 2 && hpos > 0 && hpos < 1000) s->fcol = hpos;
            }
            entry[0] = 0;
        } else if (tag_is(&t, "config-item") && t.type == XT_OPEN) {
            in_item = xattr(&t, "name", item, sizeof item);
            buf_reset(&val);
        } else if (tag_is(&t, "config-item") && t.type == XT_CLOSE && in_item) {
            const char *s = val.d ? val.d : "";
            if (in_tables && entry[0]) {
                if (!strcmp(item, "HorizontalSplitMode")) hmode = atoi(s);
                else if (!strcmp(item, "VerticalSplitMode")) vmode = atoi(s);
                else if (!strcmp(item, "HorizontalSplitPosition")) hpos = atoi(s);
                else if (!strcmp(item, "VerticalSplitPosition")) vpos = atoi(s);
            } else if (!strcmp(item, "ActiveTable") && !active[0]) snprintf(active, sizeof active, "%s", s);
            in_item = 0;
        } else if (t.type == XT_TEXT && in_item) text_append(&val, &t, 0);
    }
    free(val.d);
    for (int i = 0; active[0] && i < w->n; i++) if (!strcmp(w->sheets[i]->name, active)) w->cur = i;
}

static void parse_content(Workbook *w, const char *xml, Styles *S) {
    X x = { xml };
    XTok t;
    char v[512];
    Sheet *s = NULL;
    int r = 0, c = 0, rowrep = 1;
    char *coldef[MAX_COLS_READ];
    int ncoldef = 0;
    PRow row = {0};
    /* current cell */
    int in_cell = 0, cellrep = 1, paras = 0, in_note = 0, in_p = 0;
    char vtype[32] = "", value[128] = "", dval[64] = "", tval[64] = "", bval[16] = "", sval_set = 0;
    char *formula = NULL, *cstyle = NULL, *sval = NULL;
    Buf text = {0};

    memset(coldef, 0, sizeof coldef);
    while (xml_next(&x, &t) != XT_END) {
        if (in_note) {                                   /* skip comments attached to cells */
            if (t.type == XT_CLOSE && tag_is(&t, "annotation")) in_note = 0;
            continue;
        }
        if (is_open(&t) && tag_is(&t, "table")) {
            if (!xattr(&t, "name", v, sizeof v)) snprintf(v, sizeof v, "Sheet%d", w->n + 1);
            s = wb_add_sheet(w, v, -1);
            r = 0;
            for (int i = 0; i < ncoldef; i++) { free(coldef[i]); coldef[i] = NULL; }
            ncoldef = 0;
            continue;
        }
        if (!s) continue;
        if (is_open(&t) && tag_is(&t, "table-column")) {
            int rep = xattr(&t, "number-columns-repeated", v, sizeof v) ? atoi(v) : 1;
            char dst[128] = "", cst[128] = "";
            xattr(&t, "default-cell-style-name", dst, sizeof dst);
            xattr(&t, "style-name", cst, sizeof cst);
            int width = 0;
            for (int i = 0; cst[0] && i < S->nco; i++) if (!strcmp(S->co[i].name, cst)) width = S->co[i].width;
            for (int k = 0; k < rep && ncoldef < MAX_COLS_READ; k++) {
                if (width > 0) set_col_width(s, ncoldef, width);
                coldef[ncoldef++] = dst[0] && strcmp(dst, "Default") ? xstrdup(dst) : NULL;
            }
            continue;
        }
        if (is_open(&t) && tag_is(&t, "table-row")) {
            rowrep = xattr(&t, "number-rows-repeated", v, sizeof v) ? atoi(v) : 1;
            if (rowrep < 1) rowrep = 1;
            c = 0;
            prow_clear(&row);
            if (t.type == XT_EMPTY) r += rowrep;
            continue;
        }
        if (t.type == XT_CLOSE && tag_is(&t, "table-row")) {
            int has_text = 0;
            for (int i = 0; i < row.n; i++) if (row.v[i].text) has_text = 1;
            /* repeated rows: content is copied, styles only when the block is small */
            int copies = has_text ? (rowrep < 10000 ? rowrep : 10000) : (rowrep <= 100 ? rowrep : 0);
            for (int k = 0; k < copies && r + k < VX_MAX_ROWS; k++)
                for (int i = 0; i < row.n; i++) {
                    PCell *pc = &row.v[i];
                    if (!pc->text && pc->rep > 100) continue;
                    for (int j = 0; j < pc->rep && pc->col + j < VX_MAX_COLS; j++) {
                        if (pc->text) cell_set(s, r + k, pc->col + j, pc->text);
                        if (pc->fmt) cell_set_fmt(s, r + k, pc->col + j, pc->fmt);
                        if (!style_empty(pc->st)) cell_set_style(s, r + k, pc->col + j, pc->st);
                    }
                }
            r += rowrep;
            prow_clear(&row);
            continue;
        }
        if (is_open(&t) && (tag_is(&t, "table-cell") || tag_is(&t, "covered-table-cell"))) {
            cellrep = xattr(&t, "number-columns-repeated", v, sizeof v) ? atoi(v) : 1;
            if (cellrep < 1) cellrep = 1;
            if (!xattr(&t, "value-type", vtype, sizeof vtype)) vtype[0] = 0;
            if (!xattr(&t, "value", value, sizeof value)) value[0] = 0;
            if (!xattr(&t, "date-value", dval, sizeof dval)) dval[0] = 0;
            if (!xattr(&t, "time-value", tval, sizeof tval)) tval[0] = 0;
            if (!xattr(&t, "boolean-value", bval, sizeof bval)) bval[0] = 0;
            free(formula); formula = NULL;
            free(cstyle); cstyle = NULL;
            free(sval); sval = NULL;
            sval_set = 0;
            /* the formula attribute can be long: copy it out separately */
            {
                Buf fb = {0};
                const char *p = t.attrs, *end = t.attrs + t.alen;
                const char *key = memmem(p, (size_t)t.alen, "formula=", 8);
                if (key) {
                    char q = key[8];
                    const char *vs = key + 9, *ve = vs;
                    while (ve < end && *ve != q) ve++;
                    xml_decode(&fb, vs, (int)(ve - vs), 0);
                    formula = buf_take(&fb);
                }
                key = memmem(p, (size_t)t.alen, "string-value=", 13);
                if (key) {
                    char q = key[13];
                    const char *vs = key + 14, *ve = vs;
                    while (ve < end && *ve != q) ve++;
                    xml_decode(&fb, vs, (int)(ve - vs), 0);
                    sval = buf_take(&fb);
                    sval_set = 1;
                }
            }
            if (xattr(&t, "style-name", v, sizeof v)) cstyle = xstrdup(v);
            buf_reset(&text);
            paras = in_p = 0;
            if (t.type == XT_OPEN) { in_cell = 1; continue; }
            goto finish;
        }
        if (in_cell) {
            if (is_open(&t) && tag_is(&t, "annotation")) { in_note = t.type == XT_OPEN; continue; }
            if (is_open(&t) && tag_is(&t, "p")) { if (paras++) buf_putc(&text, '\n'); in_p = t.type == XT_OPEN; continue; }
            if (t.type == XT_CLOSE && tag_is(&t, "p")) { in_p = 0; continue; }
            if (is_open(&t) && tag_is(&t, "s")) {
                int n = xattr(&t, "c", v, sizeof v) ? atoi(v) : 1;
                for (int i = 0; i < n && i < 1000; i++) buf_putc(&text, ' ');
                continue;
            }
            if (is_open(&t) && tag_is(&t, "tab")) { buf_putc(&text, '\t'); continue; }
            if (is_open(&t) && tag_is(&t, "line-break")) { buf_putc(&text, '\n'); continue; }
            if (t.type == XT_TEXT) { if (in_p) text_append(&text, &t, 0); continue; }
            if (t.type == XT_CLOSE && (tag_is(&t, "table-cell") || tag_is(&t, "covered-table-cell"))) { in_cell = 0; goto finish; }
            continue;
        }
        continue;
    finish: {
            char *ct = NULL;
            const char *deffmt = NULL;
            if (formula && *formula) ct = odf_to_formula(formula);
            else if (!strcmp(vtype, "float") || !strcmp(vtype, "percentage") || !strcmp(vtype, "currency")) {
                char num[64];
                snprintf(num, sizeof num, "%.15g", strtod(value, NULL));
                ct = xstrdup(num);
            } else if (!strcmp(vtype, "date")) ct = date_text(dval, &deffmt);
            else if (!strcmp(vtype, "time")) { ct = time_text(tval); deffmt = "time"; }
            else if (!strcmp(vtype, "boolean")) ct = xstrdup(!strcmp(bval, "true") ? "TRUE" : "FALSE");
            else {
                const char *str = sval_set ? sval : text.d;
                if (str && *str) {
                    Buf b = {0};
                    if (needs_quote(str)) buf_putc(&b, '\'');
                    buf_puts(&b, str);
                    ct = buf_take(&b);
                }
            }
            const char *sn = cstyle ? cstyle : (c < ncoldef ? coldef[c] : NULL);
            CStyle *rs = sn ? resolve(S, sn) : NULL;
            PCell pc;
            memset(&pc, 0, sizeof pc);
            pc.col = c;
            pc.rep = cellrep;
            pc.text = ct;
            if (rs && rs->rfmt) pc.fmt = xstrdup(rs->rfmt);
            else if (ct && deffmt) pc.fmt = xstrdup(deffmt);
            if (rs) pc.st = rs->rst;
            if (pc.text || pc.fmt || !style_empty(pc.st)) prow_push(&row, pc);
            c += cellrep;
        }
    }
    prow_clear(&row);
    free(row.v);
    for (int i = 0; i < ncoldef; i++) free(coldef[i]);
    free(formula); free(cstyle); free(sval); free(text.d);
}

Workbook *ods_load(const char *path, char *err, size_t errlen) {
    size_t n;
    char *raw = read_file(path, &n, err, errlen);
    if (!raw) return NULL;
    Zip z = { (const unsigned char *)raw, n };
    char *content = zip_get(&z, "content.xml");
    if (!content) { snprintf(err, errlen, "%s: not a readable .ods file", path); free(raw); return NULL; }
    char *styles = zip_get(&z, "styles.xml");
    char *settings = zip_get(&z, "settings.xml");
    Styles S;
    memset(&S, 0, sizeof S);
    parse_styles(styles, &S);     /* named styles first, automatic styles may refer to them */
    parse_styles(content, &S);
    Workbook *w = wb_new();
    parse_content(w, content, &S);
    if (!w->n) wb_add_sheet(w, "Sheet1", -1);
    parse_settings(w, settings);
    styles_free(&S);
    free(content); free(styles); free(settings); free(raw);
    calc_gen++;
    return w;
}

/* ======================= writing ======================= */

typedef struct { char *fmt; CellStyle st; } Key;
typedef struct { Key *v; int n; } Keys;

static int key_index(Keys *K, const char *fmt, CellStyle st) {
    if (!fmt && style_empty(st)) return 0;
    for (int i = 0; i < K->n; i++) {
        Key *k = &K->v[i];
        if (((!k->fmt && !fmt) || (k->fmt && fmt && !strcmp(k->fmt, fmt))) && !memcmp(&k->st, &st, sizeof st)) return i + 1;
    }
    K->v = xrealloc(K->v, (size_t)(K->n + 1) * sizeof(Key));
    K->v[K->n].fmt = fmt ? xstrdup(fmt) : NULL;
    K->v[K->n].st = st;
    return ++K->n;
}

static void put_rgb(Buf *b, int c) {
    const unsigned char *p = vx_palette[c];
    buf_printf(b, "#%02x%02x%02x", p[0], p[1], p[2]);
}

static void num_text(Buf *b, const char *s) {
    if (!*s) return;
    buf_puts(b, "<number:text>");
    xml_esc(b, s);
    buf_puts(b, "</number:text>");
}

/* the body of a number style for our format (without the outer element) */
static void num_body(Buf *b, const FmtInfo *f) {
    num_text(b, f->prefix);
    buf_printf(b, "<number:number number:decimal-places=\"%d\" number:min-decimal-places=\"%d\" number:min-integer-digits=\"1\"%s/>",
               f->dec, f->dec, f->thou ? " number:grouping=\"true\"" : "");
    if (f->pct) num_text(b, "%");
    num_text(b, f->suffix);
}

static int date_body(Buf *b, const char *strf) {
    int has_date = 0;
    Buf lit = {0};
#define FLUSH() do { if (lit.len) { num_text(b, lit.d); buf_reset(&lit); } } while (0)
    for (const char *p = strf; *p; p++) {
        if (*p != '%' || !p[1]) { buf_putc(&lit, *p); continue; }
        p++;
        const char *el = NULL;
        switch (*p) {
        case 'Y': el = "<number:year number:style=\"long\"/>"; has_date = 1; break;
        case 'y': el = "<number:year/>"; has_date = 1; break;
        case 'm': el = "<number:month number:style=\"long\"/>"; has_date = 1; break;
        case 'b': case 'h': el = "<number:month number:textual=\"true\"/>"; has_date = 1; break;
        case 'B': el = "<number:month number:textual=\"true\" number:style=\"long\"/>"; has_date = 1; break;
        case 'd': el = "<number:day number:style=\"long\"/>"; has_date = 1; break;
        case 'e': el = "<number:day/>"; has_date = 1; break;
        case 'a': el = "<number:day-of-week/>"; has_date = 1; break;
        case 'A': el = "<number:day-of-week number:style=\"long\"/>"; has_date = 1; break;
        case 'H': el = "<number:hours number:style=\"long\"/>"; break;
        case 'M': el = "<number:minutes number:style=\"long\"/>"; break;
        case 'S': el = "<number:seconds number:style=\"long\"/>"; break;
        case 'p': el = "<number:am-pm/>"; break;
        case 'F':
            FLUSH();
            buf_puts(b, "<number:year number:style=\"long\"/><number:text>-</number:text><number:month number:style=\"long\"/>"
                        "<number:text>-</number:text><number:day number:style=\"long\"/>");
            has_date = 1;
            continue;
        case '%': buf_putc(&lit, '%'); continue;
        default: buf_putc(&lit, '%'); buf_putc(&lit, *p); continue;
        }
        FLUSH();
        buf_puts(b, el);
    }
    FLUSH();
#undef FLUSH
    free(lit.d);
    return has_date;
}

static void write_number_style(Buf *b, int idx, const char *fmt, int neg) {
    FmtInfo f;
    if (!fmt_info(fmt, &f)) return;
    if (f.kind == 2) {
        Buf body = {0};
        int has_date = date_body(&body, f.strf);
        const char *el = has_date ? "number:date-style" : "number:time-style";
        buf_printf(b, "<%s style:name=\"N%d\">%s</%s>", el, idx, body.d ? body.d : "", el);
        free(body.d);
        return;
    }
    const char *el = f.pct ? "number:percentage-style" : "number:number-style";
    if (!neg) {
        buf_printf(b, "<%s style:name=\"N%d\">", el, idx);
        num_body(b, &f);
        buf_printf(b, "</%s>", el);
        return;
    }
    /* negative numbers in a color: positive section + mapped main section */
    buf_printf(b, "<%s style:name=\"N%dP0\">", el, idx);
    num_body(b, &f);
    buf_printf(b, "</%s><%s style:name=\"N%d\"><style:text-properties fo:color=\"", el, el, idx);
    put_rgb(b, neg);
    buf_puts(b, "\"/>");
    num_text(b, "-");
    num_body(b, &f);
    buf_printf(b, "<style:map style:condition=\"value()&gt;=0\" style:apply-style-name=\"N%dP0\"/></%s>", idx, el);
}

static void odf_text(Buf *b, const char *s) {
    buf_puts(b, "<text:p>");
    int at_start = 1;
    while (*s) {
        if (*s == '\n') { buf_puts(b, "</text:p><text:p>"); at_start = 1; s++; continue; }
        if (*s == '\t') { buf_puts(b, "<text:tab/>"); at_start = 0; s++; continue; }
        if (*s == ' ') {
            int k = 0;
            while (s[k] == ' ') k++;
            if (!at_start) { buf_putc(b, ' '); k--; }      /* ODF collapses runs of spaces */
            if (k == 1) buf_puts(b, "<text:s/>");
            else if (k > 1) buf_printf(b, "<text:s text:c=\"%d\"/>", k);
            s += at_start ? k : k + 1;
            at_start = 0;
            continue;
        }
        char one[2] = { *s, 0 };
        if ((unsigned char)*s >= 32) xml_esc(b, one);
        at_start = 0;
        s++;
    }
    buf_puts(b, "</text:p>");
}

static void iso_datetime(double serial, char *out, size_t sz) {
    int y, m, d;
    double day = floor(serial);
    long secs = lround((serial - day) * 86400);
    if (secs >= 86400) { day++; secs -= 86400; }
    serial_ymd(day, &y, &m, &d);
    if (secs) snprintf(out, sz, "%04d-%02d-%02dT%02ld:%02ld:%02ld", y, m, d, secs / 3600, secs / 60 % 60, secs % 60);
    else snprintf(out, sz, "%04d-%02d-%02d", y, m, d);
}

static void write_cell(Buf *b, Sheet *s, int r, int c, Cell *x, Keys *K, int rep) {
    buf_puts(b, "<table:table-cell");
    if (rep > 1) buf_printf(b, " table:number-columns-repeated=\"%d\"", rep);
    if (!x) { buf_puts(b, "/>"); return; }
    const char *fmt = cell_fmt(x);
    int ki = key_index(K, fmt, x->st);
    if (ki) buf_printf(b, " table:style-name=\"ce%d\"", ki);
    if (!x->text) { buf_puts(b, "/>"); return; }
    const Value *v = eval_cell(s, r, c);
    if (is_formula(x->text)) {
        char *f = formula_to_odf(x->text);
        buf_puts(b, " table:formula=\"");
        xml_esc(b, f);
        buf_putc(b, '"');
        free(f);
    }
    char shown[1024];
    int al;
    format_value(v, fmt, 1000, shown, sizeof shown, &al);
    FmtInfo fi;
    int kind = fmt && fmt_info(fmt, &fi) ? fi.kind : 0;
    switch (v->type) {
    case V_NUM:
        if (kind == 2 && !strcmp(fmt, "time") && v->num >= 0 && v->num < 1) {
            long secs = lround(v->num * 86400);
            buf_printf(b, " office:value-type=\"time\" office:time-value=\"PT%02ldH%02ldM%02ldS\"", secs / 3600, secs / 60 % 60, secs % 60);
        } else if (kind == 2) {
            char iso[40];
            iso_datetime(v->num, iso, sizeof iso);
            buf_printf(b, " office:value-type=\"date\" office:date-value=\"%s\"", iso);
        } else {
            buf_printf(b, " office:value-type=\"%s\" office:value=\"%.17g\"", kind == 1 && fi.pct ? "percentage" : "float", v->num);
        }
        break;
    case V_BOOL:
        buf_printf(b, " office:value-type=\"boolean\" office:boolean-value=\"%s\"", v->num ? "true" : "false");
        break;
    case V_STR:
        buf_puts(b, " office:value-type=\"string\"");
        break;
    case V_ERR:
        buf_puts(b, " office:value-type=\"string\" office:string-value=\"\"");
        break;
    default:
        if (is_formula(x->text)) buf_puts(b, " office:value-type=\"float\" office:value=\"0\"");
        break;
    }
    buf_putc(b, '>');
    odf_text(b, v->type == V_STR ? v->str : shown);
    buf_puts(b, "</table:table-cell>");
}

static int cell_same(Cell *a, Cell *b) {   /* both empty and unstyled */
    return (!a || !cell_used(a)) && (!b || !cell_used(b));
}

static void write_table(Buf *b, Sheet *s, Keys *K, int *colw_style, int *ncolw) {
    int mr = -1, mc = -1;
    for (int r = 0; r < s->nrows; r++)
        for (int c = 0; c < s->rows[r].n; c++)
            if (cell_used(&s->rows[r].c[c])) { if (r > mr) mr = r; if (c > mc) mc = c; }
    int lastw = -1;
    for (int c = 0; c < s->ncolw; c++) if (s->colw[c] > 0) lastw = c;
    int ncols = (mc > lastw ? mc : lastw) + 1;
    if (ncols < 1) ncols = 1;
    buf_puts(b, "<table:table table:name=\"");
    xml_esc(b, s->name);
    buf_puts(b, "\">");
    for (int c = 0; c < ncols;) {
        int w = col_width(s, c), k = 1;
        while (c + k < ncols && col_width(s, c + k) == w) k++;
        int si;
        for (si = 0; si < *ncolw && colw_style[si] != w; si++) ;
        if (si == *ncolw && *ncolw < 512) colw_style[(*ncolw)++] = w;
        buf_printf(b, "<table:table-column table:style-name=\"co%d\"", si + 1);
        if (k > 1) buf_printf(b, " table:number-columns-repeated=\"%d\"", k);
        buf_puts(b, "/>");
        c += k;
    }
    if (mr < 0) buf_puts(b, "<table:table-row><table:table-cell/></table:table-row>");
    for (int r = 0; r <= mr;) {
        int last = -1;
        Row *row = r < s->nrows ? &s->rows[r] : NULL;
        for (int c = 0; row && c < row->n; c++) if (cell_used(&row->c[c])) last = c;
        if (last < 0) {                                         /* run of empty rows */
            int k = 1;
            while (r + k <= mr && row_last_col(s, r + k) < 0) {
                int any = 0;
                Row *rr = &s->rows[r + k];
                for (int c = 0; c < rr->n && !any; c++) if (cell_used(&rr->c[c])) any = 1;
                if (any) break;
                k++;
            }
            if (k > 1) buf_printf(b, "<table:table-row table:number-rows-repeated=\"%d\"><table:table-cell/></table:table-row>", k);
            else buf_puts(b, "<table:table-row><table:table-cell/></table:table-row>");
            r += k;
            continue;
        }
        buf_puts(b, "<table:table-row>");
        for (int c = 0; c <= last;) {
            Cell *x = &row->c[c];
            if (!cell_used(x)) {
                int k = 1;
                while (c + k <= last && cell_same(x, &row->c[c + k])) k++;
                write_cell(b, s, r, c, NULL, K, k);
                c += k;
                continue;
            }
            write_cell(b, s, r, c, x, K, 1);
            c++;
        }
        buf_puts(b, "</table:table-row>");
        r++;
    }
    buf_puts(b, "</table:table>");
}

#define NS_OFFICE "xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\""
#define NS_ALL NS_OFFICE \
    " xmlns:style=\"urn:oasis:names:tc:opendocument:xmlns:style:1.0\"" \
    " xmlns:text=\"urn:oasis:names:tc:opendocument:xmlns:text:1.0\"" \
    " xmlns:table=\"urn:oasis:names:tc:opendocument:xmlns:table:1.0\"" \
    " xmlns:number=\"urn:oasis:names:tc:opendocument:xmlns:datastyle:1.0\"" \
    " xmlns:fo=\"urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0\"" \
    " xmlns:of=\"urn:oasis:names:tc:opendocument:xmlns:of:1.2\""

int ods_save(Workbook *w, const char *path, char *err, size_t errlen) {
    Keys K = {0};
    int colw_style[512], ncolw = 0;
    Buf tables = {0}, content = {0}, settings = {0};

    for (int i = 0; i < w->n; i++) write_table(&tables, w->sheets[i], &K, colw_style, &ncolw);

    buf_puts(&content, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-content " NS_ALL
                       " office:version=\"1.3\"><office:automatic-styles>");
    for (int i = 0; i < ncolw; i++)
        buf_printf(&content, "<style:style style:name=\"co%d\" style:family=\"table-column\">"
                             "<style:table-column-properties fo:break-before=\"auto\" style:column-width=\"%.3fcm\"/></style:style>",
                   i + 1, colw_style[i] * CM_PER_CHAR);
    for (int i = 0; i < K.n; i++) {
        Key *k = &K.v[i];
        FmtInfo f;
        int neg = k->fmt && fmt_info(k->fmt, &f) && f.kind == 1 ? k->st.neg : 0;
        if (k->fmt) write_number_style(&content, i + 1, k->fmt, neg);
        buf_printf(&content, "<style:style style:name=\"ce%d\" style:family=\"table-cell\" style:parent-style-name=\"Default\"", i + 1);
        if (k->fmt && fmt_info(k->fmt, &f)) buf_printf(&content, " style:data-style-name=\"N%d\"", i + 1);
        buf_putc(&content, '>');
        if (k->st.bg) {
            buf_puts(&content, "<style:table-cell-properties fo:background-color=\"");
            put_rgb(&content, k->st.bg);
            buf_puts(&content, "\"/>");
        }
        if (k->st.attr || k->st.fg) {
            buf_puts(&content, "<style:text-properties");
            if (k->st.attr & ST_BOLD) buf_puts(&content, " fo:font-weight=\"bold\" style:font-weight-asian=\"bold\" style:font-weight-complex=\"bold\"");
            if (k->st.attr & ST_ITALIC) buf_puts(&content, " fo:font-style=\"italic\" style:font-style-asian=\"italic\" style:font-style-complex=\"italic\"");
            if (k->st.attr & ST_UNDERLINE) buf_puts(&content, " style:text-underline-style=\"solid\" style:text-underline-width=\"auto\" style:text-underline-color=\"font-color\"");
            if (k->st.fg) { buf_puts(&content, " fo:color=\""); put_rgb(&content, k->st.fg); buf_putc(&content, '"'); }
            buf_puts(&content, "/>");
        }
        buf_puts(&content, "</style:style>");
    }
    buf_puts(&content, "</office:automatic-styles><office:body><office:spreadsheet>");
    buf_puts(&content, tables.d ? tables.d : "");
    buf_puts(&content, "</office:spreadsheet></office:body></office:document-content>");

    buf_puts(&settings, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-settings " NS_OFFICE
                        " xmlns:config=\"urn:oasis:names:tc:opendocument:xmlns:config:1.0\""
                        " xmlns:ooo=\"http://openoffice.org/2004/office\" office:version=\"1.3\">"   /* "ooo:view-settings" needs it */
                        "<office:settings><config:config-item-set config:name=\"ooo:view-settings\">"
                        "<config:config-item-map-indexed config:name=\"Views\"><config:config-item-map-entry>"
                        "<config:config-item config:name=\"ViewId\" config:type=\"string\">view1</config:config-item>"
                        "<config:config-item-map-named config:name=\"Tables\">");
    for (int i = 0; i < w->n; i++) {
        Sheet *s = w->sheets[i];
        if (!s->frow && !s->fcol) continue;
        buf_puts(&settings, "<config:config-item-map-entry config:name=\"");
        xml_esc(&settings, s->name);
        buf_puts(&settings, "\">");
        int range = s->frow && s->fcol ? 3 : s->frow ? 2 : 1;
#define ITEM(n, ty, v) buf_printf(&settings, "<config:config-item config:name=\"" n "\" config:type=\"" ty "\">%d</config:config-item>", (v))
        ITEM("HorizontalSplitMode", "short", s->fcol ? 2 : 0);
        ITEM("VerticalSplitMode", "short", s->frow ? 2 : 0);
        ITEM("HorizontalSplitPosition", "int", s->fcol);
        ITEM("VerticalSplitPosition", "int", s->frow);
        ITEM("ActiveSplitRange", "short", range);
        ITEM("PositionLeft", "int", 0);
        ITEM("PositionRight", "int", s->fcol);
        ITEM("PositionTop", "int", 0);
        ITEM("PositionBottom", "int", s->frow);
#undef ITEM
        buf_puts(&settings, "</config:config-item-map-entry>");
    }
    buf_puts(&settings, "</config:config-item-map-named><config:config-item config:name=\"ActiveTable\" config:type=\"string\">");
    xml_esc(&settings, w->sheets[w->cur]->name);
    buf_puts(&settings, "</config:config-item></config:config-item-map-entry></config:config-item-map-indexed>"
                        "</config:config-item-set></office:settings></office:document-settings>");

    ZipW z;
    zw_init(&z);
    int ok = zw_add(&z, "mimetype", "application/vnd.oasis.opendocument.spreadsheet", 1)   /* must be first, uncompressed */
          && zw_add(&z, "META-INF/manifest.xml",
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<manifest:manifest xmlns:manifest=\"urn:oasis:names:tc:opendocument:xmlns:manifest:1.0\" manifest:version=\"1.3\">"
                    "<manifest:file-entry manifest:full-path=\"/\" manifest:version=\"1.3\" manifest:media-type=\"application/vnd.oasis.opendocument.spreadsheet\"/>"
                    "<manifest:file-entry manifest:full-path=\"content.xml\" manifest:media-type=\"text/xml\"/>"
                    "<manifest:file-entry manifest:full-path=\"styles.xml\" manifest:media-type=\"text/xml\"/>"
                    "<manifest:file-entry manifest:full-path=\"settings.xml\" manifest:media-type=\"text/xml\"/>"
                    "<manifest:file-entry manifest:full-path=\"meta.xml\" manifest:media-type=\"text/xml\"/>"
                    "</manifest:manifest>", 0)
          && zw_add(&z, "content.xml", content.d, 0)
          && zw_add(&z, "styles.xml",
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-styles " NS_ALL " office:version=\"1.3\">"
                    "<office:styles><style:default-style style:family=\"table-cell\"/>"
                    "<style:style style:name=\"Default\" style:family=\"table-cell\"/></office:styles></office:document-styles>", 0)
          && zw_add(&z, "settings.xml", settings.d, 0)
          && zw_add(&z, "meta.xml",
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-meta " NS_OFFICE
                    " xmlns:meta=\"urn:oasis:names:tc:opendocument:xmlns:meta:1.0\" office:version=\"1.3\">"
                    "<office:meta><meta:generator>vimxel</meta:generator></office:meta></office:document-meta>", 0);
    if (ok) ok = zw_write(&z, path, err, errlen);
    else snprintf(err, errlen, "%s: compression failed", path);
    zw_free(&z);
    free(tables.d); free(content.d); free(settings.d);
    for (int i = 0; i < K.n; i++) free(K.v[i].fmt);
    free(K.v);
    return ok;
}
