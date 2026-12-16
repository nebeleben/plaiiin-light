// Host test of the effect file names (main/js_file_name.c).
#include "js_file_name.h"

#include <stdio.h>
#include <string.h>

static int fails = 0, tests = 0;
#define CHECK(cond, ...) do { tests++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.";

// A name of `len` characters; `seed` picks which. Never starts with a '.'.
static void make(char *out, int len, int seed)
{
    for (int i = 0; i < len; i++) out[i] = ALPHABET[(seed + i * 7 + (i * i) % 5) % 65];
    if (out[0] == '.') out[0] = 'q';
    out[len] = 0;
}

static void test_short_names_keep_their_file_names(void)
{
    char file[JS_FILE_CAP];
    CHECK(js_file_from_name("fire", false, file) && strcmp(file, "fire.js") == 0, "got %s", file);
    CHECK(js_file_from_name("fire", true, file) && strcmp(file, "fire.bc") == 0, "got %s", file);
    char n27[28], want[64];
    make(n27, 27, 3);
    snprintf(want, sizeof want, "%s.js", n27);
    CHECK(js_file_from_name(n27, false, file) && strcmp(file, want) == 0, "27 characters stay plain");
    CHECK(strlen(file) == 30, "27 characters fill the file name: %d", (int)strlen(file));
}

static void test_every_length_comes_back(void)
{
    for (int len = 1; len <= JS_FILE_NAME_MAX; len++) {
        for (int seed = 0; seed < 65; seed++) {
            for (int compiled = 0; compiled <= 1; compiled++) {
                char name[JS_FILE_NAME_MAX + 1], file[JS_FILE_CAP], back[JS_FILE_NAME_MAX + 1];
                bool kind = !compiled;
                make(name, len, seed);
                bool ok = js_file_from_name(name, compiled, file);
                CHECK(ok, "length %d refused", len);
                if (!ok) continue;
                CHECK(strlen(file) <= 30, "length %d gives a %d character file name", len, (int)strlen(file));
                CHECK(strchr(file, '/') == NULL, "length %d has a slash", len);
                CHECK(js_name_from_file(file, back, &kind) && strcmp(back, name) == 0 && kind == (bool)compiled,
                      "length %d seed %d compiled %d came back as '%s' compiled %d", len, seed, compiled, back, kind);
            }
        }
    }
}

static void test_long_names_are_packed(void)
{
    char name[JS_FILE_NAME_MAX + 1], js[JS_FILE_CAP], bc[JS_FILE_CAP];
    make(name, 28, 1);
    CHECK(js_file_from_name(name, false, js) && js[0] == '=', "28 characters are packed");
    CHECK(js_file_from_name(name, true, bc) && bc[0] == '+', "the compiled code has its own mark");
    CHECK(strcmp(js + 1, bc + 1) == 0, "source and compiled code differ only in the mark");
    for (size_t i = 1; js[i]; i++) CHECK((unsigned char)js[i] >= 0x80, "byte %d is plain", (int)i);
    // the extremes of the alphabet: the smallest and the largest number
    memset(name, 'A', 32); name[32] = 0;
    CHECK(js_file_from_name(name, false, js) && strlen(js) == 30, "32 x A: %d", (int)strlen(js));
    memset(name, '.', 32); name[0] = '-';
    CHECK(js_file_from_name(name, false, js) && strlen(js) == 30, "- and 31 x .: %d", (int)strlen(js));
    char back[JS_FILE_NAME_MAX + 1]; bool compiled = true;
    CHECK(js_name_from_file(js, back, &compiled) && strcmp(back, name) == 0 && !compiled, "the largest comes back");
}

