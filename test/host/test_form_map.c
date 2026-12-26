/* form_map.c: canonical-to-wire tables for custom forms. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "form_map.h"

static void expect(const char *text, const uint16_t *want, int n)
{
    lamp_form_t f;
    int line;
    char err[96];
    char full[256];
    snprintf(full, sizeof full, "name T\n%s", text);
    if (!form_text_parse(full, strlen(full), &f, &line, err, sizeof err)) {
        printf("FAIL parse '%s': %s\n", text, err);
        exit(1);
    }
    assert(f.count == n);
    uint16_t map[FORM_MAX_LEDS];
    form_map_build(&f, map);
    for (int i = 0; i < n; i++)
        if (map[i] != want[i]) {
            printf("FAIL '%s': map[%d]=%d want %d\n", text, i, map[i], want[i]);
            exit(1);
        }
}

/* map is a permutation of 0..count-1 that keeps every segment inside its own range. */
static void expect_permutation(const char *text)
{
    lamp_form_t f;
    int line;
    char err[96];
    char full[256];
    snprintf(full, sizeof full, "name T\n%s", text);
    if (!form_text_parse(full, strlen(full), &f, &line, err, sizeof err)) {
        printf("FAIL parse '%s': %s\n", text, err);
        exit(1);
    }
    uint16_t map[FORM_MAX_LEDS];
    form_map_build(&f, map);
    static int seen[FORM_MAX_LEDS];
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < f.n_segments; i++) {
        const form_segment_t *s = &f.segments[i];
        for (int p = 0; p < s->w * s->h; p++) {
            int w = map[s->first + p];
            if (w < s->first || w >= s->first + s->w * s->h) {
                printf("FAIL '%s': map[%d]=%d outside its segment\n", text, s->first + p, w);
                exit(1);
            }
            seen[w]++;
        }
    }
    for (int i = 0; i < f.count; i++)
        if (seen[i] != 1) {
            printf("FAIL '%s': wire %d used %d times\n", text, i, seen[i]);
            exit(1);
        }
}

int main(void)
{
    expect("strip 4\n", (uint16_t[]){0, 1, 2, 3}, 4);
    expect("strip 4 reversed\n", (uint16_t[]){3, 2, 1, 0}, 4);
    expect("ring 4 top 1\n", (uint16_t[]){1, 2, 3, 0}, 4);
    expect("ring 4 top 1 reversed\n", (uint16_t[]){1, 0, 3, 2}, 4);
    expect("matrix 3x2\n", (uint16_t[]){0, 1, 2, 3, 4, 5}, 6);
    expect("matrix 3x2 zigzag\n", (uint16_t[]){0, 1, 2, 5, 4, 3}, 6);
    expect("matrix 3x2 start bottom-left\n", (uint16_t[]){3, 4, 5, 0, 1, 2}, 6);
    expect("matrix 3x2 columns\n", (uint16_t[]){0, 2, 4, 1, 3, 5}, 6);
    expect("strip 2 reversed\nring 3 top 2\n", (uint16_t[]){1, 0, 4, 2, 3}, 5);
    expect("matrix 3x2 start top-right\n", (uint16_t[]){2, 1, 0, 5, 4, 3}, 6);
    expect("matrix 3x2 zigzag columns\n", (uint16_t[]){0, 3, 4, 1, 2, 5}, 6);

    /* every corner x zigzag x columns, on a matrix that is not square, behind a strip */
    static const char *const corners[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
    for (int c = 0; c < 4; c++)
        for (int z = 0; z < 2; z++)
            for (int col = 0; col < 2; col++) {
                char t[128];
                snprintf(t, sizeof t, "strip 3\nmatrix 5x3 start %s%s%s\nmatrix 4x4 start %s%s%s\n",
                         corners[c], z ? " zigzag" : "", col ? " columns" : "",
                         corners[c], z ? " zigzag" : "", col ? " columns" : "");
                expect_permutation(t);
            }
    /* every ring top, both directions */
    for (int top = 0; top < 7; top++)
        for (int r = 0; r < 2; r++) {
            char t[64];
            snprintf(t, sizeof t, "strip 2\nring 7 top %d%s\n", top, r ? " reversed" : "");
            expect_permutation(t);
        }

    const char *side = "name Sideboard\nring 24 top 3\nmatrix 8x8 start bottom-left zigzag\n"
                       "strip 60 reversed\n";
    lamp_form_t f;
    int line;
    char err[96];
    assert(form_text_parse(side, strlen(side), &f, &line, err, sizeof err));
    assert(f.count == 148);
    uint16_t map[FORM_MAX_LEDS];
    form_map_build(&f, map);
    int seen[148] = {0};
    for (int i = 0; i < f.n_segments; i++) {
        const form_segment_t *s = &f.segments[i];
        for (int p = 0; p < s->w * s->h; p++) {
            int w = map[s->first + p];
            assert(w >= s->first && w < s->first + s->w * s->h);
            seen[w]++;
        }
    }
    for (int i = 0; i < 148; i++) assert(seen[i] == 1);
    printf("test_form_map: ok\n");
    return 0;
}
