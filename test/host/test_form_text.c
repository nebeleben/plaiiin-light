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

/* The case's raw bytes: "textHex" (lower-case hex, for bytes JSON cannot carry or that hold
 * a NUL) when present, else "text". The Swift runner reads the same field; a textHex case
 * that is not valid UTF-8 cannot become a Swift String and is checked here only. */
static char *case_text(const cJSON *c, size_t *len)
{
    const cJSON *hex = cJSON_GetObjectItemCaseSensitive(c, "textHex");
    if (!hex) {
        const char *t = str(c, "text");
        *len = strlen(t);
        char *b = malloc(*len + 1);
        assert(b);
        memcpy(b, t, *len + 1);
        return b;
    }
    assert(cJSON_IsString(hex));
    size_t n = strlen(hex->valuestring);
    assert(n % 2 == 0);
    char *b = malloc(n / 2 + 1);
    assert(b);
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        assert(sscanf(hex->valuestring + 2 * i, "%2x", &v) == 1);
        b[i] = (char)v;
    }
    b[n / 2] = 0;
    *len = n / 2;
    return b;
}

/* Independent of form_text.c: true when b[0..n) is well-formed UTF-8. */
static bool valid_utf8(const unsigned char *b, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = b[i], cp, need;
        if (c < 0x80) { i++; continue; }
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; need = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; need = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; need = 3; }
        else return false;
        if (i + need >= n) return false;   /* cut at the end */
        for (unsigned k = 1; k <= need; k++) {
            if ((b[i + k] & 0xC0) != 0x80) return false;
            cp = cp << 6 | (b[i + k] & 0x3F);
        }
        static const unsigned min[] = {0, 0x80, 0x800, 0x10000};
        if (cp < min[need] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += need + 1;
    }
    return true;
}

/* The GET /api/form body form_api.c builds for a stored text: valid UTF-8 JSON that
 * gives the text, name, note and icon back unchanged. */
static void check_form_body(const char *id, const char *text, const lamp_form_t *f, const char *icon)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "supported", true);
    cJSON_AddBoolToObject(o, "custom", true);
    cJSON_AddBoolToObject(o, "applied", true);
    cJSON_AddStringToObject(o, "name", f->name);
    cJSON_AddNumberToObject(o, "count", f->count);
    cJSON_AddStringToObject(o, "text", text);
    cJSON_AddStringToObject(o, "note", f->note);
    cJSON_AddStringToObject(o, "icon", icon);
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    assert(body);
    if (!valid_utf8((const unsigned char *)body, strlen(body))) {
        printf("FAIL %s: GET /api/form body is not valid UTF-8\n", id);
        exit(1);
    }
    cJSON *back = cJSON_Parse(body);
    if (!back || strcmp(str(back, "text"), text) || strcmp(str(back, "name"), f->name) ||
        strcmp(str(back, "note"), f->note) || strcmp(str(back, "icon"), icon)) {
        printf("FAIL %s: GET /api/form body does not read back\n", id);
        exit(1);
    }
    cJSON_Delete(back);
    cJSON_free(body);
}

/* The case's "icon"; a form without the key has none. */
static const char *want_icon(const cJSON *want)
{
    return cJSON_GetObjectItemCaseSensitive(want, "icon") ? str(want, "icon") : "";
}

static void check_form(const char *id, const lamp_form_t *f, const char *icon, const cJSON *want)
{
    if (strcmp(f->name, str(want, "name")) || strcmp(f->note, str(want, "note")) ||
        f->count != num(want, "count")) {
        printf("FAIL %s: header (name '%s' note '%s' count %d)\n", id, f->name, f->note, f->count);
        exit(1);
    }
    if (strcmp(icon, want_icon(want))) {
        printf("FAIL %s: icon '%s', want '%s'\n", id, icon, want_icon(want));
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
        size_t len = 0;
        char *text = case_text(c, &len);
        lamp_form_t form;
        int line = -1;
        char err[96] = "";
        bool ok = form_text_parse(text, len, &form, &line, err, sizeof err);
        char icon[FORM_MAX_ICON + 1] = "";
        if (ok) {
            size_t icon_len = form_text_icon(text, len, icon, sizeof icon);
            assert(icon_len == strlen(icon));
            check_form_body(id, text, &form, icon);
        }
        free(text);
        const cJSON *want = cJSON_GetObjectItemCaseSensitive(c, "form");
        const cJSON *werr = cJSON_GetObjectItemCaseSensitive(c, "error");
        if (want) {
            if (!ok) {
                printf("FAIL %s: line %d: %s\n", id, line, err);
                return 1;
            }
            check_form(id, &form, icon, want);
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

    /* form_text_icon cuts at max - 1 and always ends with a NUL */
    {
        static const char t[] = "name A\nstrip 5\nicon M1 1\nicon h0\n";
        char out[5] = "xxxx";
        assert(form_text_icon(t, sizeof t - 1, out, sizeof out) == 4 && !strcmp(out, "M1 1"));
        assert(form_text_icon(t, sizeof t - 1, out, 0) == 0);
        assert(form_text_icon("name A\nstrip 5\n", 15, out, sizeof out) == 0 && !out[0]);
    }

    /* The longest AI text a form can produce, found by a search over all segment sizes and
     * kinds: a 32-byte name, these 16 rings (1023 LEDs) and a 400-byte note. It must fit
     * FORM_PROMPT_MAX with its NUL, untruncated. */
    {
        static const int rings[16] = {101, 11, 11, 11, 11, 11, 101, 101, 101, 101, 101, 101, 101, 138, 11, 11};
        static char t[FORM_MAX_TEXT + 1];
        size_t tl = (size_t)snprintf(t, sizeof t, "name %.32s\n", "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn");
        for (int i = 0; i < 16; i++) tl += (size_t)snprintf(t + tl, sizeof t - tl, "ring %d\n", rings[i]);
        tl += (size_t)snprintf(t + tl, sizeof t - tl, "note ");
        memset(t + tl, 'y', 400);
        tl += 400;
        t[tl] = 0;
        lamp_form_t wf;
        assert(form_text_parse(t, tl, &wf, &line, err, sizeof err));
        assert(strlen(wf.name) == FORM_MAX_NAME && strlen(wf.note) == FORM_MAX_NOTE && wf.count == 1023);
        static char out[FORM_PROMPT_MAX], wide[2 * FORM_PROMPT_MAX];
        size_t len = form_text_describe(&wf, out, sizeof out);
        size_t full = form_text_describe(&wf, wide, sizeof wide);
        if (len != 2882 || full != len || strcmp(out, wide)) {
            printf("FAIL worst-case AI text: %zu bytes (untruncated %zu), want 2882 of %d\n",
                   len, full, FORM_PROMPT_MAX);
            return 1;
        }
    }

    cJSON_Delete(root);
    free(json);
    printf("test_form_text: %d cases ok\n", n);
    return 0;
}