static void test_names_that_differ_get_different_files(void)
{
    for (int len = 28; len <= JS_FILE_NAME_MAX; len++) {
        char a[JS_FILE_NAME_MAX + 1], b[JS_FILE_NAME_MAX + 1], fa[JS_FILE_CAP], fb[JS_FILE_CAP];
        make(a, len, 5);
        for (int pos = 0; pos < len; pos++) {
            strcpy(b, a);
            b[pos] = b[pos] == 'x' ? 'y' : 'x';
            js_file_from_name(a, false, fa);
            js_file_from_name(b, false, fb);
            CHECK(strcmp(fa, fb) != 0, "length %d: a change at %d gives the same file", len, pos);
        }
        if (len > 28) {         // a name that is the start of another
            strcpy(b, a);
            b[len - 1] = 0;
            js_file_from_name(a, false, fa);
            js_file_from_name(b, false, fb);
            CHECK(strcmp(fa, fb) != 0, "length %d and its first %d characters give the same file", len, len - 1);
        }
    }
}

static void test_bad_names_are_refused(void)
{
    char file[JS_FILE_CAP], n33[34];
    make(n33, 33, 0);
    CHECK(!js_file_from_name("", false, file) && !js_file_name_ok(""), "empty");
    CHECK(!js_file_from_name(NULL, false, file) && !js_file_name_ok(NULL), "NULL");
    CHECK(!js_file_from_name(n33, false, file) && !js_file_name_ok(n33), "33 characters");
    CHECK(!js_file_from_name(".hidden", false, file) && !js_file_name_ok(".hidden"), "leading dot");
    CHECK(!js_file_from_name("a/b", false, file) && !js_file_name_ok("a/b"), "slash");
    CHECK(!js_file_from_name("a b", false, file), "space");
    CHECK(!js_file_from_name("abcdefghijklmnopqrstuvwxyz01\xc3\xa4", false, file), "umlaut in a long name");
    CHECK(js_file_name_ok("a.b-c_D9") && js_file_name_ok("x"), "good names");
}

static void test_other_files_belong_to_no_effect(void)
{
    char name[JS_FILE_NAME_MAX + 1], file[JS_FILE_CAP];
    bool compiled;
    const char *others[] = { "scene.fire.json", "frame.bin", "img-001.pli", "img-001.lbl", "~f.tmp", "~js.tmp",
                             ".js", ".bc", "js", "fire.j", "fire.jss", "=", "+", "=\x9c", ":\x94", "" };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++)
        CHECK(!js_name_from_file(others[i], name, &compiled), "'%s' taken for an effect", others[i]);

    make(name, 30, 9);                      // 3 x 8 characters and 6 more: 21 + 6 bytes
    js_file_from_name(name, false, file);
    char bad[JS_FILE_CAP + 4], out[JS_FILE_NAME_MAX + 1];
    strcpy(bad, file); bad[strlen(bad) - 1] = 0;                 // a byte short
    CHECK(!js_name_from_file(bad, out, &compiled), "a byte short");
    strcpy(bad, file); strcat(bad, "\x80");                      // a byte long
    CHECK(!js_name_from_file(bad, out, &compiled), "a byte long");
    strcpy(bad, file); bad[5] = 'a';                             // a plain byte inside
    CHECK(!js_name_from_file(bad, out, &compiled), "a plain byte inside");
    strcpy(bad, file); bad[1] = (char)(0x80 | 27);               // a length that is stored plain
    CHECK(!js_name_from_file(bad, out, &compiled), "length 27 packed");
    strcpy(bad, file); bad[1] = (char)(0x80 | 33);
    CHECK(!js_name_from_file(bad, out, &compiled), "length 33");
    strcpy(bad, file); memset(bad + 2, 0xFF, 7);                 // 2^49 - 1: no eight characters give that
    CHECK(!js_name_from_file(bad, out, &compiled), "a number no name gives: a second file name for one effect");
    // a packed name that would start with a '.': '.' is 64, the top digit of the first group
    memset(name, '.', 28); name[28] = 0; name[0] = 'A';
    js_file_from_name(name, false, file);
    strcpy(name, "............................");
    CHECK(!js_file_from_name(name, false, bad), "28 dots");
}

int main(void)
{
    test_short_names_keep_their_file_names();
    test_every_length_comes_back();
    test_long_names_are_packed();
    test_names_that_differ_get_different_files();
    test_bad_names_are_refused();
    test_other_files_belong_to_no_effect();
    if (fails) { printf("test_js_file_name: %d of %d checks FAILED\n", fails, tests); return 1; }
    printf("test_js_file_name: 6 tests ok\n");
    return 0;
}
