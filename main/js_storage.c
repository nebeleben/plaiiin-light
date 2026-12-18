#include "js_storage.h"
#include "js_file_name.h"
#include "sdkconfig.h"

#include "esp_spiffs.h"
#include "esp_partition.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "scene_run.h"   // write counter for GET /api/debug/writes
#include "plbc.h"  /* PLBC_MAGIC / PLBC_VERSION for the .bc freshness check */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "js_storage";
static const char *BASE_PATH = "/storage";
static const char *FS_LABEL = "storage";

#define MAX_NAME 48
#define MAX_SCRIPT_BYTES (48 * 1024)
/* Upper bound on a serialized .bc — matches the serialize buffer used by the
 * boot compile pass (main.c). A program maxes out well under this. Used by
 * js_storage_bc_current() to read a whole .bc for plbc_load() validation. */
#define BC_VALIDATE_MAX 8192

static bool name_is_valid(const char *name)
{
    if (!name || !*name) return false;
    size_t len = strlen(name);
    if (len > MAX_NAME) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) return false;
    }
    // Forbid "." / ".." / leading dot
    if (name[0] == '.') return false;
    return true;
}

// js_file_name.h fits every name an effect can be stored under into the 30
// characters a file name has here.
_Static_assert(CONFIG_SPIFFS_OBJ_NAME_LEN >= 32, "effect file names need 30 characters after the '/'");

/* The path of an effect's source or compiled code. A name that can be looked
 * up but not stored (33 to 48 characters) gets the path it always had: no
 * such file can exist, so the lookup finds nothing. */
static void effect_path(const char *name, bool compiled, char *out, size_t max_len)
{
    char file[JS_FILE_CAP];
    if (js_file_from_name(name, compiled, file)) snprintf(out, max_len, "%s/%s", BASE_PATH, file);
    else snprintf(out, max_len, "%s/%s.%s", BASE_PATH, name, compiled ? "bc" : "js");
}

static void full_path(const char *name, char *out, size_t max_len)
{
    effect_path(name, false, out, max_len);
}

static void full_path_bc(const char *name, char *out, size_t max_len)
{
    effect_path(name, true, out, max_len);
}

/* The effect name if `file` (as readdir gives it) is the source of an effect.
 * name: JS_FILE_NAME_MAX + 1 bytes. */
static bool source_file(const char *file, char *name)
{
    bool compiled = false;
    return js_name_from_file(file, name, &compiled) && !compiled;
}

bool js_storage_name_ok(const char *name)
{
    return js_file_name_ok(name);
}

/* How an effect file is written.
 *
 * Opening the stored file for writing empties it at once, so a write that
 * then failed (no space) left an empty or cut-off file under the effect's
 * name: an update destroyed the effect it was meant to replace, and a new
 * effect showed up in the list with nothing in it. So the bytes go to a
 * temporary file first. Only when all of them are stored does it take the
 * place of the stored file. A write that fails changes nothing.
 *
 * Fixed temporary names, one for the source, one for the compiled code and
 * one for the other files of the storage (scenes, the drawn frame, images and
 * their labels, through js_storage_put_file()), with s_write_lock so that one
 * write uses them at a time (uploads come from the HTTP task and the BLE
 * task, compiled code is also rewritten when a tune changes, a timed scene
 * stores a frame from its own task). Fixed names, because a file name has only
 * 30 characters and an effect's may already use them all. None ends in .js or
 * starts like an effect, a scene or an image, so no list sees them.
 * js_storage_init() removes one that a power cut left behind.
 *
 * The price: while an effect is updated, the old and the new version are both
 * on the storage, so an update needs free space for the whole new version. */
static const char *TMP_JS = "/storage/~js.tmp";
static const char *TMP_BC = "/storage/~bc.tmp";
static const char *TMP_FILE = "/storage/~f.tmp";   /* scenes, images: js_storage_put_file() */
static SemaphoreHandle_t s_write_lock;

static void write_lock(void)   { if (s_write_lock) xSemaphoreTake(s_write_lock, portMAX_DELAY); }
static void write_unlock(void) { if (s_write_lock) xSemaphoreGive(s_write_lock); }

