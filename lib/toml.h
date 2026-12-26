/* A small reader of a subset of TOML (https://toml.io/en/v1.0.0), for
 * configuration files. C99, standard library only, no global state.
 *
 * What it reads:
 *  - Comments; one "key = value" a line; bare, quoted and dotted keys.
 *  - [table] and [[array of tables]] headers, inline tables, arrays (which
 *    may run over several lines and end with a comma).
 *  - Basic strings with the escapes \b \t \n \f \r \" \\ \uXXXX \UXXXXXXXX,
 *    literal strings, and both in their multi-line forms: a line feed right
 *    after the opening quotes is dropped, and in a multi-line basic string a
 *    backslash at the end of a line drops the white space and the line ends
 *    up to the next other character.
 *  - Integers of 64 bits, signed: decimal, 0x, 0o and 0b, with underscores
 *    between digits.
 *  - true and false.
 *  - Date-times with an offset or Z, local date-times, local dates and local
 *    times. Seconds may have a fraction; digits past the ninth are dropped.
 *    Dates are checked against the calendar; a second 60 is refused.
 *
 * What it does not read: floats, which are an error (TOML_ERR_BAD_VALUE).
 *
 * A key defined twice, a table defined twice, and a key or header that goes
 * through something other than a table are errors, as in TOML; a header that
 * goes through an array of tables means its last table.
 *
 * At most TOML_MAX_DEPTH tables and arrays may be inside one another in the
 * tree, the root not counted, whether they come from brackets, headers or
 * dotted keys. A line ends with LF or CR LF.
 *
 * Where this says nothing, TOML 1.0.0 decides what is accepted; which error
 * is given, and where, is then the library's own choice.
 */
#ifndef TOML_H
#define TOML_H

#include <stddef.h>

#define TOML_MAX_DEPTH 32

typedef struct toml_value toml_value;

typedef enum {
    TOML_OK,
    TOML_ERR_OUT_OF_MEMORY,
    TOML_ERR_UNEXPECTED_END,   /* the input stops inside a value or a key */
    TOML_ERR_UNEXPECTED_BYTE,
    TOML_ERR_BAD_KEY,
    TOML_ERR_BAD_VALUE,        /* nothing this reader knows as a value */
    TOML_ERR_BAD_NUMBER,       /* its digits, its underscores or its range */
    TOML_ERR_BAD_DATETIME,
    TOML_ERR_BAD_STRING,       /* a control character or a line end */
    TOML_ERR_BAD_ESCAPE,
    TOML_ERR_BAD_UTF8,
    TOML_ERR_DUPLICATE_KEY,
    TOML_ERR_NOT_A_TABLE,      /* a key goes through another kind of value */
    TOML_ERR_TOO_DEEP
} toml_error_code;

/* The line of the error, from 1, and the byte in that line, from 1: where the
 * offending key, value, escape or byte begins. */
typedef struct {
    toml_error_code code;
    size_t line;
    size_t column;
} toml_error;

/* Parses exactly len bytes, which may hold anything and need not end with a
 * NUL. data may be NULL if len is 0. The tree keeps nothing of data. Returns
 * the root table, to be released with toml_free, or NULL with *error filled
 * in. error must not be NULL. */
toml_value *toml_parse(const char *data, size_t len, toml_error *error);

/* Releases a tree returned by toml_parse. NULL is accepted. */
void toml_free(toml_value *value);

/* Lays the table over upon the table base, for settings read from two files:
 * a key of over that base lacks is added; where both hold a table, the two
 * are merged the same way; otherwise the value of over replaces base's. over
 * is left as it was and shares nothing with base afterwards. Returns 1, or 0
 * if out of memory: base may then hold a part of over, and is still to be
 * released. */
int toml_merge(toml_value *base, const toml_value *over);

/* The value at a path, or NULL if there is none or the path is malformed. A
 * path is a chain of names separated by dots, each bare or between double
 * quotes (with no escape), and of indices between brackets, which follow a
 * name or another index: servers[0].name, "a.b".c, grid[1][2]. An index is
 * decimal; a negative one counts from the end, [-1] being the last element.
 * An empty path is the value itself; path is never NULL. The result belongs
 * to the tree. */
const toml_value *toml_find(const toml_value *value,
                            const char *path, size_t len);

/* Writes a value as JSON, in one line and with no white space, in a new
 * buffer (release it with free), and stores its length in *len. A NUL follows
 * the text. NULL if out of memory.
 *  - The keys of a table are in the order of their bytes.
 *  - An integer is written in decimal.
 *  - A date or time is a string. One with an offset is converted to UTC and
 *    ends with Z; T stands between the date and the time; seconds are always
 *    written, and a fraction without its last zeros. A date-time that UTC
 *    puts outside the years 0000 to 9999 is refused by toml_parse
 *    (TOML_ERR_BAD_DATETIME).
 *  - In strings: \" \\ \b \f \n \r \t, \u00xx (lower case hex) for the other
 *    bytes below 0x20 and for 0x7f, every other character as it is. */
char *toml_write(const toml_value *value, size_t *len);

/* A short fixed name for an error code: TOML_ERR_BAD_NUMBER is "bad-number",
 * and so on; TOML_OK is "ok". */
const char *toml_error_name(toml_error_code code);

#endif
