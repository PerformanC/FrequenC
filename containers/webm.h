/*
  WebM/EBML container demuxing for FrequenC.

  License available on: licenses/performanc.license
*/

#ifndef WEBM_H
#define WEBM_H

#include <stddef.h>
#include <stdint.h>

struct frequenc_webm;

struct frequenc_webm_frame {
  unsigned char *data;
  size_t length;
  unsigned int samples;
};

/* INFO: read returns the bytes read, 0 at the end of the stream and a negative
           value on error. */
struct frequenc_webm *frequenc_webm_create(void *user_data, long (*read)(void *user_data, char *dest, size_t count));

void frequenc_webm_destroy(struct frequenc_webm *webm);

/* INFO: probing leaves queueing off and only sums the sample count up. */
void frequenc_webm_set_queue(struct frequenc_webm *webm, int queue_frames);

/* INFO: parses until target samples are queued, 0 queues the whole stream.
           Returns 0 on success, 1 once the stream ended and -1 on a read error. */
int frequenc_webm_pump(struct frequenc_webm *webm, unsigned long long target);

/* INFO: pops the oldest queued frame, the caller owns and frees frame->data. */
int frequenc_webm_pop(struct frequenc_webm *webm, struct frequenc_webm_frame *frame);

/* INFO: absolute byte offset read so far, a dropped transfer resumes from it. */
unsigned long long frequenc_webm_position(struct frequenc_webm *webm);

unsigned long long frequenc_webm_total(struct frequenc_webm *webm);

unsigned long long frequenc_webm_queued(struct frequenc_webm *webm);

unsigned int frequenc_webm_preskip(struct frequenc_webm *webm);

int frequenc_webm_exhausted(struct frequenc_webm *webm);

#endif
