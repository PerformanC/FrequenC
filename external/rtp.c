/*
  Transport encryption for Discord voice RTP packets.

  Both modes are AEAD with a 12-byte RTP header as AAD and the 4-byte nonce
  appended after the tag (rtpsize). libdave handles E2EE payloads separately.

  License available on: licenses/performanc.license
*/

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include <openssl/evp.h>

#include "rtp.h"

#define RTP_TAG_SIZE 16
#define RTP_HEADER_SIZE 12
#define RTP_NONCE_SIZE 4
#define RTP_XNONCE_SIZE 24

static int _rtp_seal(const EVP_CIPHER *cipher, unsigned char *key, unsigned char *nonce, size_t nonce_size,
  unsigned char *trailer, unsigned char *header, unsigned char *media, size_t media_length, unsigned char *out, size_t out_size) {
  if (out_size < RTP_HEADER_SIZE + media_length + RTP_TAG_SIZE + RTP_NONCE_SIZE) return -1;

  EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
  int length = 0;
  int total = 0;
  int result = -1;

  if (ctx == NULL) return -1;

  memcpy(out, header, RTP_HEADER_SIZE);

  if (EVP_EncryptInit_ex(ctx, cipher, NULL, NULL, NULL) != 1) goto done;
  if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, (int)nonce_size, NULL) != 1) goto done;
  if (EVP_EncryptInit_ex(ctx, NULL, NULL, key, nonce) != 1) goto done;
  if (EVP_EncryptUpdate(ctx, NULL, &length, header, RTP_HEADER_SIZE) != 1) goto done;
  if (EVP_EncryptUpdate(ctx, out + RTP_HEADER_SIZE, &length, media, (int)media_length) != 1) goto done;
  total = length;
  if (EVP_EncryptFinal_ex(ctx, out + RTP_HEADER_SIZE + total, &length) != 1) goto done;
  total += length;
  if (EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, RTP_TAG_SIZE, out + RTP_HEADER_SIZE + total) != 1) goto done;

  memcpy(out + RTP_HEADER_SIZE + total + RTP_TAG_SIZE, trailer, RTP_NONCE_SIZE);

  result = (int)(RTP_HEADER_SIZE + total + RTP_TAG_SIZE + RTP_NONCE_SIZE);

  done:
  EVP_CIPHER_CTX_free(ctx);

  return result;
}

static uint32_t _rtp_load32(unsigned char *p) {
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void _rtp_store32(unsigned char *p, uint32_t v) {
  p[0] = (unsigned char)(v & 0xFF);
  p[1] = (unsigned char)((v >> 8) & 0xFF);
  p[2] = (unsigned char)((v >> 16) & 0xFF);
  p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static uint32_t _rtp_rotl(uint32_t v, int c) {
  return (v << c) | (v >> (32 - c));
}

static void _rtp_quarter(uint32_t *x, int a, int b, int c, int d) {
  x[a] += x[b]; x[d] ^= x[a]; x[d] = _rtp_rotl(x[d], 16);
  x[c] += x[d]; x[b] ^= x[c]; x[b] = _rtp_rotl(x[b], 12);
  x[a] += x[b]; x[d] ^= x[a]; x[d] = _rtp_rotl(x[d], 8);
  x[c] += x[d]; x[b] ^= x[c]; x[b] = _rtp_rotl(x[b], 7);
}

static void _rtp_hchacha(unsigned char *subkey, unsigned char *key, unsigned char *nonce) {
  static unsigned char sigma[16] = { 'e', 'x', 'p', 'a', 'n', 'd', ' ', '3', '2', '-', 'b', 'y', 't', 'e', ' ', 'k' };
  uint32_t x[16];
  int i = 0;
  int j = 0;

  while (i < 4) {
    x[i] = _rtp_load32(sigma + (size_t)i * 4);
    x[i + 4] = _rtp_load32(key + (size_t)i * 4);
    x[i + 8] = _rtp_load32(key + 16 + (size_t)i * 4);
    x[i + 12] = _rtp_load32(nonce + (size_t)i * 4);
    i++;
  }

  i = 0;
  while (i < 10) {
    _rtp_quarter(x, 0, 4, 8, 12);
    _rtp_quarter(x, 1, 5, 9, 13);
    _rtp_quarter(x, 2, 6, 10, 14);
    _rtp_quarter(x, 3, 7, 11, 15);
    _rtp_quarter(x, 0, 5, 10, 15);
    _rtp_quarter(x, 1, 6, 11, 12);
    _rtp_quarter(x, 2, 7, 8, 13);
    _rtp_quarter(x, 3, 4, 9, 14);
    i++;
  }

  while (j < 4) {
    _rtp_store32(subkey + (size_t)j * 4, x[j]);
    _rtp_store32(subkey + 16 + (size_t)j * 4, x[j + 12]);
    j++;
  }
}

int rtp_encrypt(char *mode, unsigned char *key, unsigned int nonce, unsigned char *header, unsigned char *media, size_t media_length, unsigned char *out, size_t out_size) {
  unsigned char nonce_bytes[RTP_XNONCE_SIZE] = { 0 };
  unsigned char subkey[32];

  if (mode == NULL) return -1;

  nonce_bytes[0] = (unsigned char)((nonce >> 24) & 0xFF);
  nonce_bytes[1] = (unsigned char)((nonce >> 16) & 0xFF);
  nonce_bytes[2] = (unsigned char)((nonce >> 8) & 0xFF);
  nonce_bytes[3] = (unsigned char)(nonce & 0xFF);

  if (strcmp(mode, RTP_MODE_AEAD) == 0)
    return _rtp_seal(EVP_aes_256_gcm(), key, nonce_bytes, 12, nonce_bytes, header, media, media_length, out, out_size);

  if (strcmp(mode, RTP_MODE_XCHACHA) == 0) {
    _rtp_hchacha(subkey, key, nonce_bytes);

    return _rtp_seal(EVP_chacha20_poly1305(), subkey, nonce_bytes + RTP_XNONCE_SIZE - 12, 12, nonce_bytes, header, media, media_length, out, out_size);
  }

  return -1;
}
