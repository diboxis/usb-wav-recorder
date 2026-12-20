#include "wav.h"

#include <string.h>

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void wav_make_header(uint8_t out[WAV_HEADER_SIZE], uint32_t sample_rate,
                     uint16_t channels, uint16_t bits, uint32_t data_bytes)
{
    const uint16_t block_align = (uint16_t)(channels * (bits / 8));
    memcpy(out + 0, "RIFF", 4);
    put32(out + 4, 36u + data_bytes);
    memcpy(out + 8, "WAVE", 4);
    memcpy(out + 12, "fmt ", 4);
    put32(out + 16, 16);
    put16(out + 20, 1);                       /* PCM */
    put16(out + 22, channels);
    put32(out + 24, sample_rate);
    put32(out + 28, sample_rate * block_align);
    put16(out + 32, block_align);
    put16(out + 34, bits);
    memcpy(out + 36, "data", 4);
    put32(out + 40, data_bytes);
}

bool wav_read_info(FILE *f, wav_info_t *info)
{
    uint8_t buf[16];

    if (fseek(f, 0, SEEK_END) != 0) {
        return false;
    }
    long fsize = ftell(f);
    if (fsize < WAV_HEADER_SIZE) {
        return false;
    }
    if (fseek(f, 0, SEEK_SET) != 0 || fread(buf, 1, 12, f) != 12) {
        return false;
    }
    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    bool have_fmt = false;
    uint32_t pos = 12;

    while ((long)pos + 8 <= fsize) {
        uint8_t ch[8];
        if (fseek(f, (long)pos, SEEK_SET) != 0 || fread(ch, 1, 8, f) != 8) {
            return false;
        }
        uint32_t sz = get32(ch + 4);

        if (memcmp(ch, "fmt ", 4) == 0) {
            if (sz < 16 || fread(buf, 1, 16, f) != 16) {
                return false;
            }
            if (get16(buf) != 1) {            /* PCM only */
                return false;
            }
            info->channels = get16(buf + 2);
            info->sample_rate = get32(buf + 4);
            info->bits = get16(buf + 14);
            have_fmt = true;
        } else if (memcmp(ch, "data", 4) == 0) {
            if (!have_fmt) {
                return false;
            }
            info->data_offset = pos + 8;
            uint32_t avail = (uint32_t)fsize - info->data_offset;
            /* A recording interrupted by power loss may have size 0 in the header */
            info->data_size = (sz == 0 || sz > avail) ? avail : sz;
            return info->channels > 0 && info->sample_rate > 0 && info->bits > 0;
        }
        pos += 8 + sz + (sz & 1);
    }
    return false;
}
