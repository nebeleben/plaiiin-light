/* Canonical order (what scripts see) to wire order (how the LEDs are chained) for a custom form. */
#pragma once

#include <stdint.h>
#include "form_text.h"

/* map[canonical] = wire; map has form->count entries. */
void form_map_build(const lamp_form_t *form, uint16_t *map);
