// ZRLE zlib stream on top of the tinfl decompressor in the ESP32-S3 ROM.
#include "rfb.h"
#include <stdlib.h>
#include <string.h>
#include "miniz.h"

struct rfb_inflater {
    tinfl_decompressor d; // ~11 KB
    size_t out_pos, pending_pos, pending_len;
    uint8_t *dict;        // TINFL_LZ_DICT_SIZE (32 KB), a separate allocation
};

rfb_inflater_t *rfb_inflater_new(void)
{
    uint8_t *dict = malloc(TINFL_LZ_DICT_SIZE); // the largest piece first
    rfb_inflater_t *z = dict ? calloc(1, sizeof(*z)) : NULL;
    if (!z) {
        free(dict);
        return NULL;
    }
    z->dict = dict;
    tinfl_init(&z->d);
    return z;
}

void rfb_inflater_free(rfb_inflater_t *z)
{
    if (z) free(z->dict);
    free(z);
}

bool rfb_inflate(rfb_inflater_t *z, const uint8_t *in, size_t *in_size, uint8_t *out, size_t *out_size)
{
    size_t consumed = 0;
    if (!z->pending_len) {
        size_t isz = *in_size, osz = TINFL_LZ_DICT_SIZE - z->out_pos;
        tinfl_status st = tinfl_decompress(&z->d, in, &isz, z->dict, z->dict + z->out_pos, &osz,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT);
        if (st < 0) return false;
        consumed = isz;
        z->pending_pos = z->out_pos;
        z->pending_len = osz;
        z->out_pos = (z->out_pos + osz) & (TINFL_LZ_DICT_SIZE - 1);
    }
    size_t n = z->pending_len < *out_size ? z->pending_len : *out_size;
    memcpy(out, z->dict + z->pending_pos, n);
    z->pending_pos += n;
    z->pending_len -= n;
    *in_size = consumed;
    *out_size = n;
    return true;
}
