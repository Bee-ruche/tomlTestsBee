/* A reader of the TOML subset described in toml.h: the tree, the parser, the
 * merge, the path lookup and the JSON writer. C99, standard library only, no
 * global state. */

#include "toml.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum kind { K_TABLE, K_ARRAY, K_STRING, K_INTEGER, K_BOOLEAN, K_DATETIME };

/* The fields of a date, a time or a date-time. A date-time with an offset
 * keeps the UTC time in these fields and sets has_offset. */
struct date_fields {
    int has_date, has_time, has_offset;
    int year, month, day, hour, minute, second;
    int frac_len;                /* digits of the fraction, zeros at the end dropped */
    char frac[9];
};

/* One key of a table and its value. The key is a copy, not NUL-terminated. */
struct entry {
    char *key;
    size_t key_len;
    toml_value *value;
};

struct toml_value {
    int kind;
    int closed;                  /* table: defined by a header, an inline table or a dotted key */
    int aot;                     /* array: an array of tables, made by a double-bracket header */
    size_t count, cap;          /* table: entries; array: items */
    struct entry *entries;
    toml_value **items;
    char *text;                  /* string bytes */
    size_t text_len;
    long long integer;           /* integer, or a boolean as 0 or 1 */
    struct date_fields date;
};

/* A growing buffer of bytes. */
struct buf {
    char *data;
    size_t len, cap;
};

/* Appends n bytes to b; 0 if out of memory. */
static int buf_add(struct buf *b, const char *s, size_t n)
{
    size_t cap = b->cap;

    if (n > SIZE_MAX - b->len)
        return 0;
    if (b->len + n > cap) {
        size_t need = b->len + n;
        char *moved;

        if (cap < 64)
            cap = 64;
        while (cap < need)
            cap = cap > SIZE_MAX / 2 ? need : cap * 2;
        moved = realloc(b->data, cap);
        if (!moved)
            return 0;
        b->data = moved;
        b->cap = cap;
    }
    if (n)
        memcpy(b->data + b->len, s, n);
    b->len += n;
    return 1;
}

static int buf_char(struct buf *b, int c)
{
    char ch = (char)c;

    return buf_add(b, &ch, 1);
}

static void buf_free(struct buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

/* The segments of a dotted key. */
struct keys {
    struct buf *seg;
    size_t n, cap;
};

static void keys_free(struct keys *ks)
{
    size_t i;

    for (i = 0; i < ks->n; i++)
        buf_free(&ks->seg[i]);
    free(ks->seg);
    ks->seg = NULL;
    ks->n = ks->cap = 0;
}

/* The state of one parse. The error is a code and the byte offset where it
 * begins; toml_parse turns the offset into a line and a column. */
struct parser {
    const char *src;
    size_t len, pos;
    toml_value *root, *cur;      /* the root table, and the table key-values go to */
    size_t cur_lvl;              /* the level of cur, the root being 0 */
    toml_error_code code;
    size_t fail_at;
};

/* Records an error and returns 0. */
static int fail(struct parser *p, toml_error_code code, size_t where)
{
    p->code = code;
    p->fail_at = where;
    return 0;
}

static int oom(struct parser *p)
{
    return fail(p, TOML_ERR_OUT_OF_MEMORY, p->pos);
}

/* The byte at i, or -1 past the end. */
static int at(const struct parser *p, size_t i)
{
    return i < p->len ? (unsigned char)p->src[i] : -1;
}

static int is_digit(int c)
{
    return c >= '0' && c <= '9';
}

/* A bare key byte, which is also one of the bytes of a number or a word. */
static int is_bare(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) ||
           c == '_' || c == '-';
}

static int is_token(int c)
{
    return is_bare(c) || c == '.' || c == '+';
}

/* The value of the digit c in radix, or -1. */
static int digit_in(int c, int radix)
{
    int v;

    if (c >= '0' && c <= '9')
        v = c - '0';
    else if (c >= 'a' && c <= 'f')
        v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
        v = c - 'A' + 10;
    else
        return -1;
    return v < radix ? v : -1;
}

static char *dup_bytes(const char *s, size_t n)
{
    char *c = malloc(n ? n : 1);

    if (c && n)
        memcpy(c, s, n);
    return c;
}

static toml_value *alloc_value(int kind)
{
    toml_value *v = calloc(1, sizeof *v);

    if (v)
        v->kind = kind;
    return v;
}

/* A new value for the parser; NULL with the error set if out of memory. */
static toml_value *node(struct parser *p, int kind)
{
    toml_value *v = alloc_value(kind);

    if (!v)
        oom(p);
    return v;
}

static void free_value(toml_value *v)
{
    size_t i;

    if (!v)
        return;
    if (v->kind == K_TABLE) {
        for (i = 0; i < v->count; i++) {
            free(v->entries[i].key);
            free_value(v->entries[i].value);
        }
        free(v->entries);
    } else if (v->kind == K_ARRAY) {
        for (i = 0; i < v->count; i++)
            free_value(v->items[i]);
        free(v->items);
    } else if (v->kind == K_STRING) {
        free(v->text);
    }
    free(v);
}

/* The entry of key n bytes long in table t, or NULL. */
static struct entry *table_get(const toml_value *t, const char *key, size_t n)
{
    size_t i;

    for (i = 0; i < t->count; i++) {
        struct entry *e = &t->entries[i];

        if (e->key_len == n && memcmp(e->key, key, n) == 0)
            return e;
    }
    return NULL;
}

/* Adds an entry with a copy of the key and takes v. On failure the caller
 * still owns v. */
static int table_put(toml_value *t, const char *key, size_t n, toml_value *v)
{
    struct entry *e;

    if (t->count == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 8;
        struct entry *moved = realloc(t->entries, cap * sizeof *moved);

        if (!moved)
            return 0;
        t->entries = moved;
        t->cap = cap;
    }
    e = &t->entries[t->count];
    e->key = dup_bytes(key, n);
    if (!e->key)
        return 0;
    e->key_len = n;
    e->value = v;
    t->count++;
    return 1;
}

