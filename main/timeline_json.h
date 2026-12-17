#pragma once
// Fills the pure timeline document (timeline.h) from a scene's JSON.
#include "timeline.h"
#include "cJSON.h"

// The document on the heap, with room for exactly its cues (tl_doc_size),
// for the caller to free. NULL with *bad set: tl_no_memory, or the 400
// message (the shape errors of the scene document table, then tl_validate's).
// Seconds become milliseconds, rounded to 100 ms.
tl_doc_t *tl_doc_from_json(const cJSON *doc, const char **bad);

// Checks the document exactly as tl_doc_from_json does, without building it: a
// document of 16 cues is 13 KB in one piece, this takes about 1.5 KB whatever
// the cues. NULL, or what tl_doc_from_json would set *bad to.
const char *tl_json_check(const cJSON *doc);

// *bad when the document could not be allocated: "out of memory".
extern const char tl_no_memory[];

// True when the document has any of the keys "cues", "loop", "fade".
bool tl_json_has_timeline_keys(const cJSON *doc);
