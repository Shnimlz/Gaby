#ifndef GABRIELA_XMA2_DECODER_H
#define GABRIELA_XMA2_DECODER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GABRIELA_XMA2_PACKET_BYTES 2048u

typedef struct GabrielaXma2Decoder GabrielaXma2Decoder;
typedef struct GabrielaXma2PcmBlock GabrielaXma2PcmBlock;

enum GabrielaXma2Status {
  GABRIELA_XMA2_OK = 0,
  GABRIELA_XMA2_INVALID_ARGUMENT = 1,
  GABRIELA_XMA2_INVALID_FORMAT = 2,
  GABRIELA_XMA2_BAD_PACKET_SIZE = 3,
  GABRIELA_XMA2_OUT_OF_MEMORY = 4,
  GABRIELA_XMA2_DECODER_FAILURE = 5,
  GABRIELA_XMA2_PANIC = 6,
};

int32_t gabriela_xma2_decoder_create(uint32_t sample_rate, uint32_t channels,
                                    GabrielaXma2Decoder **out_decoder);
int32_t gabriela_xma2_decode_buffer(GabrielaXma2Decoder *decoder,
                                   const uint8_t *input, size_t input_len,
                                   GabrielaXma2PcmBlock **out_block);
void gabriela_xma2_decoder_destroy(GabrielaXma2Decoder *decoder);
const int16_t *gabriela_xma2_pcm_data(const GabrielaXma2PcmBlock *block);
size_t gabriela_xma2_pcm_sample_count(const GabrielaXma2PcmBlock *block);
void gabriela_xma2_pcm_destroy(GabrielaXma2PcmBlock *block);

#ifdef __cplusplus
}
#endif

#endif
