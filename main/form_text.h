/* The form text: a plain-text description of a lamp built from LED strips, rings and
 * matrices. The parser and the AI text writer are pure C so they run in host tests. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FORM_MAX_SEGMENTS 16
#define FORM_MAX_LEDS     1024
#define FORM_MAX_SIDE     64
#define FORM_MAX_NAME     32
#define FORM_MAX_NOTE     400
#define FORM_MAX_TEXT     2048
#define FORM_MAX_ICON     600    /* all icon lines joined with one blank */
#define FORM_PROMPT_MAX   3072   /* largest generated AI text incl. NUL */

typedef enum { FORM_KIND_STRIP = 0, FORM_KIND_RING = 1, FORM_KIND_MATRIX = 2 } form_kind_t;

typedef struct {
    uint8_t  kind;      /* form_kind_t */
    uint16_t w, h;      /* strip/ring: w = n, h = 1 */
    uint16_t first;     /* canonical index of the segment's first LED */
    bool     reversed;  /* strip, ring */
    uint16_t top;       /* ring: wire index inside the ring that sits at the top */
    uint8_t  corner;    /* matrix: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right */
    bool     zigzag;    /* matrix */
    bool     columns;   /* matrix */
} form_segment_t;

typedef struct {
    char name[FORM_MAX_NAME + 1];
    char note[FORM_MAX_NOTE + 1];
    int  n_segments;
    int  count;         /* total LEDs */
    form_segment_t segments[FORM_MAX_SEGMENTS];
} lamp_form_t;

/* true: *out filled. false: *err_line is the 1-based line (0 = the whole text), err the message. */
bool form_text_parse(const char *text, size_t len, lamp_form_t *out,
                     int *err_line, char *err, size_t err_size);

/* The icon of a text that parses: the path data of its icon lines joined with one blank,
 * cut at max - 1 and NUL-terminated. Returns the length written, 0 without an icon. A cut
 * (only with max below FORM_MAX_ICON + 1) falls anywhere, also inside a number or right
 * after a joining blank. */
size_t form_text_icon(const char *text, size_t len, char *out, size_t max);

/* The AI text for a form. Returns the length written (without NUL). */
size_t form_text_describe(const lamp_form_t *form, char *out, size_t max);

const char *form_kind_word(uint8_t kind);   /* "strip" | "ring" | "matrix" */
