#include "scene_order.h"

#include <stdlib.h>
#include <string.h>

static int name_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int scene_order_next(char (*names)[SCENE_ORDER_NAME_CAP], int n, const char *current)
{
    if (!names || n <= 0) return -1;
    qsort(names, (size_t)n, sizeof(names[0]), name_cmp);
    if (!current || !current[0]) return 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(names[i], current) == 0) return (i + 1) % n;
    }
    return 0;
}
