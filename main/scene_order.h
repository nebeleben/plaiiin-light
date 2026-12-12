#pragma once

// Scene stepping order — plain C with no ESP includes, so the host tests
// build it as-is.

#define SCENE_ORDER_NAME_CAP 33   /* SCENE_MAX_NAME + 1 (see scene_store.h) */

/** Sorts names[0..n) in place (strcmp order, the same as the effect walker)
 *  and returns the index of the entry after `current`, wrapping around.
 *  Returns 0 when `current` is NULL, empty or not in the list, and -1 when
 *  there are no names. */
int scene_order_next(char (*names)[SCENE_ORDER_NAME_CAP], int n, const char *current);