/* Appends item to array a; on failure the caller still owns item. */
static int array_push(toml_value *a, toml_value *item)
{
    if (a->count == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 8;
        toml_value **moved = realloc(a->items, cap * sizeof *moved);

        if (!moved)
            return 0;
        a->items = moved;
        a->cap = cap;
    }
    a->items[a->count++] = item;
    return 1;
}

/* A deep copy of src, or NULL if out of memory. */
static toml_value *clone_value(const toml_value *src)
{
    toml_value *v = alloc_value(src->kind);
    size_t i;

    if (!v)
        return NULL;
    v->closed = src->closed;
    v->aot = src->aot;
    v->integer = src->integer;
    v->date = src->date;
    if (src->kind == K_STRING) {
        if (src->text_len) {
            v->text = dup_bytes(src->text, src->text_len);
            if (!v->text) {
                free_value(v);
                return NULL;
            }
        }
        v->text_len = src->text_len;
    }
    for (i = 0; i < src->count; i++) {
        toml_value *c;

        if (src->kind == K_TABLE) {
            c = clone_value(src->entries[i].value);
            if (!c || !table_put(v, src->entries[i].key, src->entries[i].key_len, c)) {
                free_value(c);
                free_value(v);
                return NULL;
            }
        } else if (src->kind == K_ARRAY) {
            c = clone_value(src->items[i]);
            if (!c || !array_push(v, c)) {
                free_value(c);
                free_value(v);
                return NULL;
            }
        }
    }
    return v;
}

/* Checks the UTF-8 sequence that starts at pos; *n gets its length. */
static int utf8_seq(struct parser *p, size_t pos, size_t *n)
{
    int lead = at(p, pos), lo = 0x80, hi = 0xBF, need, k;

    if (lead < 0x80) {
        *n = 1;
        return 1;
    }
    if (lead >= 0xC2 && lead <= 0xDF)
        need = 2;
    else if (lead >= 0xE0 && lead <= 0xEF)
        need = 3;
    else if (lead >= 0xF0 && lead <= 0xF4)
        need = 4;
    else
        return fail(p, TOML_ERR_BAD_UTF8, pos);
    /* the second byte has narrower limits after some lead bytes */
    if (lead == 0xE0)
        lo = 0xA0;
    else if (lead == 0xED)
        hi = 0x9F;
    else if (lead == 0xF0)
        lo = 0x90;
    else if (lead == 0xF4)
        hi = 0x8F;
    for (k = 1; k < need; k++) {
        int c = at(p, pos + k);

        if (k == 1 ? (c < lo || c > hi) : (c < 0x80 || c > 0xBF))
            return fail(p, TOML_ERR_BAD_UTF8, pos);
    }
    *n = (size_t)need;
    return 1;
}

static int put_bytes(struct parser *p, struct buf *b, const char *s, size_t n)
{
    if (!buf_add(b, s, n))
        return oom(p);
    return 1;
}

static int put_byte(struct parser *p, struct buf *b, int c)
{
    char ch = (char)c;

    return put_bytes(p, b, &ch, 1);
}

static void skip_blanks(struct parser *p)
{
    while (at(p, p->pos) == ' ' || at(p, p->pos) == '\t')
        p->pos++;
}

/* Skips a comment, which runs to the end of its line; the line end is left. */
static int skip_comment(struct parser *p)
{
    p->pos++;   /* the hash sign */
    for (;;) {
        int c = at(p, p->pos);
        size_t n;

        if (c == -1 || c == '\n' || c == '\r')
            return 1;
        if (c == '\t') {
            p->pos++;
        } else if (c < 0x20 || c == 0x7f) {
            return fail(p, TOML_ERR_UNEXPECTED_BYTE, p->pos);
        } else if (c >= 0x80) {
            if (!utf8_seq(p, p->pos, &n))
                return 0;
            p->pos += n;
        } else {
            p->pos++;
        }
    }
}

/* Skips white space, line ends and comments, as inside an array. */
static int skip_all(struct parser *p)
{
    for (;;) {
        int c = at(p, p->pos);

        if (c == ' ' || c == '\t' || c == '\n') {
            p->pos++;
        } else if (c == '\r') {
            if (at(p, p->pos + 1) != '\n')
                return fail(p, TOML_ERR_UNEXPECTED_BYTE, p->pos);
            p->pos += 2;
        } else if (c == '#') {
            if (!skip_comment(p))
                return 0;
        } else {
            return 1;
        }
    }
}

/* After a value or a header: blanks, an optional comment, then a line end
 * or the end of the input. The line end itself is not consumed. */
static int end_line(struct parser *p)
{
    int c;

    skip_blanks(p);
    if (at(p, p->pos) == '#' && !skip_comment(p))
        return 0;
    c = at(p, p->pos);
    if (c == -1 || c == '\n')
        return 1;
    if (c == '\r' && at(p, p->pos + 1) == '\n')
        return 1;
    return fail(p, TOML_ERR_UNEXPECTED_BYTE, p->pos);
}

