#include "js_file_name.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MARK_SOURCE   '='
#define MARK_COMPILED '+'
#define SYMBOLS 65
#define GROUP 8             /* characters that share one number */
#define GROUP_BYTES 7       /* 65^8 < 2^49 */

static const char ALPHABET[SYMBOLS + 1] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.";

/* 0..64 for a character an effect name may have, else -1. */
static int symbol(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '_') return 62;
    if (c == '-') return 63;
    if (c == '.') return 64;
    return -1;
}

bool js_file_name_ok(const char *name)
{
    if (!name || !*name || name[0] == '.') return false;
    size_t len = strlen(name);
    if (len > JS_FILE_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) if (symbol(name[i]) < 0) return false;
    return true;
}

/* Bytes that `chars` characters of one group take. */
static size_t group_bytes(size_t chars)
{
    return chars == GROUP ? GROUP_BYTES : chars;
}

static size_t packed_bytes(size_t len)
{
    return (len / GROUP) * GROUP_BYTES + len % GROUP;
}

bool js_file_from_name(const char *name, bool compiled, char out[JS_FILE_CAP])
{
    if (!js_file_name_ok(name)) return false;
    size_t len = strlen(name);
    if (len <= JS_FILE_PLAIN_MAX) {
        snprintf(out, JS_FILE_CAP, "%s%s", name, compiled ? ".bc" : ".js");
        return true;
    }
    unsigned char *o = (unsigned char *)out;
    size_t n = 0;
    o[n++] = compiled ? MARK_COMPILED : MARK_SOURCE;
    o[n++] = (unsigned char)(0x80 | len);
    for (size_t at = 0; at < len; at += GROUP) {
        size_t chars = len - at < GROUP ? len - at : GROUP;
        uint64_t v = 0;
        for (size_t i = 0; i < chars; i++) v = v * SYMBOLS + (uint64_t)symbol(name[at + i]);
        size_t bytes = group_bytes(chars);
        for (size_t i = 0; i < bytes; i++)
            o[n++] = (unsigned char)(0x80 | ((v >> (7 * (bytes - 1 - i))) & 0x7F));
    }
    o[n] = 0;
    return true;
}

static bool plain_name(const char *file, char *name, bool *compiled)
{
    size_t flen = strlen(file);
    if (flen < 4) return false;
    const char *ext = file + flen - 3;
    if (strcmp(ext, ".js") == 0) *compiled = false;
    else if (strcmp(ext, ".bc") == 0) *compiled = true;
    else return false;
    size_t len = flen - 3;
    if (len > JS_FILE_PLAIN_MAX) return false;
    memcpy(name, file, len);
    name[len] = 0;
    return true;
}

bool js_name_from_file(const char *file, char *name, bool *compiled)
{
    if (!file || !name || !compiled) return false;
    if (file[0] != MARK_SOURCE && file[0] != MARK_COMPILED) return plain_name(file, name, compiled);

    const unsigned char *f = (const unsigned char *)file;
    if (!(f[1] & 0x80)) return false;
    size_t len = f[1] & 0x7F;
    if (len <= JS_FILE_PLAIN_MAX || len > JS_FILE_NAME_MAX) return false;
    if (strlen(file) != 2 + packed_bytes(len)) return false;
    const unsigned char *p = f + 2;
    for (size_t at = 0; at < len; at += GROUP) {
        size_t chars = len - at < GROUP ? len - at : GROUP;
        size_t bytes = group_bytes(chars);
        uint64_t v = 0;
        for (size_t i = 0; i < bytes; i++, p++) {
            if (!(*p & 0x80)) return false;
            v = (v << 7) | (uint64_t)(*p & 0x7F);
        }
        for (size_t i = chars; i-- > 0; ) {
            name[at + i] = ALPHABET[v % SYMBOLS];
            v /= SYMBOLS;
        }
        /* A number too large for its characters would be a second file name
         * for the same effect. */
        if (v != 0) return false;
    }
    name[len] = 0;
    if (name[0] == '.') return false;
    *compiled = file[0] == MARK_COMPILED;
    return true;
}
