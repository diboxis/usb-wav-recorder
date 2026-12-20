/*
 * USB audio recorder / player engine.
 *
 *  - USB Host + UAC 1.0 class driver (espressif/usb_host_uac)
 *  - Input stream -> PSRAM ring buffer -> WAV file on microSD
 *  - WAV file on microSD -> USB audio output
 *  - Level meter data and status for the UI
 *
 * All commands are asynchronous; poll recorder_get_status() from the UI.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    MODE_IDLE = 0,
    MODE_RECORDING,
    MODE_PLAYING,
    MODE_PAUSED,
} rec_mode_t;

typedef struct {
    rec_mode_t mode;
    bool       usb_in;        /* input stream is running */
    bool       usb_out;       /* output device is available */
    bool       sd_ok;
    bool       overrun;       /* audio was dropped during the current/last recording */
    uint32_t   rate;          /* capture sample rate, Hz */
    uint8_t    channels;      /* capture channels */
    uint32_t   pos_ms;        /* recording time or playback position */
    uint32_t   dur_ms;        /* playback duration (0 while recording) */
    int        peak_l;        /* 0..32767, max since the previous call */
    int        peak_r;
    uint64_t   sd_free_bytes;
    uint32_t   files_rev;     /* incremented when the file list changed */
    char       file[16];      /* file being recorded / played */
    char       last_saved[16];
    char       msg[72];       /* last status or error message */
} rec_status_t;

esp_err_t recorder_init(void);
void recorder_get_status(rec_status_t *out);

void recorder_cmd_record(void);
void recorder_cmd_stop(void);                     /* stops recording or playback */
void recorder_cmd_play(const char *name);         /* name inside /sdcard/REC */
void recorder_cmd_pause_toggle(void);
void recorder_cmd_seek(uint32_t ms);
void recorder_notify_files_changed(void);         /* e.g. after a file was deleted */