/* Encodes the code point v as UTF-8. */
static int put_utf8(struct parser *p, struct buf *b, unsigned long v)
{
    char out[4];
    size_t n;

    if (v < 0x80) {
        out[0] = (char)v;
        n = 1;
    } else if (v < 0x800) {
        out[0] = (char)(0xC0 | (v >> 6));
        out[1] = (char)(0x80 | (v & 0x3F));
        n = 2;
    } else if (v < 0x10000) {
        out[0] = (char)(0xE0 | (v >> 12));
        out[1] = (char)(0x80 | ((v >> 6) & 0x3F));
        out[2] = (char)(0x80 | (v & 0x3F));
        n = 3;
    } else {
        out[0] = (char)(0xF0 | (v >> 18));
        out[1] = (char)(0x80 | ((v >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((v >> 6) & 0x3F));
        out[3] = (char)(0x80 | (v & 0x3F));
        n = 4;
    }
    return put_bytes(p, b, out, n);
}

/* Decodes the escape at pos, a backslash in a basic string. */
static int escape(struct parser *p, struct buf *b)
{
    size_t start = p->pos, k;
    int c = at(p, start + 1), digits = 0, ch = 0;
    unsigned long v = 0;

    switch (c) {
    case 'b': ch = '\b'; break;
    case 't': ch = '\t'; break;
    case 'n': ch = '\n'; break;
    case 'f': ch = '\f'; break;
    case 'r': ch = '\r'; break;
    case '"': ch = '"'; break;
    case '\\': ch = '\\'; break;
    case 'u': digits = 4; break;
    case 'U': digits = 8; break;
    case -1: return fail(p, TOML_ERR_UNEXPECTED_END, p->len);
    default: return fail(p, TOML_ERR_BAD_ESCAPE, start);
    }
    if (!digits) {
        p->pos = start + 2;
        return put_byte(p, b, ch);
    }
    if (p->len - start < (size_t)digits + 1)
        return fail(p, TOML_ERR_BAD_ESCAPE, start);
    for (k = 0; k < (size_t)digits; k++) {
        int h = digit_in((unsigned char)p->src[start + 2 + k], 16);

        if (h < 0)
            return fail(p, TOML_ERR_BAD_ESCAPE, start);
        v = v * 16 + (unsigned long)h;
    }
    if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF))
        return fail(p, TOML_ERR_BAD_ESCAPE, start);
    p->pos = start + 2 + (size_t)digits;
    return put_utf8(p, b, v);
}

/* True if the backslash before j - 1 is the last thing on its line, only
 * blanks standing between. */
static int line_ends_at(const struct parser *p, size_t j)
{
    while (at(p, j) == ' ' || at(p, j) == '\t')
        j++;
    return at(p, j) == '\n' || (at(p, j) == '\r' && at(p, j + 1) == '\n');
}

/* Reads the body of a string, after its opening delimiter, through the
 * closing one, into b. */
static int scan_string(struct parser *p, struct buf *b, int literal, int multi)
{
    int quote = literal ? '\'' : '"';

    if (multi) {   /* a line end right after the opening delimiter is dropped */
        if (at(p, p->pos) == '\n')
            p->pos++;
        else if (at(p, p->pos) == '\r' && at(p, p->pos + 1) == '\n')
            p->pos += 2;
    }
    for (;;) {
        int c = at(p, p->pos);
        size_t n, run;

        if (c == -1)
            return fail(p, TOML_ERR_UNEXPECTED_END, p->len);
        if (c == quote) {
            if (!multi) {
                p->pos++;
                return 1;
            }
            for (run = 0; at(p, p->pos + run) == quote; run++)
                ;
            if (run < 3) {
                for (n = 0; n < run; n++)
                    if (!put_byte(p, b, quote))
                        return 0;
                p->pos += run;
                continue;
            }
            /* the closing delimiter, with up to two quotes before it */
            if (run > 5)
                return fail(p, TOML_ERR_BAD_STRING, p->pos);
            for (n = 3; n < run; n++)
                if (!put_byte(p, b, quote))
                    return 0;
            p->pos += run;
            return 1;
        }
        if (c == '\\' && !literal) {
            if (multi && line_ends_at(p, p->pos + 1)) {
                /* a backslash at the end of a line: skip to the next other byte */
                p->pos++;
                for (;;) {
                    int w = at(p, p->pos);

                    if (w == ' ' || w == '\t' || w == '\n')
                        p->pos++;
                    else if (w == '\r' && at(p, p->pos + 1) == '\n')
                        p->pos += 2;
                    else
                        break;
                }
                continue;
            }
            if (!escape(p, b))
                return 0;
            continue;
        }
        if (c == '\n' || c == '\r') {
            /* a line end is allowed only in a multi-line string, as LF or CR LF */
            if (!multi || (c == '\r' && at(p, p->pos + 1) != '\n'))
                return fail(p, TOML_ERR_BAD_STRING, p->pos);
            if (!put_byte(p, b, c))
                return 0;
            p->pos++;
            continue;
        }
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return fail(p, TOML_ERR_BAD_STRING, p->pos);
        if (c >= 0x80) {
            if (!utf8_seq(p, p->pos, &n) || !put_bytes(p, b, p->src + p->pos, n))
                return 0;
            p->pos += n;
            continue;
        }
        if (!put_byte(p, b, c))
            return 0;
        p->pos++;
    }
}

/* Reads one key segment: a bare key, or a basic or literal string. */
static int parse_segment(struct parser *p, struct buf *b)
{
    int c = at(p, p->pos);

    if (c == -1)
        return fail(p, TOML_ERR_UNEXPECTED_END, p->len);
    if (is_bare(c)) {
        while (is_bare(at(p, p->pos))) {
            if (!put_byte(p, b, at(p, p->pos)))
                return 0;
            p->pos++;
        }
        return 1;
    }
    if (c == '"' || c == '\'') {
        p->pos++;
        return scan_string(p, b, c == '\'', 0);
    }
    return fail(p, TOML_ERR_BAD_KEY, p->pos);
}

/* Reads a dotted key into ks. */
static int parse_key(struct parser *p, struct keys *ks)
{
    for (;;) {
        struct buf *b;

        if (ks->n == ks->cap) {
            size_t cap = ks->cap ? ks->cap * 2 : 4;
            struct buf *moved = realloc(ks->seg, cap * sizeof *moved);

            if (!moved)
                return oom(p);
            ks->seg = moved;
            ks->cap = cap;
        }
        b = &ks->seg[ks->n];
        b->data = NULL;
        b->len = b->cap = 0;
        ks->n++;
        skip_blanks(p);
        if (!parse_segment(p, b))
            return 0;
        skip_blanks(p);
        if (at(p, p->pos) != '.')
            return 1;
        p->pos++;
    }
}

/* Checks the digits at i, n of them. */
static int digits_at(const struct parser *p, size_t i, size_t n)
{
    size_t k;

    for (k = 0; k < n; k++)
        if (!is_digit(at(p, i + k)))
            return 0;
    return 1;
}

