#include "scene_file_name.h"

#include <stdio.h>
#include <string.h>

static const char PLAIN_PREFIX[] = "scene.";
static const char PLAIN_SUFFIX[] = ".json";
#define PACKED_MARK ':'

/* 0..63 for a character a scene name may have, else -1. */
static int six_bits(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '_') return 62;
    if (c == '-') return 63;
    return -1;
}

static char from_six_bits(int v)
{
    return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-"[v & 63];
}

/* Bytes that hold `len` characters of 6 bits, 7 bits to a byte. */
static size_t packed_bytes(size_t len)
{
    return (len * 6 + 6) / 7;
}

bool scene_file_from_name(const char *name, char out[SCENE_FILE_CAP])
{
    if (!name || !*name) return false;
    size_t len = strlen(name);
    if (len > SCENE_FILE_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) if (six_bits(name[i]) < 0) return false;

    if (len <= SCENE_FILE_PLAIN_MAX) {
        snprintf(out, SCENE_FILE_CAP, "%s%s%s", PLAIN_PREFIX, name, PLAIN_SUFFIX);
        return true;
    }
    unsigned char *o = (unsigned char *)out;
    size_t n = 0;
    o[n++] = PACKED_MARK;
    o[n++] = (unsigned char)(0x80 | len);
    unsigned acc = 0;       /* bits not yet written, lowest `have` bits */
    int have = 0;
    for (size_t i = 0; i < len; i++) {
        acc = (acc << 6) | (unsigned)six_bits(name[i]);
        have += 6;
        while (have >= 7) {
            o[n++] = (unsigned char)(0x80 | ((acc >> (have - 7)) & 0x7F));
            have -= 7;
        }
    }
    if (have > 0) o[n++] = (unsigned char)(0x80 | ((acc << (7 - have)) & 0x7F));   /* the rest, zeros behind */
    o[n] = 0;
    return true;
}

static bool plain_name(const char *file, char *name)
{
    size_t flen = strlen(file), plen = sizeof(PLAIN_PREFIX) - 1, slen = sizeof(PLAIN_SUFFIX) - 1;
    if (flen <= plen + slen) return false;
    if (strncmp(file, PLAIN_PREFIX, plen) != 0) return false;
    if (strcmp(file + flen - slen, PLAIN_SUFFIX) != 0) return false;
    size_t len = flen - plen - slen;
    if (len > SCENE_FILE_PLAIN_MAX) return false;
    memcpy(name, file + plen, len);
    name[len] = 0;
    return true;
}

bool scene_name_from_file(const char *file, char *name)
{
    if (!file || !name) return false;
    if (file[0] != PACKED_MARK) return plain_name(file, name);

    const unsigned char *f = (const unsigned char *)file;
    if (!(f[1] & 0x80)) return false;
    size_t len = f[1] & 0x7F;
    if (len <= SCENE_FILE_PLAIN_MAX || len > SCENE_FILE_NAME_MAX) return false;
    if (strlen(file) != 2 + packed_bytes(len)) return false;
    unsigned acc = 0;
    int have = 0;
    size_t n = 0;
    for (const unsigned char *p = f + 2; *p; p++) {
        if (!(*p & 0x80)) return false;
        acc = (acc << 7) | (*p & 0x7F);
        have += 7;
        while (have >= 6 && n < len) {
            name[n++] = from_six_bits((int)(acc >> (have - 6)));
            have -= 6;
        }
    }
    /* What is left are the zeros that filled the last byte. Anything else
     * would be a second file name for the same scene. */
    if (n != len || (acc & ((1u << have) - 1)) != 0) return false;
    name[len] = 0;
    return true;
}
