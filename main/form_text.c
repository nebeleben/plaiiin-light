#include "form_text.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *p;
    size_t n;
} span_t;

static const char *const k_corners[] = {"top-left", "top-right", "bottom-left", "bottom-right"};

const char *form_kind_word(uint8_t kind)
{
    switch (kind) {
    case FORM_KIND_RING:   return "ring";
    case FORM_KIND_MATRIX: return "matrix";
    default:               return "strip";
    }
}

static bool is_blank(char c) { return c == ' ' || c == '\t'; }

static span_t trim(span_t s)
{
    while (s.n && is_blank(s.p[0])) { s.p++; s.n--; }
    while (s.n && is_blank(s.p[s.n - 1])) s.n--;
    return s;
}

/* The next word of *rest; *rest moves past it. n == 0 at the end. */
static span_t next_word(span_t *rest)
{
    while (rest->n && is_blank(rest->p[0])) { rest->p++; rest->n--; }
    span_t w = {rest->p, 0};
    while (w.n < rest->n && !is_blank(rest->p[w.n])) w.n++;
    rest->p += w.n;
    rest->n -= w.n;
    return w;
}

static bool word_is(span_t w, const char *lit)
{
    return w.n == strlen(lit) && !memcmp(w.p, lit, w.n);
}

/* All digits, at least one; the value saturates well above any limit. false: not a number. */
static bool parse_num(span_t w, long *v)
{
    if (!w.n) return false;
    long x = 0;
    for (size_t i = 0; i < w.n; i++) {
        if (w.p[i] < '0' || w.p[i] > '9') return false;
        if (x < 1000000) x = x * 10 + (w.p[i] - '0');
    }
    *v = x;
    return true;
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }

/* Numbers per group of an icon path command, -1 for a letter that is not one. */
static int icon_arity(char c)
{
    switch (c) {
    case 'M': case 'm': case 'L': case 'l': case 'T': case 't': return 2;
    case 'H': case 'h': case 'V': case 'v': return 1;
    case 'C': case 'c': return 6;
    case 'S': case 's': case 'Q': case 'q': return 4;
    case 'A': case 'a': return 7;
    case 'Z': case 'z': return 0;
    default: return -1;
    }
}

/* Checks the path data of one non-empty icon line; first: the first icon line, which
 * must start with a move. false: err holds the message. FormIconPath.swift mirrors it. */
static bool icon_line_ok(span_t d, bool first, char *err, size_t err_size)
{
#define BAD(...) do { if (err_size) snprintf(err, err_size, __VA_ARGS__); return false; } while (0)
    if (!is_letter(d.p[0])) BAD("icon line must start with a command");
    char cmd = 0;     /* the current command as written */
    int per = 0;      /* its numbers per group */
    size_t got = 0;   /* numbers read since it */
    size_t i = 0;
    for (;;) {
        while (i < d.n && (is_blank(d.p[i]) || d.p[i] == ',')) i++;
        bool end = i == d.n;
        char c = end ? 0 : d.p[i];
        if (end || is_letter(c)) {
            if (!end && icon_arity(c) < 0) BAD("icon: unknown command '%c'", c);
            if (per && (!got || got % (size_t)per)) BAD("icon: wrong number count for '%c'", cmd);
            if (end) return true;
            if (!cmd && first && c != 'M' && c != 'm') BAD("icon must start with M");
            cmd = c;
            per = icon_arity(c);
            got = 0;
            i++;
        } else if (!per) {
            BAD("icon: Z takes no numbers");
        } else if (per == 7 && (got % 7 == 3 || got % 7 == 4)) {
            if (c != '0' && c != '1') BAD("icon: arc flag must be 0 or 1");
            i++;
            got++;
        } else {
            bool digit = false;
            long whole = 0;
            if (d.p[i] == '+' || d.p[i] == '-') i++;
            for (; i < d.n && is_digit(d.p[i]); i++, digit = true)
                if (whole < 1000) whole = whole * 10 + (d.p[i] - '0');
            if (i < d.n && d.p[i] == '.')
                for (i++; i < d.n && is_digit(d.p[i]); i++) digit = true;
            if (!digit) BAD("icon: bad number");
            if (whole > 999) BAD("icon: number out of range");
            got++;
        }
    }
#undef BAD
}

