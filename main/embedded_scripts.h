/* Light effects that ship inside the firmware image and are written to the
 * lamp's storage on demand. */
#pragma once

#include "esp_err.h"
#include <stdint.h>

/* Writes the script `name` (source and bytecode) from the embedded text
 * [start, end) unless a script of that name is on the storage already.
 * ESP_OK when the script is on the storage afterwards, an error otherwise.
 * Safe to call from any task: the large buffers are on the heap. */
esp_err_t install_embedded_script(const char *name, const uint8_t *start, const uint8_t *end);