/* The new file takes the stored one's place in two steps (the old one is
 * removed, the new one renamed), an effect's two files in more. In between
 * the name has no file, and a file that is removed while another task reads
 * it can't be read on. That happens: a lamp in a swarm rewrites an effect's
 * compiled code on the swarm task when a member's tune change arrives, and a
 * start of that effect from the HTTP task at that moment was answered "script
 * not found" or "play failed".
 *
 * s_place_lock is held for the exchange and by everything that reads, lists
 * or removes a file here (effects in this file; scenes, the drawn frame and
 * images in their stores, through js_storage_files_lock()), for as long as it
 * has the file or the directory open: a reader sees the old file or the new
 * one, whole. It is
 * recursive (the exchange of an effect holds it over both files) and is never
 * held while waiting for s_write_lock; a write takes s_write_lock first and
 * this one only for the exchange, which is short next to the write itself. */
static SemaphoreHandle_t s_place_lock;

static void place_lock(void)   { if (s_place_lock) xSemaphoreTakeRecursive(s_place_lock, portMAX_DELAY); }
static void place_unlock(void) { if (s_place_lock) xSemaphoreGiveRecursive(s_place_lock); }

void js_storage_files_lock(void)   { place_lock(); }
void js_storage_files_unlock(void) { place_unlock(); }

/* Both parts into the temporary file, one after the other, or no temporary
 * file. b may be NULL. open/write/close and not fopen/fwrite/fclose: stdio
 * keeps the last part of a file back and writes it in fclose, whose result
 * nobody looked at. That is how a 40000-byte upload ended as a 39936-byte
 * file that counted as stored. */
static bool write_tmp_parts(const char *tmp, const void *a, size_t alen, const void *b, size_t blen)
{
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        ESP_LOGE(TAG, "Can't open %s: %s", tmp, strerror(errno));
        return false;
    }
    bool wrote = write(fd, a, alen) == (ssize_t)alen
              && (!b || blen == 0 || write(fd, b, blen) == (ssize_t)blen);
    int werr = errno;
    int closed = close(fd);
    if (wrote && closed == 0) return true;
    ESP_LOGE(TAG, "Can't write %u bytes to %s: %s", (unsigned)(alen + blen), tmp,
             strerror(wrote ? errno : werr));
    unlink(tmp);
    return false;
}

static bool write_tmp(const char *tmp, const void *buf, size_t len)
{
    return write_tmp_parts(tmp, buf, len, NULL, 0);
}

/* The finished temporary file takes the place of the stored one. SPIFFS can't
 * rename onto an existing name, so the old file goes first. The rename needs
 * one free page; if there is none, a clean-up turns the pages of the file
 * just removed into free ones and the rename is tried once more. */
static bool put_in_place(const char *tmp, const char *path)
{
    place_lock();
    unlink(path);
    bool ok = rename(tmp, path) == 0;
    if (!ok) {
        esp_spiffs_gc(FS_LABEL, 4096);
        ok = rename(tmp, path) == 0;
    }
    if (!ok) {
        ESP_LOGE(TAG, "Can't put %s in place: %s", path, strerror(errno));
        unlink(tmp);
    }
    place_unlock();
    return ok;
}

/* The whole file into a new buffer, with a 0 after its last byte. */
static esp_err_t read_whole(const char *path, char **out, size_t *len_out)
{
    place_lock();
    esp_err_t err = ESP_OK;
    FILE *f = fopen(path, "rb");
    if (!f) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *buf = NULL;
        if (sz < 0 || sz > MAX_SCRIPT_BYTES) err = ESP_ERR_INVALID_SIZE;
        else if (!(buf = malloc((size_t)sz + 1))) err = ESP_ERR_NO_MEM;
        else {
            size_t n = fread(buf, 1, (size_t)sz, f);
            buf[n] = 0;
            *out = buf;
            if (len_out) *len_out = n;
        }
        fclose(f);
    }
    place_unlock();
    return err;
}

static bool is_stored(const char *path)
{
    struct stat st;
    place_lock();
    bool there = stat(path, &st) == 0;
    place_unlock();
    return there;
}

