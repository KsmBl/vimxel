#ifndef VIMXEL_H
#define VIMXEL_H

#include <stddef.h>

#define VX_MAX_ROWS     1048576    /* same as Excel */
#define VX_MAX_COLS     18278      /* A .. ZZZ */
#define VX_DEFAULT_COLW 10
#define VX_NAME_LEN     64

/* ---------- values ---------- */

enum { V_EMPTY = 0, V_NUM, V_STR, V_BOOL, V_ERR };

typedef struct {
    int type;
    double num;         /* V_NUM, V_BOOL (0/1) */
    char *str;          /* V_STR: owned */
    const char *err;    /* V_ERR: static error code like "#REF!" */
} Value;

/* colors: 0 = terminal default, 1..8 = black red green yellow blue magenta cyan white */
enum { ST_BOLD = 1, ST_ITALIC = 2, ST_UNDERLINE = 4 };

typedef struct {
    unsigned char fg, bg, attr, neg;   /* neg: fg color used for negative numbers */
} CellStyle;

typedef struct {
    char *text;         /* raw content as typed; NULL = empty */
    char *fmt;          /* number format spec, NULL = general */
    CellStyle st;
    Value val;          /* cached evaluated value */
    unsigned gen;       /* calc generation of cached value */
    unsigned char busy; /* currently being evaluated (cycle detection) */
} Cell;

typedef struct { Cell *c; int n; } Row;

typedef struct {
    char name[VX_NAME_LEN];
    Row *rows; int nrows;
    int *colw; int ncolw;
    int cr, cc, top, left;   /* cursor and scroll position */
    int frow, fcol;          /* frozen rows / columns */
} Sheet;

typedef struct {
    Sheet **sheets; int n; int cur;
} Workbook;

extern Workbook *wb;
extern unsigned calc_gen;
extern int default_colw;

/* ---------- util (sheet.c) ---------- */

void *xmalloc(size_t n);
void *xcalloc(size_t a, size_t b);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);

typedef struct { char *d; size_t len, cap; } Buf;
void buf_putn(Buf *b, const char *s, size_t n);
void buf_putc(Buf *b, char c);
void buf_puts(Buf *b, const char *s);
void buf_printf(Buf *b, const char *fmt, ...);
char *buf_take(Buf *b);

/* ---------- sheets & workbook (sheet.c) ---------- */

Sheet *sheet_new(const char *name);
void sheet_free(Sheet *s);
Cell *cell_get(Sheet *s, int r, int c);
Cell *cell_ensure(Sheet *s, int r, int c);
const char *cell_text(Sheet *s, int r, int c);
void cell_set(Sheet *s, int r, int c, const char *text);   /* keeps format & style */
void cell_set_fmt(Sheet *s, int r, int c, const char *fmt);
void cell_set_style(Sheet *s, int r, int c, CellStyle st);
int cell_used(const Cell *c);                               /* text, format or style */
int style_empty(CellStyle st);
int col_width(Sheet *s, int c);
void set_col_width(Sheet *s, int c, int w);
int row_last_col(Sheet *s, int r);
void sheet_extent(Sheet *s, int *maxr, int *maxc);

/* structural edits: also rewrite references in every formula of the workbook */
void insert_rows(Sheet *s, int at, int n);
void delete_rows(Sheet *s, int at, int n);
void insert_cols(Sheet *s, int at, int n);
void delete_cols(Sheet *s, int at, int n);

Workbook *wb_new(void);
void wb_free(Workbook *w);
Sheet *wb_add_sheet(Workbook *w, const char *name, int at);
void wb_remove_sheet(Workbook *w, int idx);
Sheet *wb_find_sheet(Workbook *w, const char *name);
void wb_rename_sheet(Workbook *w, int idx, const char *name);

char *wb_serialize(Workbook *w);
Workbook *wb_deserialize(const char *data);
int is_csv_path(const char *path);
int is_xlsx_path(const char *path);
char *read_file(const char *path, size_t *len, char *err, size_t errlen);
int wb_save(Workbook *w, const char *path, char *err, size_t errlen);
Workbook *wb_load(const char *path, char *err, size_t errlen);

/* ---------- formulas (formula.c) ---------- */

void val_free(Value *v);
Value val_copy(const Value *v);
int parse_number(const char *s, double *out);
int is_formula(const char *t);
const Value *eval_cell(Sheet *s, int r, int c);
void format_value(const Value *v, const char *fmt, int width, char *out, size_t outsz, int *align);
void format_plain(const Value *v, char *out, size_t outsz);
int value_cmp(const Value *a, const Value *b);

/* number formats: "0.00", "#,##0", "0%", "#,##0.00 €", "$#,##0.00", "date",
   "date:%d.%m.%Y", "time", "datetime", aliases "%", "€", "$", ",", "general" */
int fmt_valid(const char *fmt);

typedef struct {
    int kind;                  /* 1 numeric, 2 date/time */
    char prefix[24], suffix[24];
    int dec, thou, pct;
    const char *strf;          /* kind 2: strftime pattern */
} FmtInfo;
int fmt_info(const char *fmt, FmtInfo *fi);   /* 0 for general or an invalid spec */
const char *fmt_normalize(const char *fmt);   /* expands aliases; NULL for general */
const char *cell_fmt(const Cell *c);           /* explicit or automatic (typed dates) */
int fmt_to_excel(const char *fmt, int neg, char *out, size_t sz);

/* dates are Excel serial numbers: days since 1899-12-30 */
double date_serial(int y, int m, int d);
void serial_ymd(double serial, int *y, int *m, int *d);
int parse_date_literal(const char *s, double *serial, const char **style);
void format_date(double serial, const char *strf, char *out, size_t sz);

void col_name(int c, char *out);
int parse_cell_ref(const char *s, int *r, int *c);
int parse_location(const char *s, char *sheet, int *has_sheet, int *r, int *c);

typedef struct {
    char sheet[VX_NAME_LEN];
    int has_sheet;
    int col, row, absc, absr;
} RefTok;

/* b is NULL for a single reference, else the end of a range a:b.
   return 0 to replace the reference with #REF! */
typedef int (*RefFn)(void *ctx, RefTok *a, RefTok *b);
char *rewrite_refs(const char *formula, RefFn fn, void *ctx);
char *shift_formula(const char *text, int dr, int dc);
char *formula_to_odf(const char *formula);    /* "=A1+B2" -> "of:=[.A1]+[.B2]" */

/* ---------- xlsx (xlsx.c) ---------- */

Workbook *xlsx_load(const char *path, char *err, size_t errlen);
int xlsx_save(Workbook *w, const char *path, char *err, size_t errlen);

/* ---------- OpenDocument spreadsheet (ods.c) ---------- */

int is_ods_path(const char *path);             /* .ods (also accepts .osd) */
Workbook *ods_load(const char *path, char *err, size_t errlen);
int ods_save(Workbook *w, const char *path, char *err, size_t errlen);

#endif