static int looks_like_date(const struct parser *p, size_t i)
{
    return digits_at(p, i, 4) && at(p, i + 4) == '-';
}

static int looks_like_time(const struct parser *p, size_t i)
{
    return digits_at(p, i, 2) && at(p, i + 2) == ':';
}

/* Reads n digits into *out. Running out of input is UNEXPECTED_END. */
static int dt_num(struct parser *p, size_t start, int n, int *out)
{
    int k, v = 0;

    for (k = 0; k < n; k++) {
        int c = at(p, p->pos);

        if (c == -1)
            return fail(p, TOML_ERR_UNEXPECTED_END, p->len);
        if (!is_digit(c))
            return fail(p, TOML_ERR_BAD_DATETIME, start);
        v = v * 10 + (c - '0');
        p->pos++;
    }
    *out = v;
    return 1;
}

static int dt_expect(struct parser *p, size_t start, int c)
{
    int got = at(p, p->pos);

    if (got == -1)
        return fail(p, TOML_ERR_UNEXPECTED_END, p->len);
    if (got != c)
        return fail(p, TOML_ERR_BAD_DATETIME, start);
    p->pos++;
    return 1;
}

/* Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's method). */
static long long days_from_civil(long long y, int m, int d)
{
    long long era, yoe, doy, doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

/* The inverse of days_from_civil. */
static void civil_from_days(long long z, long long *year, int *month, int *day)
{
    long long era, doe, yoe, doy, mp;

    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *day = (int)(doy - (153 * mp + 2) / 5 + 1);
    *month = (int)(mp < 10 ? mp + 3 : mp - 9);
    *year = yoe + era * 400 + (*month <= 2);
}

static int days_in_month(int y, int m)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;

    return m == 2 && leap ? 29 : days[m - 1];
}

/* YYYY-MM-DD, checked against the calendar. */
static int dt_date(struct parser *p, size_t start, struct date_fields *d)
{
    int y, m, day;

    if (!dt_num(p, start, 4, &y) || !dt_expect(p, start, '-') ||
        !dt_num(p, start, 2, &m) || !dt_expect(p, start, '-') ||
        !dt_num(p, start, 2, &day))
        return 0;
    if (m < 1 || m > 12 || day < 1 || day > days_in_month(y, m))
        return fail(p, TOML_ERR_BAD_DATETIME, start);
    d->year = y;
    d->month = m;
    d->day = day;
    return 1;
}

/* HH:MM:SS with an optional fraction; a second 60 is refused. */
static int dt_time(struct parser *p, size_t start, struct date_fields *d)
{
    int h, mi, s, n = 0;

    if (!dt_num(p, start, 2, &h) || !dt_expect(p, start, ':') ||
        !dt_num(p, start, 2, &mi) || !dt_expect(p, start, ':') ||
        !dt_num(p, start, 2, &s))
        return 0;
    if (h > 23 || mi > 59 || s > 59)
        return fail(p, TOML_ERR_BAD_DATETIME, start);
    d->hour = h;
    d->minute = mi;
    d->second = s;
    if (at(p, p->pos) == '.') {
        p->pos++;
        for (;;) {
            int c = at(p, p->pos);

            if (!is_digit(c))
                break;
            if (n < 9)
                d->frac[n] = (char)c;   /* digits past the ninth are dropped */
            n++;
            p->pos++;
        }
        if (n == 0)
            return at(p, p->pos) == -1 ? fail(p, TOML_ERR_UNEXPECTED_END, p->len)
                                       : fail(p, TOML_ERR_BAD_DATETIME, start);
        d->frac_len = n < 9 ? n : 9;
        while (d->frac_len > 0 && d->frac[d->frac_len - 1] == '0')
            d->frac_len--;
    }
    return 1;
}

/* Z, or a sign with hours and minutes; *minutes gets the offset. Without an
 * offset nothing is read and the date-time is local. */
static int dt_offset(struct parser *p, size_t start, struct date_fields *d, int *minutes)
{
    int c = at(p, p->pos), sign = 1, hh, mm;

    if (c == 'Z' || c == 'z') {
        p->pos++;
        d->has_offset = 1;
        *minutes = 0;
        return 1;
    }
    if (c != '+' && c != '-')
        return 1;
    if (c == '-')
        sign = -1;
    p->pos++;
    if (!dt_num(p, start, 2, &hh) || !dt_expect(p, start, ':') ||
        !dt_num(p, start, 2, &mm))
        return 0;
    if (hh > 23 || mm > 59)
        return fail(p, TOML_ERR_BAD_DATETIME, start);
    d->has_offset = 1;
    *minutes = sign * (hh * 60 + mm);
    return 1;
}

/* Moves a date-time that is minutes ahead of UTC to UTC. A year outside 0000
 * to 9999 is refused. */
static int to_utc(struct parser *p, size_t start, struct date_fields *d, int minutes)
{
    long long total = days_from_civil(d->year, d->month, d->day) * 1440 +
                      d->hour * 60 + d->minute - minutes;
    long long day = total >= 0 ? total / 1440 : -((-total + 1439) / 1440);
    long long rest = total - day * 1440;
    long long year;
    int month, mday;

    civil_from_days(day, &year, &month, &mday);
    if (year < 0 || year > 9999)
        return fail(p, TOML_ERR_BAD_DATETIME, start);
    d->year = (int)year;
    d->month = month;
    d->day = mday;
    d->hour = (int)(rest / 60);
    d->minute = (int)(rest % 60);
    return 1;
}

/* A date, a time, a local date-time or a date-time with an offset; pos is at
 * its first byte. */