/* How much of the storage a write can really get.
 *
 * SPIFFS reports as used only the pages that hold data. What it leaves out
 * are the deleted pages: they count as free, but they can be written again
 * only after the clean-up has erased their block. And the clean-up can't
 * recover all of them. It goes through the blocks oldest first, and whenever
 * it moves the pages of a file out of a block, it writes that file's index
 * page anew. The old index page becomes a deleted page in a block the
 * clean-up has usually already passed. So a pass through the whole storage
 * leaves about one deleted page for every piece of a file it moved (a piece:
 * the pages of one file in one block). Measured on a lamp whose files lay in
 * 218 pieces: 241 deleted pages before the pass, 173 after it.
 *
 * So free here is: the pages that are erased now, plus the deleted pages
 * beyond one for every piece. With fewer deleted pages than pieces a pass
 * costs more pages than it gains. SPIFFS runs the clean-up before a write
 * whenever fewer than four blocks are erased, so then the loss counts too.
 *
 * Checked against real uploads on an ESP32-C5 and an ESP32, with files of
 * 5, 12 and 40 KB until the figure was used up: about 50 uploads the figure
 * allowed, none refused. It is a little low when the storage is nearly
 * full: 4 to 12 KB more than it said still went in, 16 KB more never did.
 * An effect needs about 2 KB more than its source: its compiled code and
 * the index pages of both files.
 *
 * SPIFFS has no call for the number of deleted pages or for where the files
 * lie, so this reads it from the flash: each
 * block starts with a table of 16-bit entries, one for each of its pages,
 * 0xffff for an erased page, 0 for a deleted one, otherwise the id of the
 * file, with the top bit set for an index page.
 *
 * Returns false when the storage doesn't look as expected; the caller then
 * falls back to total minus used. */
#define SPIFFS_ID_ERASED   0xffff
#define SPIFFS_ID_DELETED  0x0000
#define SPIFFS_ID_IX_FLAG  0x8000
#define SPIFFS_PAGE_HEADER 5        /* bytes of a page that aren't data */
#define MAX_PAGES_PER_BLOCK 64

static bool usable_pages(long *out)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, FS_LABEL);
    if (!part) return false;
    const size_t page = CONFIG_SPIFFS_PAGE_SIZE;
    const size_t block = part->erase_size;
    if (page <= SPIFFS_PAGE_HEADER || block < page * 2 || part->size < block * 3) return false;
    const size_t pages = block / page;
    size_t table_pages = (pages * sizeof(uint16_t)) / page;
    if (table_pages < 1) table_pages = 1;
    const size_t entries = pages - table_pages;      /* pages of a block that hold files */
    if (entries > MAX_PAGES_PER_BLOCK) return false;
    const size_t blocks = part->size / block;

    /* One bit for every file id, to count the files. */
    uint8_t *seen = (uint8_t *)calloc(1, SPIFFS_ID_IX_FLAG / 8);
    if (!seen) return false;

    size_t used = 0, deleted = 0, pieces = 0, index_pages = 0, files = 0, erased_blocks = 0;
    uint16_t ids[MAX_PAGES_PER_BLOCK];
    for (size_t b = 0; b < blocks; b++) {
        if (esp_partition_read(part, b * block, ids, entries * sizeof(uint16_t)) != ESP_OK) {
            free(seen);
            return false;
        }
        size_t erased_here = 0;
        for (size_t i = 0; i < entries; i++) erased_here += (ids[i] == SPIFFS_ID_ERASED);
        if (erased_here == entries) { erased_blocks++; continue; }
        for (size_t i = 0; i < entries; i++) {
            uint16_t id = ids[i];
            if (id == SPIFFS_ID_ERASED) continue;
            if (id == SPIFFS_ID_DELETED) { deleted++; continue; }
            used++;
            uint16_t file = id & (SPIFFS_ID_IX_FLAG - 1);
            if (!(seen[file / 8] & (1 << (file % 8)))) {
                seen[file / 8] |= (uint8_t)(1 << (file % 8));
                files++;
            }
            if (id & SPIFFS_ID_IX_FLAG) { index_pages++; continue; }
            /* a data page: a new piece unless this file was already met in this block */
            bool met = false;
            for (size_t k = 0; k < i && !met; k++) met = (ids[k] == id);
            if (!met) pieces++;
        }
    }
    free(seen);

    /* A file over about 26 KB has more than one index page, and a piece that
     * reaches from one into the next costs two. */
    size_t left_deleted = pieces + (index_pages > files ? index_pages - files : 0);
    /* SPIFFS keeps two blocks back for the clean-up to work in. */
    long pool = (long)entries * ((long)blocks - 2);
    long erased = pool - (long)used - (long)deleted;
    long after_pass = erased + (long)deleted - (long)left_deleted;
    /* With four or more erased blocks a write that fits into the erased pages
     * goes in without a clean-up. */
    long usable = (erased_blocks > 3 && erased > after_pass) ? erased : after_pass;
    if (usable < 0) usable = 0;
    *out = usable;
    return true;
}

