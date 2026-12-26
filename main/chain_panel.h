/* chain_to_panel: shared by led_control.c and form_map.c; no ESP-IDF includes so host tests can use it.
 * origin: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right (the led_origin_t values). */
#pragma once

#include <stdbool.h>

// Map a chain index `chain_i` (the i-th LED on the wire) into its panel coordinates
// (px,py) on a phys_w × phys_h grid given origin corner + serpentine wiring + axis.
// (px,py) are in *panel* (post-rotation) space — i.e. how the source image looks
// when oriented for the viewer.
//
// For multi-panel chains (e.g. the cube — five 8x8 faces wired back-to-back into
// one 320-LED strip) the chain row/col counter is taken modulo the panel size,
// so each face maps to the same (px,py) range and gets the same source image
// tiled onto it. Single-panel forms (tower) are unaffected because their chain
// already fits within phys_w*phys_h.
static inline void chain_to_panel(int chain_i, int phys_w, int phys_h,
                                  int origin, bool serpentine, int serp_axis,
                                  int *out_px, int *out_py)
{
    int x, y;
    if (serp_axis == 0) {
        // Chain advances along X within a row, then steps in Y.
        int row_chain = chain_i / phys_w;
        int col       = chain_i - row_chain * phys_w;
        int row       = (phys_h > 0) ? (row_chain % phys_h) : row_chain;
        // For serpentine wiring, every odd row reverses direction.
        if (serpentine && (row & 1)) col = phys_w - 1 - col;
        x = col;
        y = row;
    } else {
        // Chain advances along Y within a column, then steps in X.
        int col_chain = chain_i / phys_h;
        int row       = chain_i - col_chain * phys_h;
        int col       = (phys_w > 0) ? (col_chain % phys_w) : col_chain;
        if (serpentine && (col & 1)) row = phys_h - 1 - row;
        x = col;
        y = row;
    }
    // Origin corner: TL is the unflipped baseline.
    if (origin == 1 /* TR */ || origin == 3 /* BR */) x = phys_w - 1 - x;
    if (origin == 2 /* BL */ || origin == 3 /* BR */) y = phys_h - 1 - y;
    *out_px = x;
    *out_py = y;
}
