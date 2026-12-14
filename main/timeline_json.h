#pragma once
// Fills the pure timeline document (timeline.h) from a scene's JSON.
#include "timeline.h"
#include "cJSON.h"

// NULL, or the 400 message: the shape errors of the scene document table,
// then tl_validate's. `out` is cleared first. Seconds become milliseconds,
// rounded to 100 ms. tl_doc_t is ~12 KB: allocate it on the heap.
const char *tl_from_json(const cJSON *doc, tl_doc_t *out);

// True when the document has any of the keys "cues", "loop", "fade".
bool tl_json_has_timeline_keys(const cJSON *doc);
