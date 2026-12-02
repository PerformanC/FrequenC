/*
  Opus codec framing for FrequenC.

  Reads the table of contents byte of a packet to work out how many 48 kHz
  samples it carries, and the pre-skip out of an OpusHead identifier header.

  License available on: licenses/performanc.license
*/

#include <stddef.h>
#include <string.h>

#include "opus.h"

/* INFO: the table of contents byte holds the configuration in its top five
           bits and a frame count code in its bottom two. */
#define OPUS_CONFIG_SHIFT 3
#define OPUS_FRAME_CODE_MASK 0x03

/* INFO: the configurations that separate the three Opus modes. */
#define OPUS_CONFIG_SILK_MAX 12
#define OPUS_CONFIG_HYBRID_MAX 16
#define OPUS_CONFIG_CELT_NARROW_MAX 24

/* INFO: the code that stores an explicit frame count in the byte after the
           table of contents. */
#define OPUS_FRAME_CODE_ARBITRARY 3
#define OPUS_FRAME_COUNT_MASK 0x3F

/* INFO: an OpusHead is "OpusHead", a version, a channel count and then the
           little endian pre-skip. */
#define OPUS_HEAD_ID "OpusHead"
#define OPUS_HEAD_PRESKIP_OFFSET 10
#define OPUS_HEAD_MIN_LENGTH 19

unsigned int frequenc_opus_samples(unsigned char *data, size_t length) {
  /* INFO: samples in a single frame for each mode and frame size. */
  static const unsigned int silk_samples[4] = { 480, 960, 1920, 2880 };
  static const unsigned int hybrid_samples[2] = { 480, 960 };
  static const unsigned int celt_narrow_samples[2] = { 120, 240 };
  static const unsigned int celt_wide_samples[2] = { 480, 960 };

  if (length < 1) return 0;

  unsigned char config = (unsigned char)(data[0] >> OPUS_CONFIG_SHIFT);
  unsigned char code = (unsigned char)(data[0] & OPUS_FRAME_CODE_MASK);
  unsigned int samples = 0;

  if (config < OPUS_CONFIG_SILK_MAX) samples = silk_samples[code];
  else if (config < OPUS_CONFIG_HYBRID_MAX) samples = hybrid_samples[config & 1];
  else if (config < OPUS_CONFIG_CELT_NARROW_MAX) samples = celt_narrow_samples[config & 1];
  else samples = celt_wide_samples[config & 1];

  /* INFO: code zero is a single frame and codes one and two are a pair. */
  if (code == 0) return samples;
  if (code == 1 || code == 2) return samples * 2;

  if (code != OPUS_FRAME_CODE_ARBITRARY || length < 2) return 0;

  return samples * (unsigned char)(data[1] & OPUS_FRAME_COUNT_MASK);
}

unsigned int frequenc_opus_preskip(unsigned char *data, size_t length) {
  if (length < OPUS_HEAD_MIN_LENGTH) return 0;
  if (memcmp(data, OPUS_HEAD_ID, sizeof(OPUS_HEAD_ID) - 1) != 0) return 0;

  return (unsigned int)data[OPUS_HEAD_PRESKIP_OFFSET] | ((unsigned int)data[OPUS_HEAD_PRESKIP_OFFSET + 1] << 8);
}
