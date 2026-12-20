#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define REC_DIR        "/sdcard/REC"
#define STORAGE_MAX_FILES 60   /* the UI shows the newest 60 recordings */

typedef struct {
    char     name[16];   /* 8.3 name, e.g. REC0001.WAV */
    uint32_t size;       /* bytes on disk */
    uint32_t dur_ms;     /* from the WAV header, 0 if unreadable */
} rec_file_t;

/** Full path of a recording in REC_DIR. */
void storage_path(char *out, size_t out_len, const char *name);

/** Next free name REC0001.WAV, REC0002.WAV ... (creates REC_DIR if needed). */
esp_err_t storage_next_name(char *out, size_t out_len);

/** List *.WAV in REC_DIR, newest (highest number) first. Returns the count. */
int storage_list(rec_file_t *out, int max);

esp_err_t storage_delete(const char *name);
