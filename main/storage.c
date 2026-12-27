#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "wav.h"

static const char *TAG = "storage";

void storage_path(char *out, size_t out_len, const char *name)
{
    snprintf(out, out_len, "%s/%s", REC_DIR, name);
}

static bool has_wav_ext(const char *n)
{
    size_t len = strlen(n);
    if (len < 5) {
        return false;
    }
    const char *e = n + len - 4;
    return e[0] == '.' && tolower((unsigned char)e[1]) == 'w' &&
           tolower((unsigned char)e[2]) == 'a' && tolower((unsigned char)e[3]) == 'v';
}

esp_err_t storage_next_name(char *out, size_t out_len)
{
    struct stat st;
    if (stat(REC_DIR, &st) != 0) {
        if (mkdir(REC_DIR, 0777) != 0 && errno != EEXIST) {
            ESP_LOGE(TAG, "mkdir %s failed: errno %d", REC_DIR, errno);
            return ESP_FAIL;
        }
    }

    int max_idx = 0;
    DIR *d = opendir(REC_DIR);
    if (!d) {
        return ESP_FAIL;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int idx = 0;
        if (strncasecmp(e->d_name, "REC", 3) == 0 && has_wav_ext(e->d_name)) {
            idx = atoi(e->d_name + 3);
            if (idx > max_idx) {
                max_idx = idx;
            }
        }
    }
    closedir(d);

    if (max_idx >= 9999) {
        return ESP_ERR_NO_MEM;   /* no free names */
    }
    snprintf(out, out_len, "REC%04d.WAV", max_idx + 1);
    return ESP_OK;
}

static int cmp_name_desc(const void *a, const void *b)
{
    const rec_file_t *fa = (const rec_file_t *)a;
    const rec_file_t *fb = (const rec_file_t *)b;
    return strcasecmp(fb->name, fa->name);
}

int storage_list(rec_file_t *out, int max)
{
    DIR *d = opendir(REC_DIR);
    if (!d) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(d)) != NULL) {
        if (!has_wav_ext(e->d_name) || strlen(e->d_name) >= sizeof(out[0].name)) {
            continue;
        }
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", REC_DIR, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
            continue;
        }
        rec_file_t *f = &out[n];
        memset(f, 0, sizeof(*f));
        strncpy(f->name, e->d_name, sizeof(f->name) - 1);
        f->size = (uint32_t)st.st_size;

        FILE *fp = fopen(path, "rb");
        if (fp) {
            wav_info_t wi;
            if (wav_read_info(fp, &wi)) {
                f->dur_ms = wav_duration_ms(&wi);
            }
            fclose(fp);
        }
        n++;
    }
    closedir(d);
    qsort(out, (size_t)n, sizeof(out[0]), cmp_name_desc);
    return n;
}

esp_err_t storage_delete(const char *name)
{
    char path[64];
    storage_path(path, sizeof(path), name);
    return unlink(path) == 0 ? ESP_OK : ESP_FAIL;
}
