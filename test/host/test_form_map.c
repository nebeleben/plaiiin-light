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
