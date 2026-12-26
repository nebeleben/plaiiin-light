/* When a custom form may be stored and when it is applied. Pure, header-only,
 * so the rules run in host tests. */
#pragma once

#include <stdbool.h>

typedef enum {
    FORM_STORE_OK,           /* the form has the lamp's LED count: store and apply it */
    FORM_STORE_OK_RESTART,   /* other count, agreed: store it, save the count, restart */
    FORM_STORE_UNSUPPORTED,  /* not the strip build */
    FORM_STORE_COUNT,        /* other count, not (or not this count) agreed */
} form_store_decision_t;

/* agreed < 0: the request carried no agreement. */
static inline form_store_decision_t lamp_form_decide_store(bool strip_build, int lamp_count,
                                                           int form_count, int agreed)
{
    if (!strip_build) return FORM_STORE_UNSUPPORTED;
    if (form_count == lamp_count) return FORM_STORE_OK;
    if (agreed == form_count) return FORM_STORE_OK_RESTART;
    return FORM_STORE_COUNT;
}

static inline bool lamp_form_decide_apply(bool strip_build, bool stored, int lamp_count,
                                          int form_count)
{
    return strip_build && stored && form_count == lamp_count;
}
