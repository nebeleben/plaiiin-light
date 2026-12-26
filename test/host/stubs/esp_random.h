// Host stand-in for ESP-IDF esp_random.h.
#pragma once
#include <stdint.h>
static inline uint32_t esp_random(void) { return 12345u; }
