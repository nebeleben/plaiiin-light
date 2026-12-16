#pragma once

#include <stdbool.h>

/* The names of the two files an effect is stored in: its source and the code
 * compiled from it.
 *
 * A file name on the lamp's storage (SPIFFS) is at most 30 characters after
 * the "/". "<name>.js" leaves 27 of them to the effect name, but an effect
 * name may be 32 characters long (that is what a swarm message and the
 * clients carry). So:
 *
 *   up to 27 characters:  <name>.js  and  <name>.bc      (as it always was)
 *   28 to 32 characters:  '=' <length> <packed name>     the source
 *                         '+' <length> <packed name>     the compiled code
 *
 * An effect name has 65 different characters (A-Z a-z 0-9 _ - .). Eight of
 * them are one number below 65^8, which is below 2^49, so they fit into 7
 * bytes of 7 bits; what is left over at the end of the name takes one byte
 * for each character. Every such byte gets its top bit set, as does the
 * length byte. That makes 28 bytes for 32 characters, 30 with the mark and
 * the length. No such byte is 0 or '/', no other file of the storage starts
 * with '=' or '+', and a packed name can't end in ".js".
 *
 * (Scene names do without the '.', so 6 bits are enough for a character
 * there: scene_file_name.h.)
 *
 * One name gives one file name and the other way round, so an effect is
 * found without a table and without opening files. Firmware before this
 * scheme does not list the packed files and leaves them alone.
 *
 * No ESP-IDF in here: the host tests build this file. */

#define JS_FILE_NAME_MAX   32   /* longest effect name that can be stored */
#define JS_FILE_PLAIN_MAX  27   /* longest name stored as <name>.js */
#define JS_FILE_CAP        32   /* buffer for a file name: 30 characters, NUL, one spare */

/* True for a name an effect can be stored under: 1 to 32 of A-Z a-z 0-9 _ - .
 * and not starting with a '.'. */
bool js_file_name_ok(const char *name);

/* The file name (without "/storage/") of the source, or with `compiled` of
 * the compiled code. false if the name is not js_file_name_ok(). */
bool js_file_from_name(const char *name, bool compiled, char out[JS_FILE_CAP]);

/* The effect name for a file name as readdir gives it, and which of the two
 * files it is. false if the file belongs to no effect. name: JS_FILE_NAME_MAX
 * + 1 bytes. */
bool js_name_from_file(const char *file, char *name, bool *compiled);
