#include "recorder.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/ringbuf.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "usb/usb_host.h"
#include "usb/uac_host.h"

#include "board.h"
#include "storage.h"
#include "wav.h"

static const char *TAG = "recorder";

/* ------------------------------- Tunables ------------------------------- */
#define RX_DRV_BUF_SIZE     (32 * 1024)   /* UAC driver ring buffer (input) */
#define RX_DRV_THRESHOLD    (8 * 1024)
#define TX_DRV_BUF_SIZE     (32 * 1024)   /* UAC driver ring buffer (output) */
#define TX_DRV_THRESHOLD    (8 * 1024)
#define RX_READ_CHUNK       4096
#define REC_RB_SIZE         (1024 * 1024) /* PSRAM buffer between USB and SD (~6 s @ 44.1k stereo) */
#define SD_WRITE_CHUNK      (16 * 1024)
#define PLAY_CHUNK          4096
#define MAX_FILE_BYTES      0xF0000000u   /* stay safely below the 4 GiB FAT32 / WAV limit */
#define MIN_FREE_BYTES      (2u * 1024 * 1024)
#define FSYNC_INTERVAL_US   2000000

/* --------------------------------- Types --------------------------------- */
typedef enum { EV_DRV, EV_DEV, EV_CMD } ev_kind_t;
typedef enum {
    CMD_REC_START,
    CMD_STOP,
    CMD_PLAY,
    CMD_PAUSE_TOGGLE,
    CMD_PLAY_DONE,
    CMD_FILES_CHANGED,
} cmd_t;

typedef struct {
    ev_kind_t kind;
    union {
        struct { uint8_t addr; uint8_t iface; uac_host_driver_event_t ev; } drv;
        struct { uac_host_device_handle_t h; uac_host_device_event_t ev; } dev;
        struct { cmd_t cmd; uint32_t arg; char name[16]; } cmd;
    };
} ev_t;

/* ------------------------------- Shared state ------------------------------ */
static QueueHandle_t     s_q;
static SemaphoreHandle_t s_lock;       /* protects s_st */
static SemaphoreHandle_t s_wr_done;    /* writer -> manager: file closed */
static rec_status_t      s_st;
static volatile rec_mode_t s_mode = MODE_IDLE;

static volatile int s_peak_l, s_peak_r;
static volatile bool s_rx_pending;

/* USB devices */
static uac_host_device_handle_t s_rx, s_tx;
static uint32_t s_rx_rate;
static uint8_t  s_rx_ch;
static bool     s_rx_suspended;
static uint8_t  s_rxbuf[RX_READ_CHUNK + 8] __attribute__((aligned(4)));
static uint32_t s_carry;

/* Recording */
static RingbufHandle_t  s_rb;
static TaskHandle_t     s_wr_task;
static FILE            *s_wr_file;
static volatile bool    s_rec_active;
static volatile bool    s_wr_failed;
static volatile uint32_t s_rec_bytes;
static volatile uint32_t s_overruns;
static uint32_t s_rec_rate;
static uint8_t  s_rec_ch;
static uint64_t s_free_at_start;

/* Playback */
static TaskHandle_t volatile s_play_task;
static FILE        *s_play_file;
static wav_info_t   s_play_info;
static uint8_t      s_play_out_ch;
static volatile bool s_play_stop, s_play_paused, s_seek_req;
static volatile uint32_t s_play_pos, s_seek_bytes;
static uint32_t     s_play_gen;

/* ------------------------------ Small helpers ------------------------------ */
static void log_to_sd(const char *line)
{
    if (!board_sd_is_mounted()) {
        return;
    }
    FILE *f = fopen(SD_MOUNT_POINT "/LOG.TXT", "a");
    if (!f) {
        return;
    }
    fprintf(f, "[%8lu ms] %s\n", (unsigned long)(esp_timer_get_time() / 1000), line);
    fclose(f);
}

static void set_msg(const char *fmt, ...)
{
    char buf[sizeof(s_st.msg)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    ESP_LOGI(TAG, "%s", buf);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.msg, buf, sizeof(s_st.msg));
    xSemaphoreGive(s_lock);
    log_to_sd(buf);
}