static toml_value *parse_datetime(struct parser *p)
{
    size_t start = p->pos;
    struct date_fields d;
    toml_value *v;
    int c, offset = 0;

    memset(&d, 0, sizeof d);
    if (looks_like_date(p, start)) {
        if (!dt_date(p, start, &d))
            return NULL;
        d.has_date = 1;
        c = at(p, p->pos);
        if (!(c == 'T' || c == 't' || (c == ' ' && looks_like_time(p, p->pos + 1)))) {
            v = node(p, K_DATETIME);   /* a local date */
            if (v)
                v->date = d;
            return v;
        }
        p->pos++;
    }
    if (!dt_time(p, start, &d))
        return NULL;
    d.has_time = 1;
    if (d.has_date && !dt_offset(p, start, &d, &offset))
        return NULL;
    if (d.has_offset && !to_utc(p, start, &d, offset))
        return NULL;
    v = node(p, K_DATETIME);
    if (v)
        v->date = d;
    return v;
}

/* An integer token of n bytes into *out; the error code otherwise. Floats
 * and inf or nan are BAD_VALUE. */
static toml_error_code read_integer(const char *tok, size_t n, long long *out)
{
    size_t i = 0, k, dn;
    int neg = 0, has_sign = 0, radix = 10;
    const char *d;
    unsigned long long acc = 0, max;

    if (n && (tok[0] == '+' || tok[0] == '-')) {
        has_sign = 1;
        neg = tok[0] == '-';
        i = 1;
    }
    d = tok + i;
    dn = n - i;
    if (dn == 0)
        return TOML_ERR_BAD_NUMBER;
    if (dn == 3 && (memcmp(d, "inf", 3) == 0 || memcmp(d, "nan", 3) == 0))
        return TOML_ERR_BAD_VALUE;
    if (!has_sign && dn > 2 && d[0] == '0' && (d[1] == 'x' || d[1] == 'o' || d[1] == 'b')) {
        radix = d[1] == 'x' ? 16 : d[1] == 'o' ? 8 : 2;
        d += 2;
        dn -= 2;
    } else {
        for (k = 0; k < dn; k++)
            if (d[k] == '.' || d[k] == 'e' || d[k] == 'E')
                return TOML_ERR_BAD_VALUE;
        if (dn > 1 && d[0] == '0')
            return TOML_ERR_BAD_NUMBER;
    }
    if (dn == 0)
        return TOML_ERR_BAD_NUMBER;
    max = neg ? 9223372036854775808ULL : 9223372036854775807ULL;
    for (k = 0; k < dn; k++) {
        int c = (unsigned char)d[k], v;

        if (c == '_') {   /* only between two digits */
            if (k == 0 || k + 1 == dn || digit_in((unsigned char)d[k - 1], radix) < 0 ||
                digit_in((unsigned char)d[k + 1], radix) < 0)
                return TOML_ERR_BAD_NUMBER;
            continue;
        }
        v = digit_in(c, radix);
        if (v < 0 || acc > (max - (unsigned long long)v) / (unsigned long long)radix)
            return TOML_ERR_BAD_NUMBER;
        acc = acc * (unsigned long long)radix + (unsigned long long)v;
    }
    *out = neg ? -(long long)acc : (long long)acc;
    return TOML_OK;
}

/* A number or a date-time; pos is at a sign or a digit. */
static toml_value *parse_number(struct parser *p)
{
    size_t start = p->pos, j = start;
    long long n;
    toml_error_code code;
    toml_value *v;

    if (looks_like_date(p, start) || looks_like_time(p, start))
        return parse_datetime(p);
    while (is_token(at(p, j)))
        j++;
    code = read_integer(p->src + start, j - start, &n);
    if (code != TOML_OK) {
        fail(p, code, start);
        return NULL;
    }
    p->pos = j;
    v = node(p, K_INTEGER);
    if (v)
        v->integer = n;
    return v;
}

static toml_value *parse_bool(struct parser *p)
{
    size_t start = p->pos, j = start;
    int truth;
    toml_value *v;

    while (is_bare(at(p, j)))
        j++;
    if (j - start == 4 && memcmp(p->src + start, "true", 4) == 0)
        truth = 1;
    else if (j - start == 5 && memcmp(p->src + start, "false", 5) == 0)
        truth = 0;
    else {
        fail(p, TOML_ERR_BAD_VALUE, start);
        return NULL;
    }
    p->pos = j;
    v = node(p, K_BOOLEAN);
    if (v)
        v->integer = truth;
    return v;
}

/* A string value; pos is at its opening quote. */
static toml_value *parse_string(struct parser *p)
{
    int literal = at(p, p->pos) == '\'';
    int quote = literal ? '\'' : '"';
    int multi = at(p, p->pos + 1) == quote && at(p, p->pos + 2) == quote;
    struct buf b = {NULL, 0, 0};
    toml_value *v;

    p->pos += multi ? 3 : 1;
    if (!scan_string(p, &b, literal, multi)) {
        buf_free(&b);
        return NULL;
    }
    v = node(p, K_STRING);
    if (!v) {
        buf_free(&b);
        return NULL;
    }
    v->text = b.data;
    v->text_len = b.len;
    return v;
}

/* A new table at level lvl (the root is 0); too deep is an error at where. */
static toml_value *make_table(struct parser *p, size_t lvl, size_t where, int closed)
{
    toml_value *t;

    if (lvl > TOML_MAX_DEPTH) {
        fail(p, TOML_ERR_TOO_DEEP, where);
        return NULL;
    }
    t = node(p, K_TABLE);
    if (t)
        t->closed = closed;
    return t;
}

static toml_value *parse_value(struct parser *p, size_t lvl);
static int pair(struct parser *p, toml_value *t, size_t lvl);

