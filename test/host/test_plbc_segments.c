// Host test: scripts see the segment a pixel is in (seg, segs, kind, sx, sy, sw, sh, sidx).
// `--dump` prints the base64 of the probe script's bytecode, `--dump 2` the second probe's
// (both pasted into the Swift tests, PlbcSegmentsTests).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plbc.h"

static int fails;

static const plbc_segment_t T[3] = {
    { 0, 24, 1, 1 },    // ring
    { 24, 8, 8, 2 },    // matrix
    { 88, 60, 1, 0 },   // strip
};

static void run(const char *body, int w, int h, const plbc_segment_t *segs, int n,
                int pixel, int *r, int *g, int *b)
{
    static plbc_program_t prog;
    static plbc_runtime_t rt;
    char src[2048], err[128] = "";
    snprintf(src, sizeof src, "%s", body);
    if (plbc_compile(src, strlen(src), &prog, err, sizeof err) != ESP_OK) {
        printf("compile failed: %s\n  %s\n", err, body); exit(1);
    }
    if (plbc_runtime_init(&rt, &prog, w, h) != ESP_OK) { puts("init failed"); exit(1); }
    plbc_runtime_set_segments(&rt, segs, n);
    uint8_t R, G, B;
    if (plbc_run_pixel(&prog, &rt, pixel, &R, &G, &B) != ESP_OK) { puts("run failed"); exit(1); }
    *r = R; *g = G; *b = B;
    plbc_runtime_free(&rt);
}

static void expect(const char *what, const char *body, int w, int h,
                   const plbc_segment_t *segs, int n, int pixel, int er, int eg, int eb)
{
    int r, g, b;
    run(body, w, h, segs, n, pixel, &r, &g, &b);
    if (r != er || g != eg || b != eb) {
        printf("FAIL %s: got (%d,%d,%d) want (%d,%d,%d)\n", what, r, g, b, er, eg, eb);
        fails++;
    }
}

#define SH(expr) "function shade(x,y,idx,frame,base,params){ " expr " }"

// Probe 1 reads seg, kind, sx and sy; probe 2 reads segs, sw, sh, sidx (and sx, sy) on a
// matrix that is not square, so a swapped w/h or a wrong opcode shows.
#define PROBE1 SH("emit(seg * 16 + kind, sx, sy);")
#define PROBE2 SH("emit(segs * 16 + sh, sw * 16 + sy, sidx * 16 + sx);")

