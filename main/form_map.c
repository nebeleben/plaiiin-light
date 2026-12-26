#include "form_map.h"
#include "chain_panel.h"

void form_map_build(const lamp_form_t *form, uint16_t *map)
{
    for (int i = 0; i < form->n_segments; i++) {
        const form_segment_t *s = &form->segments[i];
        int n = s->w * s->h;
        if (s->kind == FORM_KIND_MATRIX) {
            for (int c = 0; c < n; c++) {
                int px, py;
                chain_to_panel(c, s->w, s->h, s->corner, s->zigzag, s->columns ? 1 : 0, &px, &py);
                map[s->first + py * s->w + px] = (uint16_t)(s->first + c);
            }
        } else if (s->kind == FORM_KIND_RING) {
            for (int p = 0; p < n; p++)
                map[s->first + p] = (uint16_t)(s->first +
                    (s->reversed ? (s->top - p + n) % n : (s->top + p) % n));
        } else {
            for (int p = 0; p < n; p++)
                map[s->first + p] = (uint16_t)(s->first + (s->reversed ? n - 1 - p : p));
        }
    }
}