/* An array; lvl is its level. */
static toml_value *parse_array(struct parser *p, size_t lvl)
{
    size_t start = p->pos;
    toml_value *a;

    if (lvl > TOML_MAX_DEPTH) {
        fail(p, TOML_ERR_TOO_DEEP, start);
        return NULL;
    }
    a = node(p, K_ARRAY);
    if (!a)
        return NULL;
    p->pos++;
    for (;;) {
        toml_value *item;
        int c;

        if (!skip_all(p)) {
            free_value(a);
            return NULL;
        }
        if (at(p, p->pos) == ']') {
            p->pos++;
            return a;
        }
        item = parse_value(p, lvl + 1);
        if (!item) {
            free_value(a);
            return NULL;
        }
        if (!array_push(a, item)) {
            free_value(item);
            oom(p);
            free_value(a);
            return NULL;
        }
        if (!skip_all(p)) {
            free_value(a);
            return NULL;
        }
        c = at(p, p->pos);
        if (c == ',') {
            p->pos++;
            continue;
        }
        if (c == ']') {
            p->pos++;
            return a;
        }
        fail(p, c == -1 ? TOML_ERR_UNEXPECTED_END : TOML_ERR_UNEXPECTED_BYTE, p->pos);
        free_value(a);
        return NULL;
    }
}

/* Puts v at the dotted key ks in table t, whose level is lvl, making the
 * tables the key goes through. On failure the caller still owns v. */
static int insert_pair(struct parser *p, toml_value *t, size_t lvl,
                       const struct keys *ks, toml_value *v, size_t key_at)
{
    const struct buf *last;
    size_t i;

    for (i = 0; i + 1 < ks->n; i++) {
        const struct buf *seg = &ks->seg[i];
        struct entry *e = table_get(t, seg->data, seg->len);

        if (!e) {
            toml_value *child = make_table(p, lvl + 1, key_at, 1);

            if (!child)
                return 0;
            if (!table_put(t, seg->data, seg->len, child)) {
                free_value(child);
                return oom(p);
            }
            t = child;
        } else if (e->value->kind == K_TABLE) {
            t = e->value;
        } else {
            return fail(p, TOML_ERR_NOT_A_TABLE, key_at);
        }
        lvl++;
    }
    last = &ks->seg[ks->n - 1];
    if (table_get(t, last->data, last->len))
        return fail(p, TOML_ERR_DUPLICATE_KEY, key_at);
    if (!table_put(t, last->data, last->len, v))
        return oom(p);
    return 1;
}

/* An inline table; lvl is its level. */
static toml_value *parse_inline(struct parser *p, size_t lvl)
{
    toml_value *t = make_table(p, lvl, p->pos, 1);
    int c;

    if (!t)
        return NULL;
    p->pos++;
    skip_blanks(p);
    if (at(p, p->pos) == '}') {
        p->pos++;
        return t;
    }
    for (;;) {
        if (!pair(p, t, lvl)) {
            free_value(t);
            return NULL;
        }
        skip_blanks(p);
        c = at(p, p->pos);
        if (c == ',') {
            p->pos++;
            skip_blanks(p);
            continue;
        }
        if (c == '}') {
            p->pos++;
            return t;
        }
        fail(p, c == -1 ? TOML_ERR_UNEXPECTED_END : TOML_ERR_UNEXPECTED_BYTE, p->pos);
        free_value(t);
        return NULL;
    }
}

/* A value; lvl is the level its container would have. */
static toml_value *parse_value(struct parser *p, size_t lvl)
{
    int c = at(p, p->pos);

    if (c == -1) {
        fail(p, TOML_ERR_UNEXPECTED_END, p->len);
        return NULL;
    }
    if (c == '"' || c == '\'')
        return parse_string(p);
    if (c == '[')
        return parse_array(p, lvl);
    if (c == '{')
        return parse_inline(p, lvl);
    if (c == 't' || c == 'f')
        return parse_bool(p);
    if (c == '+' || c == '-' || is_digit(c))
        return parse_number(p);
    fail(p, TOML_ERR_BAD_VALUE, p->pos);
    return NULL;
}

/* Reads "key = value" and puts it into table t, whose level is lvl. */
static int pair(struct parser *p, toml_value *t, size_t lvl)
{
    struct keys ks = {NULL, 0, 0};
    size_t key_at = p->pos;
    toml_value *v;
    int ok = 0;

    if (parse_key(p, &ks)) {
        skip_blanks(p);
        if (at(p, p->pos) != '=') {
            fail(p, at(p, p->pos) == -1 ? TOML_ERR_UNEXPECTED_END : TOML_ERR_UNEXPECTED_BYTE,
                 p->pos);
        } else {
            p->pos++;
            skip_blanks(p);
            v = parse_value(p, lvl + ks.n);
            if (v) {
                ok = insert_pair(p, t, lvl, &ks, v, key_at);
                if (!ok)
                    free_value(v);
            }
        }
    }
    keys_free(&ks);
    return ok;
}

/* Walks or creates the tables of a header and makes the last one current.
 * aot tells a double-bracket header. */
static int header(struct parser *p, const struct keys *ks, int aot, size_t key_at)
{
    toml_value *t = p->root, *made;
    size_t lvl = 0, i, last = ks->n - 1;
    const struct buf *seg;
    struct entry *e;

    for (i = 0; i < last; i++) {
        seg = &ks->seg[i];
        e = table_get(t, seg->data, seg->len);
        if (!e) {
            made = make_table(p, lvl + 1, key_at, 0);
            if (!made)
                return 0;
            if (!table_put(t, seg->data, seg->len, made)) {
                free_value(made);
                return oom(p);
            }
            t = made;
            lvl++;
        } else if (e->value->kind == K_TABLE) {
            t = e->value;
            lvl++;
        } else if (e->value->kind == K_ARRAY && e->value->aot) {
            /* a header through an array of tables means its last table */
            t = e->value->items[e->value->count - 1];
            lvl += 2;
        } else {
            return fail(p, TOML_ERR_NOT_A_TABLE, key_at);
        }
    }
    seg = &ks->seg[last];
    e = table_get(t, seg->data, seg->len);
    if (!aot) {
        if (!e) {
            made = make_table(p, lvl + 1, key_at, 1);
            if (!made)
                return 0;
            if (!table_put(t, seg->data, seg->len, made)) {
                free_value(made);
                return oom(p);
            }
        } else if (e->value->kind == K_TABLE && !e->value->closed) {
            made = e->value;   /* an implicit table, now defined by its header */
            made->closed = 1;
        } else {
            return fail(p, TOML_ERR_DUPLICATE_KEY, key_at);
        }
        p->cur = made;
        p->cur_lvl = lvl + 1;
        return 1;
    }
    if (!e) {
        toml_value *arr = node(p, K_ARRAY);

        if (!arr)
            return 0;
        arr->aot = 1;
        if (!table_put(t, seg->data, seg->len, arr)) {
            free_value(arr);
            return oom(p);
        }
        made = make_table(p, lvl + 2, key_at, 1);
        if (!made) {
            free_value(arr);
            return 0;
        }
        if (!array_push(arr, made)) {
            free_value(made);
            return oom(p);
        }
    } else if (e->value->kind == K_ARRAY && e->value->aot) {
        made = make_table(p, lvl + 2, key_at, 1);
        if (!made)
            return 0;
        if (!array_push(e->value, made)) {
            free_value(made);
            return oom(p);
        }
    } else {
        return fail(p, TOML_ERR_DUPLICATE_KEY, key_at);
    }
    p->cur = made;
    p->cur_lvl = lvl + 2;
    return 1;
}

