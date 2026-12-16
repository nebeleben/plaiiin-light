// Host test of the scene file names (main/scene_file_name.c).
#include "scene_file_name.h"

#include <stdio.h>
#include <string.h>

static int fails = 0, tests = 0;
#define CHECK(cond, ...) do { tests++; if (!(cond)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";

// A name of `len` characters; `seed` picks which.
static void make(char *out, int len, int seed)
{
    for (int i = 0; i < len; i++) out[i] = ALPHABET[(seed + i * 7 + (i * i) % 5) % 64];
    out[len] = 0;
}

static void test_short_names_keep_their_file_name(void)
{
    char file[SCENE_FILE_CAP];
    CHECK(scene_file_from_name("fire", file) && strcmp(file, "scene.fire.json") == 0, "got %s", file);
    char n19[20];
    make(n19, 19, 3);
    char want[64];
    snprintf(want, sizeof want, "scene.%s.json", n19);
    CHECK(scene_file_from_name(n19, file) && strcmp(file, want) == 0, "19 characters stay plain");
    CHECK(strlen(file) == 30, "19 characters fill the file name: %d", (int)strlen(file));
}

static void test_every_length_comes_back(void)
{
    for (int len = 1; len <= SCENE_FILE_NAME_MAX; len++) {
        for (int seed = 0; seed < 64; seed++) {
            char name[SCENE_FILE_NAME_MAX + 1], file[SCENE_FILE_CAP], back[SCENE_FILE_NAME_MAX + 1];
            make(name, len, seed);
            bool ok = scene_file_from_name(name, file);
            CHECK(ok, "length %d refused", len);
            if (!ok) continue;
            CHECK(strlen(file) <= 30, "length %d gives a %d character file name", len, (int)strlen(file));
            CHECK(strchr(file, '/') == NULL, "length %d has a slash", len);
            CHECK(scene_name_from_file(file, back) && strcmp(back, name) == 0,
                  "length %d seed %d came back as '%s'", len, seed, back);
        }
    }
}

static void test_long_names_are_packed(void)
{
    char name[SCENE_FILE_NAME_MAX + 1], file[SCENE_FILE_CAP];
    make(name, 20, 1);
    CHECK(scene_file_from_name(name, file) && file[0] == ':', "20 characters are packed");
    for (size_t i = 1; file[i]; i++) CHECK((unsigned char)file[i] >= 0x80, "byte %d is plain", (int)i);
    // the extremes of the alphabet: all bits clear and all bits set
    memset(name, 'A', 32); name[32] = 0;
    CHECK(scene_file_from_name(name, file) && strlen(file) == 30, "32 x A: %d", (int)strlen(file));
    memset(name, '-', 32);
    CHECK(scene_file_from_name(name, file) && strlen(file) == 30, "32 x -: %d", (int)strlen(file));
}

static void test_names_that_differ_get_different_files(void)
{
    for (int len = 20; len <= SCENE_FILE_NAME_MAX; len++) {
        char a[SCENE_FILE_NAME_MAX + 1], b[SCENE_FILE_NAME_MAX + 1], fa[SCENE_FILE_CAP], fb[SCENE_FILE_CAP];
        make(a, len, 5);
        for (int pos = 0; pos < len; pos++) {
            strcpy(b, a);
            b[pos] = b[pos] == 'x' ? 'y' : 'x';
            scene_file_from_name(a, fa);
            scene_file_from_name(b, fb);
            CHECK(strcmp(fa, fb) != 0, "length %d: a change at %d gives the same file", len, pos);
        }
        // a name that is the start of another
        strcpy(b, a);
        b[len - 1] = 0;
        scene_file_from_name(a, fa);
        scene_file_from_name(b, fb);
        CHECK(strcmp(fa, fb) != 0, "length %d and its first %d characters give the same file", len, len - 1);
    }
}

static void test_bad_names_are_refused(void)
{
    char file[SCENE_FILE_CAP], n33[34];
    make(n33, 33, 0);
    CHECK(!scene_file_from_name("", file), "empty");
    CHECK(!scene_file_from_name(NULL, file), "NULL");
    CHECK(!scene_file_from_name(n33, file), "33 characters");
    CHECK(!scene_file_from_name("a.b", file), "dot");
    CHECK(!scene_file_from_name("a/b", file), "slash");
    CHECK(!scene_file_from_name("abcdefghijklmnopqrst\xc3\xa4", file), "umlaut in a long name");
}

static void test_other_files_are_not_scenes(void)
{
    char name[SCENE_FILE_NAME_MAX + 1], file[SCENE_FILE_CAP];
    const char *others[] = { "fire.js", "fire.bc", "frame.bin", "img-001.pli", "img-001.lbl", "~f.tmp",
                             "scene..json", "scene.json", "scene.fire.jso", "xscene.fire.json", ":", ":\x94", "" };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++)
        CHECK(!scene_name_from_file(others[i], name), "'%s' taken for a scene", others[i]);

    make(name, 24, 9);
    scene_file_from_name(name, file);
    char bad[SCENE_FILE_CAP + 4], out[SCENE_FILE_NAME_MAX + 1];
    strcpy(bad, file); bad[strlen(bad) - 1] = 0;                 // a byte short
    CHECK(!scene_name_from_file(bad, out), "a byte short");
    strcpy(bad, file); strcat(bad, "\x80");                      // a byte long
    CHECK(!scene_name_from_file(bad, out), "a byte long");
    strcpy(bad, file); bad[5] = 'a';                             // a plain byte inside
    CHECK(!scene_name_from_file(bad, out), "a plain byte inside");
    strcpy(bad, file); bad[1] = (char)(0x80 | 19);               // a length that is stored plain
    CHECK(!scene_name_from_file(bad, out), "length 19 packed");
    strcpy(bad, file); bad[1] = (char)(0x80 | 33);
    CHECK(!scene_name_from_file(bad, out), "length 33");
    strcpy(bad, file); bad[strlen(bad) - 1] |= 0x01;             // 24 x 6 = 144 bits in 21 bytes: 3 spare bits
    CHECK(!scene_name_from_file(bad, out), "spare bits set: a second file name for one scene");
}

int main(void)
{
    test_short_names_keep_their_file_name();
    test_every_length_comes_back();
    test_long_names_are_packed();
    test_names_that_differ_get_different_files();
    test_bad_names_are_refused();
    test_other_files_are_not_scenes();
    if (fails) { printf("test_scene_file_name: %d of %d checks FAILED\n", fails, tests); return 1; }
    printf("test_scene_file_name: 6 tests ok\n");
    return 0;
}