static void set_mode(rec_mode_t m)
{
    s_mode = m;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.mode = m;
    xSemaphoreGive(s_lock);
}

static void refresh_free_space(void)
{
    uint64_t total = 0, free_b = 0;
    if (board_sd_space(&total, &free_b)) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.sd_free_bytes = free_b;
        xSemaphoreGive(s_lock);
    }
}

static void bump_files_rev(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.files_rev++;
    xSemaphoreGive(s_lock);
}

static void post_cmd(cmd_t c, uint32_t arg, const char *name)
{
    ev_t ev = { .kind = EV_CMD };
    ev.cmd.cmd = c;
    ev.cmd.arg = arg;
    if (name) {
        strlcpy(ev.cmd.name, name, sizeof(ev.cmd.name));
    }
    if (xQueueSend(s_q, &ev, pdMS_TO_TICKS(50)) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

static void calc_peaks(const uint8_t *data, uint32_t bytes, uint8_t ch, int *pl, int *pr)
{
    const int16_t *s = (const int16_t *)data;
    const uint32_t frames = bytes / (2u * ch);
    int ml = 0, mr = 0;
    if (ch == 1) {
        for (uint32_t i = 0; i < frames; i++) {
            int v = s[i];
            if (v < 0) { v = -v; }
            if (v > ml) { ml = v; }
        }
        mr = ml;
    } else {
        for (uint32_t i = 0; i < frames; i++) {
            int l = s[2 * i], r = s[2 * i + 1];
            if (l < 0) { l = -l; }
            if (r < 0) { r = -r; }
            if (l > ml) { ml = l; }
            if (r > mr) { mr = r; }
        }
    }
    *pl = ml;
    *pr = mr;
}

static void publish_peaks(int pl, int pr)
{
    if (pl > s_peak_l) { s_peak_l = pl; }
    if (pr > s_peak_r) { s_peak_r = pr; }
}

/* ------------------------- UAC format negotiation ------------------------- */
static bool alt_has_rate(const uac_host_dev_alt_param_t *p, uint32_t rate)
{
    if (p->sample_freq_type > 0) {
        for (int i = 0; i < p->sample_freq_type && i < UAC_FREQ_NUM_MAX; i++) {
            if (p->sample_freq[i] == rate) {
                return true;
            }
        }
        return false;
    }
    return rate >= p->sample_freq_lower && rate <= p->sample_freq_upper;
}

/* Find a 16-bit PCM alternate setting; rates and channel counts are tried in the given order. */
static bool pick_format(uac_host_device_handle_t h, const uint32_t *rates, int n_rates,
                        const uint8_t *chs, int n_chs, uint32_t *out_rate, uint8_t *out_ch)
{
    uac_host_dev_info_t info;
    if (uac_host_get_device_info(h, &info) != ESP_OK) {
        return false;
    }
    for (int r = 0; r < n_rates; r++) {
        for (int c = 0; c < n_chs; c++) {
            for (uint8_t alt = 1; alt <= info.iface_alt_num; alt++) {
                uac_host_dev_alt_param_t p;
                if (uac_host_get_device_alt_param(h, alt, &p) != ESP_OK) {
                    continue;
                }
                if (p.format != 1 || p.bit_resolution != 16 || p.channels != chs[c]) {
                    continue;
                }
                if (p.subframe_size != 0 && p.subframe_size != 2) {
                    continue;
                }
                if (!alt_has_rate(&p, rates[r])) {
                    continue;
                }
                *out_rate = rates[r];
                *out_ch = chs[c];
                return true;
            }
        }
    }
    return false;
}

/* ------------------------------ UAC callbacks ------------------------------ */
static void uac_driver_cb(uint8_t addr, uint8_t iface_num, const uac_host_driver_event_t event, void *arg)
{
    (void)arg;
    ev_t ev = { .kind = EV_DRV };
    ev.drv.addr = addr;
    ev.drv.iface = iface_num;
    ev.drv.ev = event;
    xQueueSend(s_q, &ev, 0);
}

static void uac_device_cb(uac_host_device_handle_t h, const uac_host_device_event_t event, void *arg)
{
    (void)arg;
    if (event == UAC_HOST_DEVICE_EVENT_TX_DONE) {
        return;
    }
    if (event == UAC_HOST_DEVICE_EVENT_RX_DONE) {
        if (__atomic_exchange_n(&s_rx_pending, true, __ATOMIC_RELAXED)) {
            return;   /* one pending RX event is enough */
        }
    }
    ev_t ev = { .kind = EV_DEV };
    ev.dev.h = h;
    ev.dev.ev = event;
    if (xQueueSend(s_q, &ev, 0) != pdTRUE && event == UAC_HOST_DEVICE_EVENT_RX_DONE) {
        s_rx_pending = false;
    }
}

/* ---------------------------- Recording: writer ---------------------------- */
static void wr_finalize(FILE *f, uint32_t total)
{
    uint8_t hdr[WAV_HEADER_SIZE];
    wav_make_header(hdr, s_rec_rate, s_rec_ch, 16, total);
    fflush(f);
    if (fseek(f, 0, SEEK_SET) == 0) {
        fwrite(hdr, 1, WAV_HEADER_SIZE, f);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
}

static void writer_task(void *arg)
{
    (void)arg;
    uint8_t *buf = heap_caps_aligned_alloc(32, SD_WRITE_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (!buf) {
        ESP_LOGE(TAG, "writer buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* new recording session */
        FILE *f = s_wr_file;
        uint32_t total = 0;
        bool err = false;
        int64_t last_sync = esp_timer_get_time();

        for (;;) {
            size_t n = 0;
            void *p = xRingbufferReceiveUpTo(s_rb, &n, pdMS_TO_TICKS(100), SD_WRITE_CHUNK);
            if (p) {
                memcpy(buf, p, n);
                vRingbufferReturnItem(s_rb, p);
                if (!err) {
                    if (fwrite(buf, 1, n, f) != n) {
                        err = true;
                        s_wr_failed = true;
                        s_rec_active = false;      /* stop feeding */
                        ESP_LOGE(TAG, "SD write failed");
                    } else {
                        total += (uint32_t)n;
                    }
                }
            } else if (!s_rec_active) {
                break;                              /* stopped and fully drained */
            }

            int64_t now = esp_timer_get_time();
            if (!err && now - last_sync > FSYNC_INTERVAL_US) {
                fflush(f);
                fsync(fileno(f));                   /* keeps the directory entry (size) fresh */
                last_sync = now;
            }
        }

        wr_finalize(f, total);
        s_wr_file = NULL;
        xSemaphoreGive(s_wr_done);
    }
}

static void do_rec_start(void)
{
    if (s_mode != MODE_IDLE) {
        set_msg("Stop playback first");
        return;
    }
    if (!s_rx) {
        set_msg("No USB audio input");
        return;
    }
    if (!board_sd_is_mounted()) {
        if (board_sd_mount() != ESP_OK) {
            set_msg("SD card not found");
            return;
        }
        refresh_free_space();
        bump_files_rev();
    }

    uint64_t total = 0, free_b = 0;
    if (board_sd_space(&total, &free_b) && free_b < MIN_FREE_BYTES) {
        set_msg("SD card is full");
        return;
    }

    char name[16], path[64];
    if (storage_next_name(name, sizeof(name)) != ESP_OK) {
        set_msg("Can't create %s", REC_DIR);
        return;
    }
    storage_path(path, sizeof(path), name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        set_msg("Can't create %s", name);
        return;
    }
    uint8_t hdr[WAV_HEADER_SIZE];
    wav_make_header(hdr, s_rx_rate, s_rx_ch, 16, 0);
    if (fwrite(hdr, 1, WAV_HEADER_SIZE, f) != WAV_HEADER_SIZE) {
        fclose(f);
        set_msg("SD write error");
        return;
    }

    s_rec_rate = s_rx_rate;
    s_rec_ch = s_rx_ch;
    s_rec_bytes = 0;
    s_overruns = 0;
    s_wr_failed = false;
    s_free_at_start = free_b;
    s_wr_file = f;
    s_rec_active = true;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.file, name, sizeof(s_st.file));
    xSemaphoreGive(s_lock);
    set_mode(MODE_RECORDING);
    xTaskNotifyGive(s_wr_task);
    set_msg("Recording %s", name);
}

static void do_rec_stop(void)
{
    if (s_mode != MODE_RECORDING) {
        return;
    }
    s_rec_active = false;
    if (xSemaphoreTake(s_wr_done, pdMS_TO_TICKS(10000)) != pdTRUE) {
        set_msg("SD writer timeout");
    }
    set_mode(MODE_IDLE);

    char name[16];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(name, s_st.file, sizeof(name));
    strlcpy(s_st.last_saved, name, sizeof(s_st.last_saved));
    s_st.overrun = s_overruns > 0;
    xSemaphoreGive(s_lock);

    refresh_free_space();
    bump_files_rev();
    if (s_wr_failed) {
        set_msg("SD write error - %s may be incomplete", name);
    } else if (s_overruns > 0) {
        set_msg("Saved %s (audio was dropped)", name);
    } else {
        set_msg("Saved %s", name);
    }
}

/* ------------------------- Input stream (microphone) ------------------------- */
static void on_rx_connected(uint8_t addr, uint8_t iface)
{
    if (s_rx) {
        return;
    }
    const uac_host_device_config_t cfg = {
        .addr = addr,
        .iface_num = iface,
        .buffer_size = RX_DRV_BUF_SIZE,
        .buffer_threshold = RX_DRV_THRESHOLD,
        .callback = uac_device_cb,
        .callback_arg = NULL,
    };
    uac_host_device_handle_t h = NULL;
    if (uac_host_device_open(&cfg, &h) != ESP_OK) {
        set_msg("USB input: open failed (UAC 2.0 device?)");
        return;
    }
    uac_host_printf_device_param(h);

    const uint32_t rates[] = {44100, 48000};
    const uint8_t chs[] = {2, 1};
    uint32_t rate = 0;
    uint8_t ch = 0;
    if (!pick_format(h, rates, 2, chs, 2, &rate, &ch)) {
        set_msg("No 16-bit 44.1/48 kHz input format");
        uac_host_device_close(h);
        return;
    }
    const uac_host_stream_config_t sc = {
        .channels = ch, .bit_resolution = 16, .sample_freq = rate, .flags = 0,
    };
    esp_err_t r = uac_host_device_start(h, &sc);
    if (r != ESP_OK) {
        set_msg("Input start failed: %s", esp_err_to_name(r));
        uac_host_device_close(h);
        return;
    }
    s_rx = h;
    s_rx_rate = rate;
    s_rx_ch = ch;
    s_rx_suspended = false;
    s_carry = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.usb_in = true;
    s_st.rate = rate;
    s_st.channels = ch;
    xSemaphoreGive(s_lock);
    set_msg("Input ready: %" PRIu32 " Hz, %u ch", rate, ch);
}

static void handle_rx_done(void)
{
    uac_host_device_handle_t h = s_rx;
    if (!h || s_rx_suspended) {
        return;
    }
    const uint32_t frame = (uint32_t)s_rx_ch * 2u;

    for (int loop = 0; loop < 16; loop++) {
        uint32_t n = 0;
        esp_err_t r = uac_host_device_read(h, s_rxbuf + s_carry, RX_READ_CHUNK, &n, 0);
        if (r != ESP_OK || n == 0) {
            break;
        }
        uint32_t total = s_carry + n;
        uint32_t usable = total - (total % frame);

        if (usable) {
            int pl, pr;
            calc_peaks(s_rxbuf, usable, s_rx_ch, &pl, &pr);
            publish_peaks(pl, pr);

            if (s_rec_active) {
                if (xRingbufferSend(s_rb, s_rxbuf, usable, 0) == pdTRUE) {
                    s_rec_bytes += usable;
                } else {
                    s_overruns++;
                }
            }
        }
        s_carry = total - usable;
        if (s_carry) {
            memmove(s_rxbuf, s_rxbuf + usable, s_carry);
        }
        if (n < RX_READ_CHUNK) {
            break;   /* driver buffer drained */
        }
    }

    if (s_mode == MODE_RECORDING && s_rec_bytes >= MAX_FILE_BYTES) {
        set_msg("File size limit reached");
        do_rec_stop();
    }
}

/* ------------------------------- Playback ------------------------------- */
static void play_task(void *arg)
{
    const uint32_t gen = (uint32_t)(uintptr_t)arg;
    s_play_task = xTaskGetCurrentTaskHandle();
    FILE *f = s_play_file;
    const wav_info_t wi = s_play_info;
    const uint8_t in_ch = (uint8_t)wi.channels;
    const uint8_t out_ch = s_play_out_ch;
    const uint32_t in_frame = (uint32_t)in_ch * 2u;

    uint8_t *in = heap_caps_malloc(PLAY_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *out = (in_ch != out_ch) ? heap_caps_malloc(PLAY_CHUNK * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) : NULL;
    bool finished = false;

    if (!in || (in_ch != out_ch && !out)) {
        set_msg("Playback: out of memory");
    } else {
        uint32_t pos = 0;
        int fails = 0;
        fseek(f, (long)wi.data_offset, SEEK_SET);

        while (!s_play_stop) {
            if (s_play_paused) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (s_seek_req) {
                pos = s_seek_bytes - (s_seek_bytes % in_frame);
                if (pos > wi.data_size) {
                    pos = wi.data_size;
                }
                fseek(f, (long)(wi.data_offset + pos), SEEK_SET);
                s_play_pos = pos;
                s_seek_req = false;
            }
            uint32_t remaining = wi.data_size - pos;
            if (remaining < in_frame) {
                finished = true;
                break;
            }
            uint32_t want = remaining < PLAY_CHUNK ? remaining : PLAY_CHUNK;
            want -= want % in_frame;
            size_t got = fread(in, 1, want, f);
            got -= got % in_frame;
            if (got == 0) {
                finished = true;
                break;
            }

            int pl, pr;
            calc_peaks(in, (uint32_t)got, in_ch, &pl, &pr);
            publish_peaks(pl, pr);

            uint8_t *send = in;
            uint32_t send_len = (uint32_t)got;
            if (in_ch == 1 && out_ch == 2) {
                const int16_t *s = (const int16_t *)in;
                int16_t *d = (int16_t *)out;
                for (uint32_t i = 0; i < got / 2; i++) {
                    d[2 * i] = s[i];
                    d[2 * i + 1] = s[i];
                }
                send = out;
                send_len = (uint32_t)got * 2;
            } else if (in_ch == 2 && out_ch == 1) {
                const int16_t *s = (const int16_t *)in;
                int16_t *d = (int16_t *)out;
                for (uint32_t i = 0; i < got / 4; i++) {
                    d[i] = (int16_t)(((int)s[2 * i] + (int)s[2 * i + 1]) / 2);
                }
                send = out;
                send_len = (uint32_t)got / 2;
            }

            esp_err_t r = uac_host_device_write(s_tx, send, send_len, pdMS_TO_TICKS(500));
            if (r != ESP_OK) {
                if (s_play_stop || ++fails >= 4) {
                    if (!s_play_stop) {
                        set_msg("Playback write error: %s", esp_err_to_name(r));
                    }
                    break;
                }
                fseek(f, (long)(wi.data_offset + pos), SEEK_SET);   /* retry the same chunk */
                continue;
            }
            fails = 0;
            pos += (uint32_t)got;
            s_play_pos = pos;
        }

        if (finished && !s_play_stop) {
            for (int i = 0; i < 40 && !s_play_stop; i++) {   /* let the USB buffer drain */
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }

    free(in);
    free(out);
    fclose(f);
    s_play_file = NULL;
    post_cmd(CMD_PLAY_DONE, gen, NULL);
    s_play_task = NULL;
    vTaskDelete(NULL);
}

static void finish_playback(bool tx_gone)
{
    if (s_tx && !tx_gone) {
        uac_host_device_stop(s_tx);
    }
    if (s_rx && s_rx_suspended) {
        if (uac_host_device_resume(s_rx) != ESP_OK) {
            ESP_LOGW(TAG, "input resume failed");
        }
        s_rx_suspended = false;
        s_carry = 0;
    }
    set_mode(MODE_IDLE);
}

static void stop_playback_sync(bool tx_gone)
{
    if (s_mode != MODE_PLAYING && s_mode != MODE_PAUSED) {
        return;
    }
    s_play_stop = true;
    for (int i = 0; i < 200 && s_play_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    finish_playback(tx_gone);
}

static void do_play(const char *name)
{
    if (s_mode == MODE_RECORDING) {
        set_msg("Stop recording first");
        return;
    }
    if (!s_tx) {
        set_msg("No USB audio output device");
        return;
    }
    stop_playback_sync(false);

    char path[64];
    storage_path(path, sizeof(path), name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        set_msg("Can't open %s", name);
        return;
    }
    wav_info_t wi;
    if (!wav_read_info(f, &wi) || wi.bits != 16 || wi.channels > 2) {
        set_msg("Unsupported WAV (need 16-bit PCM, 1-2 ch)");
        fclose(f);
        return;
    }

    const uint32_t rates[1] = { wi.sample_rate };
    const uint8_t chs_st[2] = {2, 1};
    const uint8_t chs_mono[2] = {1, 2};
    uint32_t rate = 0;
    uint8_t och = 0;
    if (!pick_format(s_tx, rates, 1, wi.channels == 2 ? chs_st : chs_mono, 2, &rate, &och)) {
        set_msg("Output can't play %" PRIu32 " Hz", wi.sample_rate);
        fclose(f);
        return;
    }

    if (s_rx && !s_rx_suspended) {
        if (uac_host_device_suspend(s_rx) == ESP_OK) {
            s_rx_suspended = true;
        }
    }
    const uac_host_stream_config_t sc = {
        .channels = och, .bit_resolution = 16, .sample_freq = wi.sample_rate, .flags = 0,
    };
    esp_err_t r = uac_host_device_start(s_tx, &sc);
    if (r != ESP_OK) {
        set_msg("Output start failed: %s", esp_err_to_name(r));
        if (s_rx && s_rx_suspended) {
            uac_host_device_resume(s_rx);
            s_rx_suspended = false;
            s_carry = 0;
        }
        fclose(f);
        return;
    }
    uac_host_device_set_volume(s_tx, 50);     /* optional controls: errors are fine */
    uac_host_device_set_mute(s_tx, false);

    s_play_file = f;
    s_play_info = wi;
    s_play_out_ch = och;
    s_play_pos = 0;
    s_play_stop = false;
    s_play_paused = false;
    s_seek_req = false;
    s_play_gen++;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.file, name, sizeof(s_st.file));
    xSemaphoreGive(s_lock);
    set_mode(MODE_PLAYING);

    TaskHandle_t th = NULL;
    s_play_task = (TaskHandle_t)1;            /* "running" marker until the task registers itself */
    if (xTaskCreatePinnedToCore(play_task, "play", 6144, (void *)(uintptr_t)s_play_gen, 4,
                                &th, 1) != pdPASS) {
        s_play_task = NULL;
        fclose(f);
        s_play_file = NULL;
        finish_playback(false);
        set_msg("Can't start playback task");
        return;
    }
    set_msg("Playing %s", name);
}

/* --------------------------- Output (speaker) device --------------------------- */
static void on_tx_connected(uint8_t addr, uint8_t iface)
{
    if (s_tx) {
        return;
    }
    const uac_host_device_config_t cfg = {
        .addr = addr,
        .iface_num = iface,
        .buffer_size = TX_DRV_BUF_SIZE,
        .buffer_threshold = TX_DRV_THRESHOLD,
        .callback = uac_device_cb,
        .callback_arg = NULL,
    };
    uac_host_device_handle_t h = NULL;
    if (uac_host_device_open(&cfg, &h) != ESP_OK) {
        set_msg("USB output: open failed");
        return;
    }
    uac_host_printf_device_param(h);
    s_tx = h;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.usb_out = true;
    xSemaphoreGive(s_lock);
    set_msg("Output device ready");
}

/* ------------------------------ Disconnect handling ------------------------------ */
static void on_disconnected(uac_host_device_handle_t h)
{
    if (h == s_rx) {
        if (s_mode == MODE_RECORDING) {
            do_rec_stop();
        }
        s_rx = NULL;
        s_rx_suspended = false;
        s_rx_pending = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.usb_in = false;
        xSemaphoreGive(s_lock);
        set_msg("USB input disconnected");
    } else if (h == s_tx) {
        stop_playback_sync(true);
        s_tx = NULL;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.usb_out = false;
        xSemaphoreGive(s_lock);
        set_msg("USB output disconnected");
    }
    uac_host_device_close(h);
}

/* ------------------------------- Manager task ------------------------------- */
static void handle_cmd(const ev_t *ev)
{
    switch (ev->cmd.cmd) {
    case CMD_REC_START:
        do_rec_start();
        break;
    case CMD_STOP:
        if (s_mode == MODE_RECORDING) {
            do_rec_stop();
        } else {
            stop_playback_sync(false);
        }
        break;
    case CMD_PLAY:
        do_play(ev->cmd.name);
        break;
    case CMD_PAUSE_TOGGLE:
        if (s_mode == MODE_PLAYING) {
            s_play_paused = true;
            set_mode(MODE_PAUSED);
        } else if (s_mode == MODE_PAUSED) {
            s_play_paused = false;
            set_mode(MODE_PLAYING);
        }
        break;
    case CMD_PLAY_DONE:
        if (ev->cmd.arg == s_play_gen && (s_mode == MODE_PLAYING || s_mode == MODE_PAUSED)) {
            finish_playback(false);
        }
        break;
    case CMD_FILES_CHANGED:
        refresh_free_space();
        bump_files_rev();
        break;
    }
}

static void manager_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* wait until the USB host library is installed */

    const uac_host_driver_config_t uac_cfg = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = uac_driver_cb,
        .callback_arg = NULL,
    };
    esp_err_t r = uac_host_install(&uac_cfg);
    if (r != ESP_OK) {
        set_msg("UAC driver install failed: %s", esp_err_to_name(r));
    } else {
        ESP_LOGI(TAG, "UAC class driver installed");
    }

    refresh_free_space();     /* first call may scan the FAT: do it before any recording */
    bump_files_rev();

    int64_t last_tick = 0;
    for (;;) {
        ev_t ev;
        if (xQueueReceive(s_q, &ev, pdMS_TO_TICKS(250)) == pdTRUE) {
            switch (ev.kind) {
            case EV_DRV:
                if (ev.drv.ev == UAC_HOST_DRIVER_EVENT_RX_CONNECTED) {
                    on_rx_connected(ev.drv.addr, ev.drv.iface);
                } else if (ev.drv.ev == UAC_HOST_DRIVER_EVENT_TX_CONNECTED) {
                    on_tx_connected(ev.drv.addr, ev.drv.iface);
                }
                break;
            case EV_DEV:
                if (ev.dev.ev == UAC_HOST_DEVICE_EVENT_RX_DONE) {
                    s_rx_pending = false;
                    if (ev.dev.h == s_rx) {
                        handle_rx_done();
                    }
                } else if (ev.dev.ev == UAC_HOST_DRIVER_EVENT_DISCONNECTED) {
                    on_disconnected(ev.dev.h);
                } else if (ev.dev.ev == UAC_HOST_DEVICE_EVENT_TRANSFER_ERROR) {
                    ESP_LOGW(TAG, "USB transfer error");
                }
                break;
            case EV_CMD:
                handle_cmd(&ev);
                break;
            }
        }

        int64_t now = esp_timer_get_time();
        if (now - last_tick > 1000000) {
            last_tick = now;
            if (s_mode == MODE_RECORDING) {
                if (s_wr_failed) {
                    do_rec_stop();
                } else {
                    uint64_t written = s_rec_bytes;
                    uint64_t left = s_free_at_start > written ? s_free_at_start - written : 0;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_st.sd_free_bytes = left;
                    xSemaphoreGive(s_lock);
                    if (left < MIN_FREE_BYTES) {
                        set_msg("SD card is full");
                        do_rec_stop();
                    }
                }
            } else if (s_mode == MODE_IDLE) {
                static int idle_ticks;
                if (++idle_ticks >= 10) {
                    idle_ticks = 0;
                    refresh_free_space();
                }
            }
        }
    }
}

static void usb_lib_task(void *arg)
{
    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_cfg));
    ESP_LOGI(TAG, "USB host installed");
    xTaskNotifyGive((TaskHandle_t)arg);

    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

/* ---------------------------------- Public API ---------------------------------- */
esp_err_t recorder_init(void)
{
    s_q = xQueueCreate(16, sizeof(ev_t));
    s_lock = xSemaphoreCreateMutex();
    s_wr_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_q && s_lock && s_wr_done, ESP_ERR_NO_MEM, TAG, "rtos objects");

    s_rb = xRingbufferCreateWithCaps(REC_RB_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if (!s_rb) {
        ESP_LOGW(TAG, "PSRAM ring buffer failed, using a small internal one");
        s_rb = xRingbufferCreate(64 * 1024, RINGBUF_TYPE_BYTEBUF);
    }
    ESP_RETURN_ON_FALSE(s_rb, ESP_ERR_NO_MEM, TAG, "ring buffer");

    memset(&s_st, 0, sizeof(s_st));
    s_st.mode = MODE_IDLE;
    strlcpy(s_st.msg, "Connect USB audio interface", sizeof(s_st.msg));

    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(writer_task, "sd_writer", 4096, NULL, 3, &s_wr_task, 1) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "writer task");

    TaskHandle_t mgr = NULL;
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(manager_task, "rec_mgr", 8192, NULL, 4, &mgr, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "manager task");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(usb_lib_task, "usb_events", 4096, (void *)mgr, 5, NULL, 0) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "usb task");
    return ESP_OK;
}

void recorder_get_status(rec_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);

    out->peak_l = __atomic_exchange_n(&s_peak_l, 0, __ATOMIC_RELAXED);
    out->peak_r = __atomic_exchange_n(&s_peak_r, 0, __ATOMIC_RELAXED);
    out->sd_ok = board_sd_is_mounted();
    out->overrun = out->overrun || (s_mode == MODE_RECORDING && s_overruns > 0);

    if (out->mode == MODE_RECORDING) {
        uint32_t bps = s_rec_rate * s_rec_ch * 2u;
        out->pos_ms = bps ? (uint32_t)(((uint64_t)s_rec_bytes * 1000ULL) / bps) : 0;
    } else if (out->mode == MODE_PLAYING || out->mode == MODE_PAUSED) {
        uint32_t bps = wav_bytes_per_sec(&s_play_info);
        out->pos_ms = bps ? (uint32_t)(((uint64_t)s_play_pos * 1000ULL) / bps) : 0;
        out->dur_ms = wav_duration_ms(&s_play_info);
    }
}

void recorder_cmd_record(void)       { post_cmd(CMD_REC_START, 0, NULL); }
void recorder_cmd_stop(void)         { post_cmd(CMD_STOP, 0, NULL); }
void recorder_cmd_play(const char *name) { post_cmd(CMD_PLAY, 0, name); }
void recorder_cmd_pause_toggle(void) { post_cmd(CMD_PAUSE_TOGGLE, 0, NULL); }
void recorder_notify_files_changed(void) { post_cmd(CMD_FILES_CHANGED, 0, NULL); }

void recorder_cmd_seek(uint32_t ms)
{
    if (s_mode != MODE_PLAYING && s_mode != MODE_PAUSED) {
        return;
    }
    uint32_t bps = wav_bytes_per_sec(&s_play_info);
    s_seek_bytes = (uint32_t)(((uint64_t)ms * bps) / 1000ULL);
    s_seek_req = true;
}
