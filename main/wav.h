#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define WAV_HEADER_SIZE 44

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits;
    uint32_t data_offset;   /* byte offset of PCM data in the file */
    uint32_t data_size;     /* PCM bytes (clamped to what is really in the file) */
} wav_info_t;

/** Fill a canonical 44-byte PCM WAV header. */
void wav_make_header(uint8_t out[WAV_HEADER_SIZE], uint32_t sample_rate,
                     uint16_t channels, uint16_t bits, uint32_t data_bytes);

/** Parse a PCM WAV file (RIFF chunks are walked, so extra chunks are fine). */
bool wav_read_info(FILE *f, wav_info_t *info);

static inline uint32_t wav_bytes_per_sec(const wav_info_t *i)
{
    return i->sample_rate * i->channels * (i->bits / 8);
}

static inline uint32_t wav_duration_ms(const wav_info_t *i)
{
    uint32_t bps = wav_bytes_per_sec(i);
    return bps ? (uint32_t)(((uint64_t)i->data_size * 1000ULL) / bps) : 0;
}
