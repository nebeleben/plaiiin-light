/* form_text.c against the shared cases in form_cases.json (the Swift parser reads the same file). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "form_text.h"

static const char *kinds[] = {"strip", "ring", "matrix"};
static const char *corners[] = {"top-left", "top-right", "bottom-left", "bottom-right"};

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    assert(b && fread(b, 1, (size_t)n, f) == (size_t)n);
    b[n] = 0;
    fclose(f);
    return b;
}

static const char *str(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    assert(cJSON_IsString(v));
    return v->valuestring;
}
static int num(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    assert(cJSON_IsNumber(v));
    return v->valueint;
}
static int flag(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    assert(cJSON_IsBool(v));
    return cJSON_IsTrue(v);
}
static int index_of(const char **list, int n, const char *w)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(list[i], w)) return i;
    assert(!"unknown word in fixture");
    return -1;
}

static void check_form(const char *id, const lamp_form_t *f, const cJSON *want)
{
    if (strcmp(f->name, str(want, "name")) || strcmp(f->note, str(want, "note")) ||
        f->count != num(want, "count")) {
        printf("FAIL %s: header (name '%s' note '%s' count %d)\n", id, f->name, f->note, f->count);
        exit(1);
    }
    const cJSON *segs = cJSON_GetObjectItemCaseSensitive(want, "segments");
    assert(f->n_segments == cJSON_GetArraySize(segs));
    for (int i = 0; i < f->n_segments; i++) {
        const cJSON *s = cJSON_GetArrayItem(segs, i);
        const form_segment_t *g = &f->segments[i];
        int ok = g->kind == index_of(kinds, 3, str(s, "kind")) && g->w == num(s, "w") &&
                 g->h == num(s, "h") && g->first == num(s, "first") &&
                 g->reversed == flag(s, "reversed") && g->top == num(s, "top") &&
                 g->corner == index_of(corners, 4, str(s, "corner")) &&
                 g->zigzag == flag(s, "zigzag") && g->columns == flag(s, "columns");
        if (!ok) {
            printf("FAIL %s: segment %d differs\n", id, i);
            exit(1);
        }
    }
}

int main(void)
{
    char *json = slurp("form_cases.json");
    cJSON *root = cJSON_Parse(json);
    assert(root);
    const cJSON *cases = cJSON_GetObjectItemCaseSensitive(root, "cases");
    int n = 0;
    const cJSON *c;
    cJSON_ArrayForEach(c, cases) {
        const char *id = str(c, "id");
        const char *text = str(c, "text");
        lamp_form_t form;
        int line = -1;
        char err[96] = "";
        bool ok = form_text_parse(text, strlen(text), &form, &line, err, sizeof err);
        const cJSON *want = cJSON_GetObjectItemCaseSensitive(c, "form");
        const cJSON *werr = cJSON_GetObjectItemCaseSensitive(c, "error");
        if (want) {
            if (!ok) {
                printf("FAIL %s: line %d: %s\n", id, line, err);
                return 1;
            }
            check_form(id, &form, want);
            const cJSON *d = cJSON_GetObjectItemCaseSensitive(c, "describe");
            if (d) {
                char out[FORM_PROMPT_MAX];
                size_t len = form_text_describe(&form, out, sizeof out);
                if (len != strlen(out) || strcmp(out, d->valuestring)) {
                    printf("FAIL %s: describe\n got: %s\nwant: %s\n", id, out, d->valuestring);
                    return 1;
                }
            }
        } else {
            assert(werr);
            if (ok || line != num(werr, "line") || strcmp(err, str(werr, "message"))) {
                printf("FAIL %s: ok=%d line %d '%s', want line %d '%s'\n", id, ok, line, err,
                       num(werr, "line"), str(werr, "message"));
                return 1;
            }
        }
        n++;
    }

    /* the whole text is bounded before any line is read */
    char big[2049];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = 0;
    lamp_form_t f;
    int line = -1;
    char err[96];
    assert(!form_text_parse(big, 2049, &f, &line, err, sizeof err));
    assert(line == 0 && !strcmp(err, "text is longer than 2048 bytes"));

    cJSON_Delete(root);
    free(json);
    printf("test_form_text: %d cases ok\n", n);
    return 0;
}
