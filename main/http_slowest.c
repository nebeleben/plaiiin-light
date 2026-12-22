#include "http_slowest.h"

#include <stdio.h>
#include <string.h>

void http_slowest_note(http_slowest_t *s, const char *method, const char *uri, uint32_t ms, int64_t at_s)
{
    if (ms >= HTTP_SLOW_MS) s->slow++;
    if (ms <= s->ms) return;
    s->ms = ms;
    s->at_s = at_s;
    int n = snprintf(s->request, sizeof(s->request), "%s ", method ? method : "?");
    if (n < 0 || (size_t)n >= sizeof(s->request)) n = (int)strlen(s->request);
    size_t at = (size_t)n;
    // The path only, and nothing that would need escaping in JSON.
    for (const char *p = uri ? uri : ""; *p && *p != '?' && at + 1 < sizeof(s->request); p++)
        s->request[at++] = (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) ? '_' : *p;
    s->request[at] = 0;
}
