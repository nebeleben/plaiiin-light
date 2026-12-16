#pragma once

#include <stdbool.h>

/* The name of the file a scene is stored in.
 *
 * A file name on the lamp's storage (SPIFFS) is at most 30 characters after
 * the "/". "scene.<name>.json" leaves 19 of them to the scene name, but a
 * scene name may be 32 characters long. So:
 *
 *   up to 19 characters:  scene.<name>.json          (as it always was)
 *   20 to 32 characters:  ':' <length> <packed name>
 *
 * The packed form uses that a scene name has only 64 different characters
 * (A-Z a-z 0-9 _ -), 6 bits each. The bits go 7 to a byte, first character
 * first, and every byte gets its top bit set, as does the length byte. That
 * makes 28 bytes for 32 characters, 30 with the ':' and the length. No such
 * byte is 0 or '/', and no other file of the storage starts with ':'.
 *
 * One name gives one file name and the other way round, so a scene is found
 * without a table and without opening files. Firmware before this scheme
 * does not list the packed files and leaves them alone.
 *
 * No ESP-IDF in here: the host tests build this file. */

#define SCENE_FILE_NAME_MAX   32   /* longest scene name; same as SCENE_MAX_NAME */
#define SCENE_FILE_PLAIN_MAX  19   /* longest name stored as scene.<name>.json */
#define SCENE_FILE_CAP        32   /* buffer for a file name: 30 characters, NUL, one spare */

/* The file name (without "/storage/") for a scene name. false if the name is
 * empty, longer than 32 or has a character a scene name may not have. */
bool scene_file_from_name(const char *name, char out[SCENE_FILE_CAP]);

/* The scene name for a file name as readdir gives it. false if the file is
 * not a scene. name: SCENE_FILE_NAME_MAX + 1 bytes. */
bool scene_name_from_file(const char *file, char *name);
