#include "adpcm.h"

static const int16_t STEP[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767};
static const int8_t IDX[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

static inline int16_t step_decode(adpcm_state_t *st, int code)
{
    int step = STEP[st->index];
    int diff = step >> 3;
    if (code & 4) diff += step;
    if (code & 2) diff += step >> 1;
    if (code & 1) diff += step >> 2;
    int p = st->pred + ((code & 8) ? -diff : diff);
    if (p > 32767) p = 32767; else if (p < -32768) p = -32768;
    st->pred = p;
    int i = st->index + IDX[code];
    st->index = i < 0 ? 0 : i > 88 ? 88 : i;
    return p;
}

static inline int step_encode(adpcm_state_t *st, int s)
{
    int step = STEP[st->index], diff = s - st->pred, code = 0;
    if (diff < 0) { code = 8; diff = -diff; }
    if (diff >= step) { code |= 4; diff -= step; }
    step >>= 1;
    if (diff >= step) { code |= 2; diff -= step; }
    step >>= 1;
    if (diff >= step) code |= 1;
    step_decode(st, code);   // keep the decoder's state
    return code;
}

int adpcm_encode(adpcm_state_t *st, const int16_t *pcm, int samples, uint8_t *out)
{
    out[0] = st->pred & 0xff; out[1] = (uint16_t)st->pred >> 8; out[2] = st->index; out[3] = 0;
    for (int i = 0; i < samples; i += 2) {
        int a = step_encode(st, pcm[i]);
        int b = step_encode(st, pcm[i + 1]);
        out[ADPCM_HDR + i / 2] = a | (b << 4);
    }
    return ADPCM_HDR + samples / 2;
}

void adpcm_block_start(adpcm_state_t *st, const uint8_t *hdr)
{
    st->pred = (int16_t)(hdr[0] | (hdr[1] << 8));
    st->index = hdr[2] > 88 ? 88 : hdr[2];
}

void adpcm_decode(adpcm_state_t *st, const uint8_t *in, int bytes, int16_t *pcm)
{
    for (int i = 0; i < bytes; i++) {
        pcm[2 * i] = step_decode(st, in[i] & 15);
        pcm[2 * i + 1] = step_decode(st, in[i] >> 4);
    }
}