/* Length of the well-formed UTF-8 sequence at p (n bytes left), 0 when it is not one:
 * a stray continuation byte, an overlong form, a surrogate, a code point above
 * U+10FFFF or a sequence cut short. */
static size_t utf8_len(const unsigned char *p, size_t n)
{
    unsigned c = p[0], lo = 0x80, hi = 0xBF;
    size_t len;
    if (c < 0x80) return 1;
    if (c >= 0xC2 && c <= 0xDF) len = 2;
    else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        if (c == 0xE0) lo = 0xA0;   /* overlong */
        if (c == 0xED) hi = 0x9F;   /* U+D800..DFFF */
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        if (c == 0xF0) lo = 0x90;   /* overlong */
        if (c == 0xF4) hi = 0x8F;   /* above U+10FFFF */
    } else {
        return 0;
    }
    if (n < len || p[1] < lo || p[1] > hi) return 0;
    for (size_t i = 2; i < len; i++)
        if ((p[i] & 0xC0) != 0x80) return 0;
    return len;
}

/* The 1-based line of the first byte that is not text (invalid UTF-8, NUL, a control
 * other than tab, CR and LF, or DEL), 0 when there is none. The lamp hands the stored
 * text and its name and note out in JSON, which such bytes would break. */
static int first_bad_line(const char *text, size_t len)
{
    const unsigned char *t = (const unsigned char *)text;
    int line = 1;
    for (size_t i = 0; i < len;) {
        unsigned c = t[i];
        if (c == '\n') line++;
        if ((c < 0x20 && c != '\t' && c != '\r' && c != '\n') || c == 0x7F) return line;
        size_t n = utf8_len(t + i, len - i);
        if (!n) return line;
        i += n;
    }
    return 0;
}

/* The line that starts at *pos, without its LF, the CRs and blanks before it and the
 * blanks at its start; *pos moves past the LF. Every CR at the end goes, not one: a
 * field ending in a CR would lose it the next time a client writes the text. */
static span_t next_line(const char *text, size_t len, size_t *pos)
{
    size_t e = *pos;
    while (e < len && text[e] != '\n') e++;
    span_t line = {text + *pos, e - *pos};
    *pos = e + 1;
    while (line.n && (line.p[line.n - 1] == '\r' || line.p[line.n - 1] == ' ' ||
                      line.p[line.n - 1] == '\t')) line.n--;
    return trim(line);
}

static void fail(int *err_line, char *err, size_t err_size, int line, const char *fmt, span_t w)
{
    *err_line = line;
    if (err_size) snprintf(err, err_size, fmt, (int)w.n, w.p);
}