// strip 4, then matrix 5x3
static const plbc_segment_t M[2] = { { 0, 4, 1, 0 }, { 4, 5, 3, 2 } };

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--dump") == 0) {
        static plbc_program_t prog;
        static uint8_t buf[8192];
        char err[128];
        const char *src = (argc > 2 && strcmp(argv[2], "2") == 0) ? PROBE2 : PROBE1;
        if (plbc_compile(src, strlen(src), &prog, err, sizeof err) != ESP_OK) { puts(err); return 1; }
        int n = plbc_serialize(&prog, buf, sizeof buf);
        static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < n; i += 3) {
            unsigned v = buf[i] << 16;
            if (i + 1 < n) v |= buf[i + 1] << 8;
            if (i + 2 < n) v |= buf[i + 2];
            putchar(tbl[v >> 18 & 63]); putchar(tbl[v >> 12 & 63]);
            putchar(i + 1 < n ? tbl[v >> 6 & 63] : '=');
            putchar(i + 2 < n ? tbl[v & 63] : '=');
        }
        putchar('\n');
        return 0;
    }

    expect("seg/kind/segs p0",   SH("emit(seg, kind, segs);"), 148, 1, T, 3, 0, 0, 1, 3);
    expect("seg/kind/segs p53",  SH("emit(seg, kind, segs);"), 148, 1, T, 3, 53, 1, 2, 3);
    expect("seg/kind/segs p147", SH("emit(seg, kind, segs);"), 148, 1, T, 3, 147, 2, 0, 3);
    expect("sx/sy/sidx p23",     SH("emit(sx, sy, sidx);"), 148, 1, T, 3, 23, 23, 0, 23);
    expect("sx/sy/sidx p53",     SH("emit(sx, sy, sidx);"), 148, 1, T, 3, 53, 5, 3, 29);
    expect("sx/sy/sidx p147",    SH("emit(sx, sy, sidx);"), 148, 1, T, 3, 147, 59, 0, 59);
    expect("sw/sh p0",           SH("emit(sw, sh, 0);"), 148, 1, T, 3, 0, 24, 1, 0);
    expect("sw/sh p53",          SH("emit(sw, sh, 0);"), 148, 1, T, 3, 53, 8, 8, 0);
    expect("sw/sh p147",         SH("emit(sw, sh, 0);"), 148, 1, T, 3, 147, 60, 1, 0);

    expect("no table seg",  SH("emit(seg, kind, segs);"), 16, 8, NULL, 0, 37, 0, 2, 1);
    expect("no table sx",   SH("emit(sx, sy, sidx);"), 16, 8, NULL, 0, 37, 5, 2, 37);
    expect("no table sw",   SH("emit(sw, sh, 0);"), 16, 8, NULL, 0, 37, 16, 8, 0);
    expect("no table strip", SH("emit(kind, sx, sw);"), 30, 1, NULL, 0, 7, 0, 7, 30);

    // pixel past the last segment: last segment's values, sidx counted on
    static const plbc_segment_t S2[2] = { { 0, 4, 1, 0 }, { 4, 2, 2, 2 } };
    expect("past last", SH("emit(seg, sx, sidx);"), 10, 1, S2, 2, 9, 1, 1, 5);
    // segments totalling 148 on a 150x1 grid: pixel 149 is the strip's sidx 61
    expect("past last 150 probe1", PROBE1, 150, 1, T, 3, 149, 32, 1, 1);
    expect("past last 150 sidx", SH("emit(seg, sx, sidx);"), 150, 1, T, 3, 149, 2, 1, 61);

    // probe 2 on strip 4 + matrix 5x3 (19 LEDs)
    expect("probe2 strip p2",  PROBE2, 19, 1, M, 2, 2,  33, 64, 34);
    expect("probe2 matrix p11", PROBE2, 19, 1, M, 2, 11, 35, 81, 114);
    expect("probe2 matrix p18", PROBE2, 19, 1, M, 2, 18, 35, 82, 228);
    expect("probe2 past last",  PROBE2, 20, 1, M, 2, 19, 35, 83, 240);

    // going backwards restarts the lookup
    {
        static plbc_program_t prog; static plbc_runtime_t rt;
        char err[64]; const char *s = SH("emit(seg, 0, 0);");
        plbc_compile(s, strlen(s), &prog, err, sizeof err);
        plbc_runtime_init(&rt, &prog, 148, 1);
        plbc_runtime_set_segments(&rt, T, 3);
        uint8_t r, g, b;
        plbc_run_pixel(&prog, &rt, 147, &r, &g, &b);
        plbc_run_pixel(&prog, &rt, 3, &r, &g, &b);
        if (r != 0) { printf("FAIL backwards: seg %d\n", r); fails++; }
        plbc_runtime_free(&rt);
    }

    expect("own let sx",    SH("let sx = 7; emit(sx, 0, 0);"), 148, 1, T, 3, 53, 7, 0, 0);
    expect("own let seg",   SH("let seg = 5; emit(seg, segs, 0);"), 148, 1, T, 3, 53, 5, 3, 0);
    expect("own @state seg", "// @state seg: 9\n" SH("emit(seg, 0, 0);"), 148, 1, T, 3, 53, 9, 0, 0);
    expect("let x keeps order", SH("let x = 1; emit(x, 0, 0);"), 30, 1, NULL, 0, 5, 5, 0, 0);

    // The wiring-check effect shipped with the strip firmware, at time 0.
    {
        static char eff[4096];
        FILE *fp = fopen("../../portal/segments.js", "rb");
        if (!fp) { puts("FAIL: cannot open ../../portal/segments.js"); return 1; }
        size_t n = fread(eff, 1, sizeof eff - 1, fp);
        fclose(fp);
        eff[n] = 0;
        expect("segments p0",   eff, 148, 1, T, 3, 0,   255, 255, 255);
        expect("segments p5",   eff, 148, 1, T, 3, 5,   200, 0, 0);
        expect("segments p24",  eff, 148, 1, T, 3, 24,  255, 255, 255);
        expect("segments p30",  eff, 148, 1, T, 3, 30,  0, 200, 0);
        expect("segments p100", eff, 148, 1, T, 3, 100, 0, 0, 200);
    }

    if (fails) return 1;
    puts("test_plbc_segments: ok");
    return 0;
}