/* A write is refused at once when it can't succeed, and new data also when it
 * would leave less than a reserve.
 *
 * SPIFFS itself refuses only after a clean-up of the whole storage: 3 to 13 s,
 * in which the lamp answers no request. And the less space is left, the longer
 * the clean-up takes for writes that do succeed. Measured on an ESP32 filled
 * until it refused, the slowest of about 100 tune changes and 100 scene saves:
 * 13.6 s without a reserve, 4.5 s with 8 KB, 4.2 s with 16 KB, 2 s with
 * 24 KB. So storage that people fill (effects, scenes, images) stops at the
 * reserve, which is left for what the lamp does in everyday use: every write
 * needs room for the new version next to the old one, also a tune change or a
 * drawn frame. Replacing something without making it larger may go into the reserve,
 * and so may compiled code, without which an effect can't play. */
#define PAGE_BYTES     (CONFIG_SPIFFS_PAGE_SIZE - SPIFFS_PAGE_HEADER)
#define RESERVE_PAGES  ((24 * 1024 + PAGE_BYTES - 1) / PAGE_BYTES)

/* The pages a file of that size takes while it is written: its data, its
 * index (the first index page covers 104 data pages, each further one 124),
 * and two more, as the index is written again at the end and by the rename. */
static long file_pages(size_t len)
{
    long data = (long)((len + PAGE_BYTES - 1) / PAGE_BYTES);
    return data + 1 + (data > 104 ? (data - 104 + 123) / 124 : 0) + 2;
}

static long stored_pages(const char *path)
{
    struct stat st;
    place_lock();
    bool there = stat(path, &st) == 0;
    place_unlock();
    return there ? file_pages((size_t)st.st_size) : 0;
}

/* need: pages of the new version; old: pages of the stored one it replaces. */
static bool has_room(long need, long old, bool may_use_reserve)
{
    long usable;
    if (!usable_pages(&usable)) return true;   /* unknown: SPIFFS decides */
    bool ok = usable >= need && (may_use_reserve || need <= old || usable - (need - old) >= RESERVE_PAGES);
    if (!ok) ESP_LOGW(TAG, "storage full: %ld pages needed, %ld usable", need, usable);
    return ok;
}

esp_err_t js_storage_put_file(const char *path, const void *head, size_t head_len,
                              const void *body, size_t body_len, bool may_use_reserve)
{
    if (!path || !head || head_len == 0) return ESP_ERR_INVALID_ARG;
    write_lock();
    esp_err_t err = JS_STORAGE_FULL;
    if (has_room(file_pages(head_len + (body ? body_len : 0)), stored_pages(path), may_use_reserve))
        err = write_tmp_parts(TMP_FILE, head, head_len, body, body_len)
              && put_in_place(TMP_FILE, path) ? ESP_OK : ESP_FAIL;
    write_unlock();
    return err;
}

esp_err_t js_storage_write_bc(const char *name, const void *buf, size_t len)
{
    if (!js_file_name_ok(name) || !buf) return ESP_ERR_INVALID_ARG;
    if (len > MAX_SCRIPT_BYTES) return ESP_ERR_INVALID_SIZE;
    char path[96];
    full_path_bc(name, path, sizeof(path));
    SCENE_RUN_COUNT_FILE_WRITE();
    write_lock();
    esp_err_t err = JS_STORAGE_FULL;
    if (has_room(file_pages(len), 0, true))
        err = write_tmp(TMP_BC, buf, len) && put_in_place(TMP_BC, path) ? ESP_OK : ESP_FAIL;
    write_unlock();
    return err;
}

esp_err_t js_storage_read_bc(const char *name, void **out, size_t *len_out)
{
    if (!name_is_valid(name) || !out) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path_bc(name, path, sizeof(path));
    return read_whole(path, (char **)out, len_out);
}

esp_err_t js_storage_remove_bc(const char *name)
{
    if (!name_is_valid(name)) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path_bc(name, path, sizeof(path));
    place_lock();
    int gone = unlink(path);
    place_unlock();
    return gone == 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t js_storage_init(void)
{
    if (esp_spiffs_mounted(FS_LABEL)) return ESP_OK;
    esp_vfs_spiffs_conf_t conf = {
        .base_path = BASE_PATH,
        .partition_label = FS_LABEL,
        .max_files = 6,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(err));
        return err;
    }
    if (!s_write_lock) s_write_lock = xSemaphoreCreateMutex();
    if (!s_place_lock) s_place_lock = xSemaphoreCreateRecursiveMutex();
    /* A write that a power cut interrupted leaves its temporary file. */
    unlink(TMP_JS);
    unlink(TMP_BC);
    unlink(TMP_FILE);
    size_t total = 0, used = 0;
    esp_spiffs_info(FS_LABEL, &total, &used);
    ESP_LOGI(TAG, "SPIFFS mounted at %s (%u / %u bytes used)", BASE_PATH, used, total);
    return ESP_OK;
}