bool form_text_parse(const char *text, size_t len, lamp_form_t *out,
                     int *err_line, char *err, size_t err_size)
{
    int dummy;
    if (!err_line) err_line = &dummy;
#define FAIL(line, ...) \
    do { *err_line = (line); if (err_size) snprintf(err, err_size, __VA_ARGS__); return false; } while (0)
#define FAILW(line, fmt, w) do { fail(err_line, err, err_size, (line), (fmt), (w)); return false; } while (0)

    if (len > FORM_MAX_TEXT) FAIL(0, "text is longer than %d bytes", FORM_MAX_TEXT);
    int bad = first_bad_line(text, len);
    if (bad) FAIL(bad, "invalid character");
    memset(out, 0, sizeof *out);
    bool have_name = false;
    size_t note_len = 0;
    size_t icon_len = 0;   /* only the length: form_text_icon gives the icon itself */

    size_t pos = 0;
    int line_no = 0;
    while (pos < len) {
        line_no++;
        span_t line = next_line(text, len, &pos);
        if (!line.n || line.p[0] == '#') continue;

        span_t rest = line;
        span_t kw = next_word(&rest);
        span_t arg = trim(rest);   /* name, note and icon: the rest of the line */

        if (word_is(kw, "name")) {
            if (!arg.n) FAIL(line_no, "name needs a text");
            if (arg.n > FORM_MAX_NAME) FAIL(line_no, "name is longer than %d bytes", FORM_MAX_NAME);
            if (have_name) FAIL(line_no, "name given twice");
            memcpy(out->name, arg.p, arg.n);
            out->name[arg.n] = 0;
            have_name = true;
        } else if (word_is(kw, "note")) {
            if (!arg.n) continue;
            size_t add = arg.n + (note_len ? 1 : 0);
            if (note_len + add > FORM_MAX_NOTE) FAIL(line_no, "note is longer than %d bytes", FORM_MAX_NOTE);
            if (note_len) out->note[note_len++] = ' ';
            memcpy(out->note + note_len, arg.p, arg.n);
            note_len += arg.n;
            out->note[note_len] = 0;
        } else if (word_is(kw, "icon")) {
            if (!arg.n) continue;
            size_t add = arg.n + (icon_len ? 1 : 0);
            if (icon_len + add > FORM_MAX_ICON) FAIL(line_no, "icon is longer than %d bytes", FORM_MAX_ICON);
            if (!icon_line_ok(arg, !icon_len, err, err_size)) {
                *err_line = line_no;
                return false;
            }
            icon_len += add;
        } else if (word_is(kw, "strip") || word_is(kw, "ring") || word_is(kw, "matrix")) {
            uint8_t kind = word_is(kw, "strip") ? FORM_KIND_STRIP
                         : word_is(kw, "ring")  ? FORM_KIND_RING : FORM_KIND_MATRIX;
            if (out->n_segments >= FORM_MAX_SEGMENTS) FAIL(line_no, "more than %d segments", FORM_MAX_SEGMENTS);
            span_t size = next_word(&rest);
            if (!size.n) FAILW(line_no, "%.*s needs a size", kw);
            form_segment_t *s = &out->segments[out->n_segments];
            long w = 0, h = 1;
            if (kind == FORM_KIND_MATRIX) {
                size_t x = 0;
                while (x < size.n && size.p[x] != 'x') x++;
                span_t ws = {size.p, x};
                span_t hs = {size.p + (x < size.n ? x + 1 : x), x < size.n ? size.n - x - 1 : 0};
                if (x >= size.n || !parse_num(ws, &w) || !parse_num(hs, &h)) FAILW(line_no, "bad size '%.*s'", size);
                if (w < 1 || h < 1 || w > FORM_MAX_SIDE || h > FORM_MAX_SIDE)
                    FAIL(line_no, "matrix side must be 1 to %d", FORM_MAX_SIDE);
            } else if (!parse_num(size, &w) || w < 1) {
                FAILW(line_no, "bad size '%.*s'", size);
            }
            s->kind = kind;
            s->w = (uint16_t)(w > 65535 ? 65535 : w);
            s->h = (uint16_t)h;
            for (span_t o = next_word(&rest); o.n; o = next_word(&rest)) {
                if (kind != FORM_KIND_MATRIX && word_is(o, "reversed")) {
                    s->reversed = true;
                } else if (kind == FORM_KIND_RING && word_is(o, "top")) {
                    long k;
                    span_t v = next_word(&rest);
                    if (!parse_num(v, &k) || k >= w) FAIL(line_no, "top needs a number below %ld", w);
                    s->top = (uint16_t)k;
                } else if (kind == FORM_KIND_MATRIX && word_is(o, "start")) {
                    span_t v = next_word(&rest);
                    int c = -1;
                    for (int i = 0; i < 4; i++)
                        if (word_is(v, k_corners[i])) c = i;
                    if (c < 0) FAIL(line_no, "start needs top-left, top-right, bottom-left or bottom-right");
                    s->corner = (uint8_t)c;
                } else if (kind == FORM_KIND_MATRIX && word_is(o, "zigzag")) {
                    s->zigzag = true;
                } else if (kind == FORM_KIND_MATRIX && word_is(o, "columns")) {
                    s->columns = true;
                } else {
                    FAILW(line_no, "unknown option '%.*s'", o);
                }
            }
            long total = (long)out->count + w * h;
            if (total > FORM_MAX_LEDS) FAIL(line_no, "more than %d LEDs", FORM_MAX_LEDS);
            s->first = (uint16_t)out->count;
            out->count = (int)total;
            out->n_segments++;
        } else {
            FAILW(line_no, "unknown keyword '%.*s'", kw);
        }
    }
    if (!have_name) FAIL(0, "no name");
    if (!out->n_segments) FAIL(0, "no segment");
    return true;
#undef FAIL
#undef FAILW
}