/* A header line: [key] or [[key]], then the end of the line. */
static int table_line(struct parser *p)
{
    struct keys ks = {NULL, 0, 0};
    size_t key_at;
    int aot = 0, ok = 0;

    p->pos++;   /* the opening bracket */
    if (at(p, p->pos) == '[') {
        aot = 1;
        p->pos++;
    }
    skip_blanks(p);
    key_at = p->pos;
    if (parse_key(p, &ks)) {
        skip_blanks(p);
        if (at(p, p->pos) == ']' && (!aot || at(p, p->pos + 1) == ']')) {
            p->pos += aot ? 2 : 1;
            ok = header(p, &ks, aot, key_at);
        } else {
            fail(p, at(p, p->pos) == -1 ? TOML_ERR_UNEXPECTED_END : TOML_ERR_UNEXPECTED_BYTE,
                 p->pos);
        }
    }
    keys_free(&ks);
    return ok && end_line(p);
}

/* The whole text, line by line. */
static int document(struct parser *p)
{
    for (;;) {
        int c;

        skip_blanks(p);
        c = at(p, p->pos);
        if (c == -1)
            return 1;
        if (c == '\n') {
            p->pos++;
        } else if (c == '\r') {
            if (at(p, p->pos + 1) != '\n')
                return fail(p, TOML_ERR_UNEXPECTED_BYTE, p->pos);
            p->pos += 2;
        } else if (c == '#') {
            if (!skip_comment(p))
                return 0;
        } else if (c == '[') {
            if (!table_line(p))
                return 0;
        } else {
            if (!pair(p, p->cur, p->cur_lvl) || !end_line(p))
                return 0;
        }
    }
}

/* The line and the column, from 1, of the byte at pos. */
static void locate(const char *src, size_t len, size_t pos, size_t *line, size_t *col)
{
    size_t i, start = 0;

    *line = 1;
    for (i = 0; i < pos && i < len; i++) {
        if (src[i] == '\n') {
            (*line)++;
            start = i + 1;
        }
    }
    *col = pos - start + 1;
}

toml_value *toml_parse(const char *data, size_t len, toml_error *error)
{
    struct parser p;
    toml_value *root;

    error->code = TOML_OK;
    error->line = 0;
    error->column = 0;
    p.src = data;
    p.len = len;
    p.pos = 0;
    p.root = p.cur = NULL;
    p.cur_lvl = 0;
    p.code = TOML_OK;
    p.fail_at = 0;
    root = node(&p, K_TABLE);
    if (root) {
        p.root = p.cur = root;
        if (document(&p))
            return root;
        free_value(root);
    }
    error->code = p.code;
    locate(data, len, p.fail_at, &error->line, &error->column);
    return NULL;
}

void toml_free(toml_value *value)
{
    free_value(value);
}

/* Adds the entries of src to dst. Tables present in both are merged; any other
 * value of src replaces the one of dst, after a copy is made. */
static int merge_into(toml_value *dst, const toml_value *src)
{
    size_t i;

    for (i = 0; i < src->count; i++) {
        const struct entry *se = &src->entries[i];
        struct entry *de = table_get(dst, se->key, se->key_len);
        toml_value *copy;

        if (!de) {
            copy = clone_value(se->value);
            if (!copy)
                return 0;
            if (!table_put(dst, se->key, se->key_len, copy)) {
                free_value(copy);
                return 0;
            }
        } else if (de->value->kind == K_TABLE && se->value->kind == K_TABLE) {
            if (!merge_into(de->value, se->value))
                return 0;
        } else {
            copy = clone_value(se->value);
            if (!copy)
                return 0;
            free_value(de->value);
            de->value = copy;
        }
    }
    return 1;
}

int toml_merge(toml_value *base, const toml_value *over)
{
    return merge_into(base, over);
}

/* The value at a path: names (bare or in double quotes) joined by dots, and
 * indices in brackets after a name or an index. */
const toml_value *toml_find(const toml_value *value, const char *path, size_t len)
{
    size_t i = 0;
    int want_name = 1;   /* at the start, and after a dot */

    if (!value)
        return NULL;
    if (!len)
        return value;
    while (i < len) {
        if (want_name) {
            size_t a, b;
            const struct entry *e;

            if (path[i] == '"') {
                a = i + 1;
                for (b = a; b < len && path[b] != '"'; b++)
                    ;
                if (b >= len)
                    return NULL;
                i = b + 1;
            } else {
                a = i;
                for (b = i; b < len && is_bare((unsigned char)path[b]); b++)
                    ;
                if (b == a)
                    return NULL;
                i = b;
            }
            if (value->kind != K_TABLE)
                return NULL;
            e = table_get(value, path + a, b - a);
            if (!e)
                return NULL;
            value = e->value;
            want_name = 0;
        } else if (path[i] == '[') {
            size_t j = i + 1, n = 0, idx;
            int neg = 0;

            if (value->kind != K_ARRAY)
                return NULL;
            if (j < len && path[j] == '-') {
                neg = 1;
                j++;
            }
            if (j >= len || !is_digit((unsigned char)path[j]))
                return NULL;
            for (; j < len && is_digit((unsigned char)path[j]); j++) {
                size_t d = (size_t)(path[j] - '0');

                if (n > (SIZE_MAX - d) / 10)
                    return NULL;
                n = n * 10 + d;
            }
            if (j >= len || path[j] != ']')
                return NULL;
            if (neg) {
                if (n == 0 || n > value->count)
                    return NULL;
                idx = value->count - n;
            } else {
                if (n >= value->count)
                    return NULL;
                idx = n;
            }
            value = value->items[idx];
            i = j + 1;
        } else if (path[i] == '.') {
            want_name = 1;
            i++;
        } else {
            return NULL;
        }
    }
    return want_name ? NULL : value;
}

