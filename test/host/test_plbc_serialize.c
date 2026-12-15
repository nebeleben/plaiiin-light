// Host tests for the size of a serialized effect program (components/plbc).
// Build: see Makefile. serialize.c is compiled in with a stub esp_err.h.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plbc.h"

static plbc_program_t P, Q;

static void fill(char *dst, size_t cap, char c)   // the longest string the field holds
{
    memset(dst, c, cap - 1);
    dst[cap - 1] = 0;
}

// A small program, like most effects: two tunes, one frame state, 300 bytes of code.
static void small_program(void)
{
    memset(&P, 0, sizeof P);
    P.mode = -1;
    P.n_params = 2; P.n_frame_state = 1; P.n_locals = 3; P.code_size = 300;
    for (int i = 0; i < 300; i++) P.code[i] = (uint8_t)i;
    strcpy(P.params[0].name, "speed"); P.params[0].min = 0; P.params[0].max = 10; P.params[0].def = 3; P.params[0].value = 4;
    strcpy(P.params[0].desc, "How fast");
    strcpy(P.params[1].name, "reverse"); P.params[1].max = 1; P.params[1].type = PLBC_PARAM_SWITCH;
    strcpy(P.frame_state_defs[0].name, "stamp");
}

// The largest program the struct can hold: every count and every string at its cap.
static void largest_program(void)
{
    memset(&P, 0, sizeof P);
    P.mode = 1; P.mode_switch = 1;
    P.n_params = PLBC_MAX_PARAMS; P.n_frame_state = PLBC_MAX_FRAME_STATE;
    P.n_pixel_state = PLBC_MAX_PIXEL_STATE; P.n_locals = PLBC_MAX_LOCALS; P.code_size = PLBC_MAX_CODE;
    memset(P.code, 0x5A, sizeof P.code);
    for (int i = 0; i < PLBC_MAX_PARAMS; i++) {
        fill(P.params[i].name, sizeof P.params[i].name, 'n');
        fill(P.params[i].desc, sizeof P.params[i].desc, 'd');
        P.params[i].max = 255; P.params[i].value = (float)i;
    }
    for (int i = 0; i < PLBC_MAX_FRAME_STATE; i++) fill(P.frame_state_defs[i].name, sizeof P.frame_state_defs[i].name, 'f');
    for (int i = 0; i < PLBC_MAX_PIXEL_STATE; i++) fill(P.pixel_state_defs[i].name, sizeof P.pixel_state_defs[i].name, 'p');
}

// The size is exact: a buffer of that size takes the program, one byte less does not,
// and what was written loads back as the same program.
static void check_exact(const char *what)
{
    size_t need = plbc_serialized_size(&P);
    uint8_t *buf = malloc(need + 16);
    memset(buf, 0xA5, need + 16);
    int n = plbc_serialize(&P, buf, need);
    assert(n == (int)need);
    for (int i = 0; i < 16; i++) assert(buf[need + i] == 0xA5);   // nothing past the size
    assert(plbc_serialize(&P, buf, need - 1) == -1);
    char err[64] = {0};
    memset(&Q, 0, sizeof Q);
    assert(plbc_load(buf, need, &Q, err, sizeof err) == ESP_OK);
    assert(Q.n_params == P.n_params && Q.code_size == P.code_size);
    assert(memcmp(Q.code, P.code, P.code_size) == 0);
    for (int i = 0; i < P.n_params; i++) {
        assert(strcmp(Q.params[i].name, P.params[i].name) == 0);
        assert(Q.params[i].value == P.params[i].value && Q.params[i].type == P.params[i].type);
    }
    free(buf);
    printf("  %s: %zu bytes\n", what, need);
}

static void test_a_small_program_needs_a_small_buffer(void)
{
    small_program();
    check_exact("small program");
    assert(plbc_serialized_size(&P) < 500);
}

static void test_the_largest_program_fits_far_below_16_kb(void)
{
    largest_program();
    check_exact("largest program");
    assert(plbc_serialized_size(&P) < 7000);
}

static void test_a_changed_tune_value_does_not_change_the_size(void)
{
    small_program();
    size_t before = plbc_serialized_size(&P);
    P.params[0].value = 9.5f;
    assert(plbc_serialized_size(&P) == before);
}

int main(void)
{
    test_a_small_program_needs_a_small_buffer();
    test_the_largest_program_fits_far_below_16_kb();
    test_a_changed_tune_value_does_not_change_the_size();
    printf("test_plbc_serialize: 3 tests ok\n");
    return 0;
}