size_t form_text_icon(const char *text, size_t len, char *out, size_t max)
{
    if (!max) return 0;
    size_t n = 0;
    for (size_t pos = 0; pos < len;) {
        span_t rest = next_line(text, len, &pos);
        if (!word_is(next_word(&rest), "icon")) continue;
        span_t arg = trim(rest);
        if (!arg.n) continue;
        if (n && n < max - 1) out[n++] = ' ';
        size_t k = arg.n < max - 1 - n ? arg.n : max - 1 - n;
        memcpy(out + n, arg.p, k);
        n += k;
    }
    out[n] = 0;
    return n;
}

/* snprintf that appends at *len and never writes past max. */
static void put(char *out, size_t max, size_t *len, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void put(char *out, size_t max, size_t *len, const char *fmt, ...)
{
    if (*len + 1 >= max) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *len, max - *len, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    *len += (size_t)n < max - *len ? (size_t)n : max - *len - 1;
}

size_t form_text_describe(const lamp_form_t *f, char *out, size_t max)
{
    size_t len = 0;
    if (!max) return 0;
    out[0] = 0;
    put(out, max, &len, "PHYSICAL FORM: %s (custom form, %d segments, %d LEDs).", f->name, f->n_segments, f->count);
    put(out, max, &len,
        " The lamp renders as one flat strip: w=%d, h=1, idx 0..%d; x equals idx and y is 0, so x and y are not spatial.",
        f->count, f->count - 1);
    for (int i = 0; i < f->n_segments; i++) {
        const form_segment_t *s = &f->segments[i];
        int n = s->w * s->h;
        int a = s->first, b = s->first + n - 1;
        if (s->kind == FORM_KIND_RING)
            put(out, max, &len,
                " Segment %d: ring of %d LEDs, idx %d..%d; sx 0 is the top, rising clockwise, and sx %d sits next to sx 0 (angle = sx / sw).",
                i, n, a, b, n - 1);
        else if (s->kind == FORM_KIND_MATRIX)
            put(out, max, &len,
                " Segment %d: matrix %dx%d, idx %d..%d; sx 0..%d runs left to right, sy 0..%d top to bottom.",
                i, s->w, s->h, a, b, s->w - 1, s->h - 1);
        else
            put(out, max, &len, " Segment %d: strip of %d LEDs, idx %d..%d; sx 0..%d runs along it.", i, n, a, b, n - 1);
    }
    put(out, max, &len,
        " Per pixel a script also gets seg (segment number), segs (number of segments), kind (0 strip, 1 ring, 2 matrix), "
        "sx and sy (position inside the segment), sw and sh (segment size) and sidx (index inside the segment). "
        "Use these instead of idx ranges.");
    if (f->note[0]) put(out, max, &len, " Note from the owner: %s", f->note);
    return len;
}