esp_err_t js_storage_list(char *out, size_t max_len)
{
    if (!out || max_len == 0) return ESP_ERR_INVALID_ARG;
    place_lock();
    DIR *d = opendir(BASE_PATH);
    if (!d) {
        // Empty dir is fine.
        place_unlock();
        snprintf(out, max_len, "[]");
        return ESP_OK;
    }
    size_t pos = 0;
    int count = 0;
    pos += snprintf(out + pos, max_len - pos, "[");
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        char name[JS_FILE_NAME_MAX + 1];
        if (!source_file(entry->d_name, name)) continue;
        pos += snprintf(out + pos, max_len - pos,
                        "%s\"%s\"", count ? "," : "", name);
        count++;
        if (pos >= max_len) break;
    }
    snprintf(out + pos, max_len - pos, "]");
    closedir(d);
    place_unlock();
    return ESP_OK;
}

esp_err_t js_storage_read_head(const char *name, char *buf, size_t cap)
{
    if (!name_is_valid(name) || !buf || cap == 0) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path(name, path, sizeof(path));
    place_lock();
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, cap - 1, f) : 0;
    if (f) fclose(f);
    place_unlock();
    if (!f) return ESP_ERR_NOT_FOUND;
    buf[n] = 0;
    return ESP_OK;
}

esp_err_t js_storage_read(const char *name, char **out, size_t *len_out)
{
    if (!name_is_valid(name) || !out) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path(name, path, sizeof(path));
    return read_whole(path, out, len_out);
}

esp_err_t js_storage_write(const char *name, const char *source, size_t len)
{
    if (!js_file_name_ok(name) || !source) return ESP_ERR_INVALID_ARG;
    if (len > MAX_SCRIPT_BYTES) return ESP_ERR_INVALID_SIZE;
    char path[96];
    full_path(name, path, sizeof(path));
    SCENE_RUN_COUNT_FILE_WRITE();
    write_lock();
    esp_err_t err = JS_STORAGE_FULL;
    if (has_room(file_pages(len), stored_pages(path), false))
        err = write_tmp(TMP_JS, source, len) && put_in_place(TMP_JS, path) ? ESP_OK : ESP_FAIL;
    write_unlock();
    return err;
}

esp_err_t js_storage_write_effect(const char *name, const char *source, size_t len,
                                  const void *bc, size_t bc_len)
{
    if (!js_file_name_ok(name) || !source || !bc) return ESP_ERR_INVALID_ARG;
    if (len > MAX_SCRIPT_BYTES || bc_len > MAX_SCRIPT_BYTES) return ESP_ERR_INVALID_SIZE;
    char path[96], path_bc[96];
    full_path(name, path, sizeof(path));
    full_path_bc(name, path_bc, sizeof(path_bc));
    SCENE_RUN_COUNT_FILE_WRITE();
    SCENE_RUN_COUNT_FILE_WRITE();
    esp_err_t err = ESP_OK;
    write_lock();
    /* Both files are stored in full before either stored file is touched: if
     * the space runs out after all, it happens here. */
    if (!has_room(file_pages(len) + file_pages(bc_len), stored_pages(path) + stored_pages(path_bc), false)) {
        err = JS_STORAGE_FULL;
    } else if (!write_tmp(TMP_JS, source, len)) {
        err = ESP_FAIL;
    } else if (!write_tmp(TMP_BC, bc, bc_len)) {
        unlink(TMP_JS);
        err = ESP_ERR_NOT_FINISHED;
    } else {
        /* The old compiled code goes first and the new one comes last. If
         * the power fails in between, the source has no compiled code, and
         * the start-up pass compiles it again: the two can't end up
         * belonging to different versions. */
        place_lock();   /* one exchange: no reader meets the source without its code */
        unlink(path_bc);
        if (!put_in_place(TMP_JS, path)) {
            unlink(TMP_BC);
            err = ESP_FAIL;
        } else if (!put_in_place(TMP_BC, path_bc)) {
            err = ESP_ERR_NOT_FINISHED;
        }
        place_unlock();
    }
    write_unlock();
    return err;
}

