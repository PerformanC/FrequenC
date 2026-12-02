/*
  Opus codec framing for FrequenC.

  License available on: licenses/performanc.license
*/

#ifndef OPUS_H
#define OPUS_H

#include <stddef.h>

/* INFO: how many 48 kHz samples an Opus packet holds, the amount the RTP
           timestamp advances by. Returns zero when the packet is unusable. */
unsigned int frequenc_opus_samples(unsigned char *data, size_t length);

/* INFO: the pre-skip of an OpusHead identifier header, zero when the data is
           not one. */
unsigned int frequenc_opus_preskip(unsigned char *data, size_t length);

#endif
