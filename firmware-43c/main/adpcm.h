#pragma once
// IMA ADPCM, 4 bits per sample (4x smaller than PCM16): speech over a slow or choppy Wi-Fi link.
// A block is a 4-byte header (int16 LE predictor, uint8 step index, uint8 0) then 2 samples per byte,
// low nibble first. The header carries the coder state, so every block decodes on its own.
#include <stdint.h>
typedef struct { int16_t pred; uint8_t index; } adpcm_state_t;
#define ADPCM_HDR 4
// samples must be even; writes ADPCM_HDR + samples / 2 bytes, returns that size
int adpcm_encode(adpcm_state_t *st, const int16_t *pcm, int samples, uint8_t *out);
// reads the header into *st (start of a block)
void adpcm_block_start(adpcm_state_t *st, const uint8_t *hdr);
// decodes bytes (after the header) into 2 * bytes samples
void adpcm_decode(adpcm_state_t *st, const uint8_t *in, int bytes, int16_t *pcm);