esp_err_t js_storage_info(size_t *total, size_t *used, size_t *free_out, size_t *file_count)
{
    if (total)      *total = 0;
    if (used)       *used = 0;
    if (free_out)   *free_out = 0;
    if (file_count) *file_count = 0;
    size_t t = 0, u = 0;
    esp_err_t err = esp_spiffs_info(FS_LABEL, &t, &u);
    if (err != ESP_OK) return err;
    if (total) *total = t;
    if (used)  *used = u;
    if (free_out) {
        size_t on_paper = u > t ? 0 : t - u;
        long pages;
        size_t usable = on_paper;
        if (usable_pages(&pages)) usable = pages > RESERVE_PAGES ? (size_t)(pages - RESERVE_PAGES) * PAGE_BYTES : 0;
        *free_out = usable < on_paper ? usable : on_paper;
    }
    if (file_count) {
        place_lock();
        DIR *d = opendir(BASE_PATH);
        if (d) {
            struct dirent *entry;
            size_t count = 0;
            char name[JS_FILE_NAME_MAX + 1];
            while ((entry = readdir(d)) != NULL) {
                if (source_file(entry->d_name, name)) count++;
            }
            closedir(d);
            *file_count = count;
        }
        place_unlock();
    }
    return ESP_OK;
}

esp_err_t js_storage_remove(const char *name)
{
    if (!name_is_valid(name)) return ESP_ERR_INVALID_ARG;
    char path[96];
    full_path(name, path, sizeof(path));
    place_lock();
    int gone = unlink(path);
    int why = errno;
    place_unlock();
    if (gone != 0) return why == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    return ESP_OK;
}

bool js_storage_exists(const char *name)
{
    if (!name_is_valid(name)) return false;
    char path[96];
    full_path(name, path, sizeof(path));
    return is_stored(path);
}

bool js_storage_bc_exists(const char *name)
{
    if (!name_is_valid(name)) return false;
    char path[96];
    full_path_bc(name, path, sizeof(path));
    return is_stored(path);
}

bool js_storage_bc_current(const char *name)
{
    if (!name_is_valid(name)) return false;
    char path[96];
    full_path_bc(name, path, sizeof(path));
    place_lock();
    FILE *f = fopen(path, "rb");
    if (!f) { place_unlock(); return false; }

    /* Cheap reject first: magic(4) + version(1). */
    unsigned char hdr[5];
    size_t n = fread(hdr, 1, sizeof(hdr), f);
    if (n != sizeof(hdr) ||
        memcmp(hdr, PLBC_MAGIC, 4) != 0 ||
        hdr[4] != PLBC_VERSION) {
        fclose(f);
        place_unlock();
        return false;
    }

    /* Magic + version alone don't prove the .bc is loadable: the on-disk
     * layout can change *within* a version (e.g. a new per-param field), and
     * the old gate (version byte only) then passed a stale-but-same-version
     * .bc that the player later rejected at play time with "bytecode
     * truncated". So validate it the only way that can't drift: parse it with
     * plbc_load() — the exact reader the player uses. If it doesn't load, the
     * .bc is stale; return false so the boot pass recompiles it from .js. */
    uint8_t *buf = (uint8_t *)malloc(BC_VALIDATE_MAX);
    if (!buf) { fclose(f); place_unlock(); return true; }   /* OOM: assume current, don't churn */
    rewind(f);
    size_t len = fread(buf, 1, BC_VALIDATE_MAX, f);
    fclose(f);
    place_unlock();

    plbc_program_t *prog = (plbc_program_t *)malloc(sizeof(*prog));
    if (!prog) { free(buf); return true; }  /* OOM: assume current */
    bool ok = (plbc_load(buf, len, prog, NULL, 0) == ESP_OK);
    free(prog);
    free(buf);
    return ok;
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int js_storage_collect_sorted(char (*out)[64], int max_names)
{
    if (!out || max_names <= 0) return 0;
    place_lock();
    DIR *d = opendir(BASE_PATH);
    if (!d) { place_unlock(); return 0; }
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL && count < max_names) {
        if (source_file(entry->d_name, out[count])) count++;   // 64 bytes each, a name has at most 33
    }
    closedir(d);
    place_unlock();
    qsort(out, count, sizeof(out[0]), cmp_names);
    return count;
}
