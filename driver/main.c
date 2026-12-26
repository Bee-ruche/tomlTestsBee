/* Reads a configuration in TOML from standard input and prints it as JSON.
 *
 * The input may start with a line "#get <path>": the text then follows that
 * line, and only the value at the path is printed (lib/toml.h, toml_find). An
 * empty path is the whole configuration.
 *
 * A line that is exactly "#over" cuts the text in two: the part after it is
 * read as a second configuration and laid over the first (toml_merge). Only
 * the first such line does, wherever it is, inside a string included; a later
 * one is a comment.
 *
 * Exit status: 0 done, 1 parse error or out of memory, 2 path not found,
 * 3 standard input or output failed. A parse error of the second part says
 * "over" and counts its lines from the one after "#over"; one of the first
 * part counts them from the one after "#get".
 */
#include "toml.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

enum { EXIT_DONE, EXIT_BAD_INPUT, EXIT_NOT_FOUND, EXIT_IO };

static int no_memory(void)
{
    puts("error out-of-memory");
    return EXIT_BAD_INPUT;
}

/* All of standard input in a new buffer, or NULL with *status set. */
static char *read_input(size_t *len, int *status)
{
    char *data = NULL;
    size_t cap = 0, got;

    *len = 0;
    do {
        if (*len == cap) {
            size_t new_cap = cap ? cap * 2 : 4096;
            char *moved = cap > SIZE_MAX / 2 ? NULL : realloc(data, new_cap);

            if (!moved) {
                free(data);
                *status = no_memory();
                return NULL;
            }
            data = moved;
            cap = new_cap;
        }
        got = fread(data + *len, 1, cap - *len, stdin);
        *len += got;
    } while (got);
    if (ferror(stdin)) {
        free(data);
        fputs("cannot read standard input\n", stderr);
        *status = EXIT_IO;
        return NULL;
    }
    return data;
}

/* The library is given each text in a block of exactly its size, and an empty
 * one as NULL. Returns 0 if out of memory. */
static int exact(const char *text, size_t len, char **copy)
{
    *copy = NULL;
    if (!len)
        return 1;
    *copy = malloc(len);
    if (!*copy)
        return 0;
    memcpy(*copy, text, len);
    return 1;
}

/* Parses one part; on failure prints why and returns NULL. */
static toml_value *parse(const char *text, size_t len, const char *part)
{
    toml_error error = {TOML_OK, 0, 0};
    toml_value *root;
    char *copy;

    if (!exact(text, len, &copy)) {
        no_memory();
        return NULL;
    }
    root = toml_parse(copy, len, &error);
    free(copy);
    if (!root)
        printf("error %s%s at %zu:%zu\n", part, toml_error_name(error.code),
               error.line, error.column);
    return root;
}

/* The start of the line "#over", or len if there is none; *next is where the
 * text after that line starts. */
static size_t find_over(const char *text, size_t len, size_t *next)
{
    size_t start = 0;

    while (start < len) {
        const char *end = memchr(text + start, '\n', len - start);
        size_t stop = end ? (size_t)(end - text) : len;
        size_t n = stop - start;

        if (n && text[stop - 1] == '\r')     /* accept CR LF */
            n--;
        if (n == 5 && !memcmp(text + start, "#over", 5)) {
            *next = end ? stop + 1 : len;
            return start;
        }
        start = end ? stop + 1 : len;
    }
    *next = len;
    return len;
}

/* Prints the value at the path, or the whole when path is NULL. */
static int print(const toml_value *root, const char *path, size_t path_len)
{
    const toml_value *wanted = root;
    size_t text_len = 0;
    char *text;

    if (path) {
        char *copy;

        if (!exact(path, path_len, &copy))
            return no_memory();
        wanted = toml_find(root, copy ? copy : "", path_len);
        free(copy);
    }
    if (!wanted) {
        puts("error not-found");
        return EXIT_NOT_FOUND;
    }
    text = toml_write(wanted, &text_len);
    if (!text)
        return no_memory();
    fwrite(text, 1, text_len, stdout);
    putchar('\n');
    free(text);
    return EXIT_DONE;
}

static int run(const char *input, size_t len)
{
    const char *path = NULL;
    size_t path_len = 0, cut, next;
    toml_value *root, *over;
    int status;

    /* "#get" must be followed by a space or end its line. */
    if (len >= 4 && !memcmp(input, "#get", 4) &&
        (len == 4 || input[4] == ' ' || input[4] == '\n' ||
         (input[4] == '\r' && len > 5 && input[5] == '\n'))) {
        const char *end = memchr(input, '\n', len);
        size_t line = end ? (size_t)(end - input) : len;
        size_t skip = end ? line + 1 : len;

        if (input[line - 1] == '\r')     /* accept CR LF */
            line--;
        path = input + (line > 4 ? 5 : 4);
        path_len = line > 4 ? line - 5 : 0;
        input += skip;
        len -= skip;
    }

    cut = find_over(input, len, &next);
    root = parse(input, cut, "");
    if (!root)
        return EXIT_BAD_INPUT;
    if (cut < len) {
        over = parse(input + next, len - next, "over ");
        if (!over) {
            toml_free(root);
            return EXIT_BAD_INPUT;
        }
        if (!toml_merge(root, over)) {
            toml_free(over);
            toml_free(root);
            return no_memory();
        }
        toml_free(over);
    }
    status = print(root, path, path_len);
    toml_free(root);
    return status;
}

int main(void)
{
    char *input;
    size_t len;
    int status = EXIT_DONE;

#ifdef _WIN32
    /* Keep the bytes as they are: no CR LF translation, no Ctrl-Z. */
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    input = read_input(&len, &status);
    if (!input)
        return status;
    status = run(input, len);
    free(input);
    if (fflush(stdout) || ferror(stdout)) {
        fputs("cannot write standard output\n", stderr);
        return EXIT_IO;
    }
    return status;
}