/* Growing-buffer writers used by toml_write. */
static int write_value(struct buf *b, const toml_value *v);

/* A JSON string of n bytes, escaped as the header describes. */
static int write_json_string(struct buf *b, const char *s, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    size_t i;

    if (!buf_char(b, '"'))
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        int esc;

        switch (c) {
        case '"': case '\\': esc = c; break;
        case '\b': esc = 'b'; break;
        case '\f': esc = 'f'; break;
        case '\n': esc = 'n'; break;
        case '\r': esc = 'r'; break;
        case '\t': esc = 't'; break;
        default: esc = 0; break;
        }
        if (esc) {
            if (!buf_char(b, '\\') || !buf_char(b, esc))
                return 0;
        } else if (c < 0x20 || c == 0x7f) {
            if (!buf_char(b, '\\') || !buf_char(b, 'u') || !buf_char(b, '0') ||
                !buf_char(b, '0') || !buf_char(b, hex[c >> 4]) || !buf_char(b, hex[c & 15]))
                return 0;
        } else if (!buf_char(b, c)) {
            return 0;
        }
    }
    return buf_char(b, '"');
}

static int write_integer(struct buf *b, long long v)
{
    char tmp[32];
    int n = snprintf(tmp, sizeof tmp, "%lld", v);

    return n > 0 && buf_add(b, tmp, (size_t)n);
}

/* A date or a time as a JSON string: T between date and time, Z for UTC. */
static int write_date(struct buf *b, const struct date_fields *d)
{
    char tmp[10 + 1 + 8 + 1 + 9];
    int n = 0, k;

    if (d->has_date)
        n += snprintf(tmp + n, sizeof tmp - n, "%04d-%02d-%02d", d->year, d->month, d->day);
    if (d->has_date && d->has_time)
        tmp[n++] = 'T';
    if (d->has_time) {
        n += snprintf(tmp + n, sizeof tmp - n, "%02d:%02d:%02d",
                      d->hour, d->minute, d->second);
        if (d->frac_len) {
            tmp[n++] = '.';
            for (k = 0; k < d->frac_len; k++)
                tmp[n++] = d->frac[k];
        }
    }
    if (d->has_offset)
        tmp[n++] = 'Z';
    return buf_char(b, '"') && buf_add(b, tmp, (size_t)n) && buf_char(b, '"');
}

/* Orders two entries by their key bytes, then by length. */
static int by_key(const void *a, const void *b)
{
    const struct entry *x = *(const struct entry *const *)a;
    const struct entry *y = *(const struct entry *const *)b;
    size_t n = x->key_len < y->key_len ? x->key_len : y->key_len;
    int c = n ? memcmp(x->key, y->key, n) : 0;

    if (c)
        return c;
    return x->key_len < y->key_len ? -1 : x->key_len > y->key_len;
}

static int write_table(struct buf *b, const toml_value *t)
{
    const struct entry **sorted;
    size_t i;
    int ok;

    sorted = malloc((t->count ? t->count : 1) * sizeof *sorted);
    if (!sorted)
        return 0;
    for (i = 0; i < t->count; i++)
        sorted[i] = &t->entries[i];
    qsort(sorted, t->count, sizeof *sorted, by_key);
    ok = buf_char(b, '{');
    for (i = 0; ok && i < t->count; i++) {
        const struct entry *e = sorted[i];

        if (i)
            ok = buf_char(b, ',');
        ok = ok && write_json_string(b, e->key, e->key_len) && buf_char(b, ':') &&
             write_value(b, e->value);
    }
    ok = ok && buf_char(b, '}');
    free(sorted);
    return ok;
}

static int write_value(struct buf *b, const toml_value *v)
{
    size_t i;

    switch (v->kind) {
    case K_TABLE:
        return write_table(b, v);
    case K_ARRAY:
        if (!buf_char(b, '['))
            return 0;
        for (i = 0; i < v->count; i++) {
            if (i && !buf_char(b, ','))
                return 0;
            if (!write_value(b, v->items[i]))
                return 0;
        }
        return buf_char(b, ']');
    case K_STRING:
        return write_json_string(b, v->text, v->text_len);
    case K_INTEGER:
        return write_integer(b, v->integer);
    case K_BOOLEAN:
        return v->integer ? buf_add(b, "true", 4) : buf_add(b, "false", 5);
    case K_DATETIME:
        return write_date(b, &v->date);
    }
    return 0;
}

char *toml_write(const toml_value *value, size_t *len)
{
    struct buf b = {NULL, 0, 0};

    *len = 0;
    if (!value || !write_value(&b, value) || !buf_char(&b, '\0')) {
        buf_free(&b);
        return NULL;
    }
    *len = b.len - 1;
    return b.data;
}

const char *toml_error_name(toml_error_code code)
{
    static const char *const names[] = {
        "ok", "out-of-memory", "unexpected-end", "unexpected-byte", "bad-key",
        "bad-value", "bad-number", "bad-datetime", "bad-string", "bad-escape",
        "bad-utf8", "duplicate-key", "not-a-table", "too-deep"
    };

    if ((size_t)code < sizeof names / sizeof names[0])
        return names[code];
    return "unknown";
}
