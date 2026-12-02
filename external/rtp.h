/*
  Transport encryption for Discord voice RTP packets.

  License available on: licenses/performanc.license
*/

#ifndef RTP_H
#define RTP_H

#include <stddef.h>

#define RTP_MODE_AEAD "aead_aes256_gcm_rtpsize"
#define RTP_MODE_XCHACHA "aead_xchacha20_poly1305_rtpsize"

/* INFO: out must hold 12 + media_length + 20 bytes. Returns total length or -1. */
int rtp_encrypt(char *mode, unsigned char *key, unsigned int nonce, unsigned char *header, unsigned char *media, size_t media_length, unsigned char *out, size_t out_size);

#endif
