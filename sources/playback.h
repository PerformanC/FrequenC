#ifndef PLAYBACK_H
#define PLAYBACK_H

#include <stddef.h>

struct frequenc_playback_callbacks {
  void *user_data;
  int (*send_rtp)(void *user_data, char *header, char *media, size_t media_length);
  int (*send_ws)(void *user_data, char *json, size_t length);
  int (*send_event)(void *user_data, char *json, size_t length);
};

struct frequenc_playback;

struct frequenc_playback *frequenc_playback_start(char *url, size_t url_len, char *guild_id, char *track_encoded,
  int ssrc, unsigned short start_seq, unsigned int start_timestamp, struct frequenc_playback_callbacks *callbacks);

void frequenc_playback_stop(struct frequenc_playback *playback);

/* INFO: stops, waits for the thread to exit, then frees. Never call holding the voice mutex. */
void frequenc_playback_destroy(struct frequenc_playback *playback);

int frequenc_playback_probe(char *path, unsigned long long *length_ms);

#endif
