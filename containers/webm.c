/*
  WebM/EBML container demuxing for FrequenC.

  Pulls a WebM byte stream through a caller read callback and yields the Opus
  frames inside its clusters, together with their sample counts.

  License available on: licenses/performanc.license
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "utils.h"
#include "opus.h"

#include "webm.h"

/* INFO: element ids from the Matroska specification, the leading bits of an id
           encode its own length so the full value is compared verbatim. */
#define WEBM_ID_SEGMENT 0x18538067
#define WEBM_ID_CLUSTER 0x1F43B675
#define WEBM_ID_TRACKS 0x1654AE6B
#define WEBM_ID_TRACK_ENTRY 0xAE
#define WEBM_ID_TRACK_NUMBER 0xD7
#define WEBM_ID_CODEC_ID 0x86
#define WEBM_ID_CODEC_PRIVATE 0x63A2
#define WEBM_ID_TIMECODE 0xE7
#define WEBM_ID_POSITION 0xA7
#define WEBM_ID_PREV_SIZE 0xAB
#define WEBM_ID_SIMPLE_BLOCK 0xA3
#define WEBM_ID_BLOCK_GROUP 0xA0
#define WEBM_ID_BLOCK 0xA1
#define WEBM_ID_ENCRYPTED_BLOCK 0xAF
#define WEBM_ID_SILENT_TRACKS 0x5854

/* INFO: the Matroska CodecID an Opus track carries. */
#define WEBM_CODEC_OPUS "A_OPUS"

/* INFO: an id is at most four bytes and a size at most eight, the all ones
           size being reserved to mean an unknown length. */
#define WEBM_ID_MAX 4
#define WEBM_SIZE_MAX 8
#define WEBM_VINT_BITS 7
#define WEBM_UNKNOWN_SIZE ((uint64_t)-1)

#define WEBM_DEPTH_MAX 4
#define WEBM_STREAM_MIN_CAPACITY 8192
#define WEBM_ELEMENT_MAX (4 * 1024 * 1024)
#define WEBM_SCRATCH_PACKETS 64
#define WEBM_FRAMES_MIN_CAPACITY 256

/* INFO: a block is a track number, a two byte timecode and a flags byte whose
           middle two bits select the lacing. */
#define WEBM_BLOCK_TIMECODE_SIZE 2
#define WEBM_BLOCK_LACING_MASK 0x06
#define WEBM_BLOCK_LACING_SHIFT 1

/* INFO: the lacing modes, the count byte holds the laces minus one and a Xiph
           size keeps reading while it sees a continuation byte. */
#define WEBM_LACING_NONE 0
#define WEBM_LACING_XIPH 1
#define WEBM_LACING_FIXED 2
#define WEBM_LACING_EBML 3
#define WEBM_LACE_MAX 16
#define WEBM_XIPH_CONTINUATION 255

struct _webm_packet {
  unsigned char *data;
  size_t length;
  unsigned int samples;
};

struct _webm_level {
  uint32_t id;
  uint64_t remaining;
};

struct frequenc_webm {
  void *user_data;
  long (*read)(void *user_data, char *dest, size_t count);

  unsigned char *buffer;
  size_t length;
  size_t capacity;

  /* INFO: offset is the absolute position of buffer[0], a dropped transfer
             resumes from it instead of restarting the track. */
  unsigned long long offset;

  uint64_t opus_track;
  unsigned int preskip;

  /* INFO: probing leaves queue_frames at 0 and only sums the samples up. */
  int queue_frames;
  struct frequenc_webm_frame *frames;
  size_t frames_head;
  size_t frames_count;
  size_t frames_capacity;
  unsigned long long queued_samples;
  unsigned long long total_samples;

  struct _webm_level levels[WEBM_DEPTH_MAX];
  int depth;
  int exhausted;
};

/* INFO: reads the width of an EBML variable length field, the zero bits before
           the first set one give it. */
static int _webm_field_width(unsigned char *data, size_t left, size_t maximum, size_t *width) {
  unsigned char mask = 0x80;
  size_t length = 1;

  if (left == 0) return -1;

  while (length <= maximum && (data[0] & mask) == 0) {
    mask >>= 1;
    length++;
  }

  if (length > maximum || length > left) return -1;

  *width = length;

  return 0;
}

/* INFO: reads an element id, it shares the length marker of a variable length
           integer but keeps the marker bits as part of the id. */
static int _webm_read_id(unsigned char *data, size_t left, uint32_t *id, size_t *length) {
  size_t width = 0;
  size_t i = 0;

  if (_webm_field_width(data, left, WEBM_ID_MAX, &width) != 0) return -1;

  *id = 0;

  while (i < width) {
    *id = (*id << 8) | data[i];
    i++;
  }

  *length = width;

  return 0;
}

/* INFO: reads a variable length integer, an all ones value being the reserved
           unknown size. */
static int _webm_read_vint(unsigned char *data, size_t left, uint64_t *value, size_t *length) {
  size_t width = 0;
  size_t i = 1;
  unsigned char mask = 0;

  if (_webm_field_width(data, left, WEBM_SIZE_MAX, &width) != 0) return -1;

  mask = (unsigned char)(0x80 >> (width - 1));
  *value = (uint64_t)(data[0] & (mask - 1));

  while (i < width) {
    *value = (*value << 8) | data[i];
    i++;
  }

  if (*value == (1ULL << (WEBM_VINT_BITS * width)) - 1) *value = WEBM_UNKNOWN_SIZE;

  *length = width;

  return 0;
}

/* INFO: reads a complete element header out of an already buffered body. */
static int _webm_read_element(unsigned char *data, size_t length, uint32_t *id, uint64_t *size, size_t *header_length) {
  size_t id_length = 0;
  size_t size_length = 0;

  if (_webm_read_id(data, length, id, &id_length) != 0) return -1;
  if (_webm_read_vint(data + id_length, length - id_length, size, &size_length) != 0) return -1;

  *header_length = id_length + size_length;

  return 0;
}

/* INFO: splits a block body into its Opus frames, every lace but the last
           carries its own size and the last takes whatever is left. */
static int _webm_block_frames(unsigned char *data, size_t length, struct _webm_packet *packets, size_t *count, size_t max) {
  uint64_t track = 0;
  size_t track_length = 0;
  size_t pos = 0;
  unsigned char lacing = 0;
  size_t sizes[WEBM_LACE_MAX] = { 0 };
  size_t laces = 0;
  size_t used = 0;
  size_t i = 0;

  if (_webm_read_vint(data, length, &track, &track_length) != 0) return -1;

  pos = track_length + WEBM_BLOCK_TIMECODE_SIZE;
  if (pos + 1 > length) return -1;

  lacing = (unsigned char)((data[pos] & WEBM_BLOCK_LACING_MASK) >> WEBM_BLOCK_LACING_SHIFT);
  pos++;

  if (lacing == WEBM_LACING_NONE) {
    if (*count >= max) return -1;

    packets[*count].data = data + pos;
    packets[*count].length = length - pos;
    packets[*count].samples = frequenc_opus_samples(data + pos, length - pos);
    (*count)++;

    return 0;
  }

  if (pos + 1 > length) return -1;

  laces = (size_t)data[pos++] + 1;
  if (laces > WEBM_LACE_MAX) return -1;

  if (lacing == WEBM_LACING_FIXED) {
    size_t each = (length - pos) / laces;

    while (i + 1 < laces) {
      sizes[i++] = each;
      used += each;
    }
  } else if (lacing == WEBM_LACING_XIPH) {
    while (i + 1 < laces) {
      size_t size = 0;
      unsigned char byte = 0;

      do {
        if (pos >= length) return -1;
        byte = data[pos++];
        size += byte;
      } while (byte == WEBM_XIPH_CONTINUATION);

      sizes[i++] = size;
      used += size;
    }
  } else {
    /* INFO: EBML lacing stores the first size unsigned and each next one as a
               signed difference from the previous. */
    int64_t previous = 0;

    while (i + 1 < laces) {
      uint64_t raw = 0;
      size_t width = 0;

      if (_webm_read_vint(data + pos, length - pos, &raw, &width) != 0) return -1;
      if (raw == WEBM_UNKNOWN_SIZE) return -1;

      pos += width;

      if (i == 0) previous = (int64_t)raw;
      else previous += (int64_t)raw - (int64_t)((1ULL << (WEBM_VINT_BITS * width - 1)) - 1);

      if (previous < 0) return -1;

      sizes[i++] = (size_t)previous;
      used += (size_t)previous;
    }
  }

  if (used > length - pos) return -1;

  sizes[laces - 1] = length - pos - used;

  i = 0;
  while (i < laces) {
    if (*count >= max) return -1;

    packets[*count].data = data + pos;
    packets[*count].length = sizes[i];
    packets[*count].samples = frequenc_opus_samples(data + pos, sizes[i]);
    (*count)++;

    pos += sizes[i];
    i++;
  }

  return 0;
}

/* INFO: walks the tracks element and remembers the number of the Opus track
           and the pre-skip in its CodecPrivate. */
static int _webm_find_opus_track(unsigned char *data, size_t length, uint64_t *track_number, unsigned int *preskip) {
  size_t pos = 0;

  *track_number = 1;
  *preskip = 0;

  while (pos < length) {
    uint32_t id = 0;
    uint64_t size = 0;
    size_t header_length = 0;

    if (_webm_read_element(data + pos, length - pos, &id, &size, &header_length) != 0) return -1;

    size_t body = pos + header_length;
    size_t end = size == WEBM_UNKNOWN_SIZE ? length : body + (size_t)size;
    if (end > length) return -1;

    if (id == WEBM_ID_TRACK_ENTRY) {
      uint64_t number = 0;
      int is_opus = 0;
      size_t inner = body;

      while (inner < end) {
        uint32_t child = 0;
        uint64_t child_size = 0;
        size_t child_header = 0;

        if (_webm_read_element(data + inner, end - inner, &child, &child_size, &child_header) != 0) break;

        size_t child_body = inner + child_header;
        size_t child_end = child_size == WEBM_UNKNOWN_SIZE ? end : child_body + (size_t)child_size;

        if (child == WEBM_ID_TRACK_NUMBER) {
          uint64_t value = 0;
          size_t value_length = 0;

          if (_webm_read_vint(data + child_body, child_end - child_body, &value, &value_length) == 0) number = value;
        } else if (child == WEBM_ID_CODEC_ID) {
          if (child_end - child_body >= sizeof(WEBM_CODEC_OPUS) - 1 &&
            memcmp(data + child_body, WEBM_CODEC_OPUS, sizeof(WEBM_CODEC_OPUS) - 1) == 0) is_opus = 1;
        } else if (child == WEBM_ID_CODEC_PRIVATE) {
          *preskip = frequenc_opus_preskip(data + child_body, child_end - child_body);
        }

        inner = child_end;
      }

      if (is_opus) {
        *track_number = number == 0 ? 1 : number;

        return 0;
      }
    }

    pos = end;
  }

  return 0;
}

static int _webm_fill(struct frequenc_webm *webm, size_t needed) {
  while (webm->length < needed) {
    if (webm->capacity < needed) {
      size_t capacity = webm->capacity == 0 ? WEBM_STREAM_MIN_CAPACITY : webm->capacity;
      while (capacity < needed) capacity *= 2;

      webm->buffer = realloc(webm->buffer, capacity);
      if (webm->buffer == NULL) return -1;

      webm->capacity = capacity;
    }

    long got = webm->read(webm->user_data, (char *)webm->buffer + webm->length, webm->capacity - webm->length);
    if (got <= 0) return -1;

    webm->length += (size_t)got;
  }

  return 0;
}

static void _webm_consume(struct frequenc_webm *webm, size_t amount) {
  if (amount >= webm->length) {
    webm->offset += webm->length;
    webm->length = 0;

    return;
  }

  memmove(webm->buffer, webm->buffer + amount, webm->length - amount);
  webm->length -= amount;
  webm->offset += amount;
}

static int _webm_skip(struct frequenc_webm *webm, uint64_t amount) {
  while (amount > 0) {
    if (_webm_fill(webm, 1) != 0) return -1;

    size_t take = amount < (uint64_t)webm->length ? (size_t)amount : webm->length;

    _webm_consume(webm, take);
    amount -= take;
  }

  return 0;
}

/* INFO: reads the element id and size but leaves them buffered, so levels can
           peek at the next child before deciding whether they have ended. */
static int _webm_header(struct frequenc_webm *webm, uint32_t *id, uint64_t *size, size_t *header_length) {
  if (_webm_fill(webm, 2) != 0) return -1;

  size_t id_length = 0;
  if (_webm_read_id(webm->buffer, webm->length, id, &id_length) != 0) return -1;

  size_t want = id_length + 1;
  size_t size_length = 0;

  while (1) {
    if (_webm_fill(webm, want) != 0) return -1;
    if (_webm_read_vint(webm->buffer + id_length, webm->length - id_length, size, &size_length) == 0) break;

    if (want >= id_length + WEBM_SIZE_MAX) return -1;

    want++;
  }

  *header_length = id_length + size_length;

  return 0;
}

static void _webm_advance(struct frequenc_webm *webm, uint64_t amount) {
  struct _webm_level *level = &webm->levels[webm->depth - 1];

  if (level->remaining != WEBM_UNKNOWN_SIZE) level->remaining -= amount;
}

static void _webm_push(struct frequenc_webm *webm, uint32_t id, uint64_t size, size_t header_length) {
  if (webm->depth > 0) _webm_advance(webm, (uint64_t)header_length + (size == WEBM_UNKNOWN_SIZE ? 0 : size));

  if (webm->depth >= WEBM_DEPTH_MAX) return;

  struct _webm_level *level = &webm->levels[webm->depth];
  level->id = id;
  level->remaining = size;

  webm->depth++;
}

/* INFO: an unknown size cluster ends at the first element it cannot hold. */
static int _webm_accepts(uint32_t level, uint32_t child) {
  if (level == WEBM_ID_CLUSTER) {
    return child == WEBM_ID_TIMECODE || child == WEBM_ID_SIMPLE_BLOCK || child == WEBM_ID_BLOCK_GROUP ||
      child == WEBM_ID_POSITION || child == WEBM_ID_PREV_SIZE || child == WEBM_ID_ENCRYPTED_BLOCK ||
      child == WEBM_ID_SILENT_TRACKS;
  }

  return 1;
}

static int _webm_reserve(struct frequenc_webm *webm) {
  /* INFO: the slot index is frames_head + frames_count, not the count alone. */
  while (webm->frames_head + webm->frames_count >= webm->frames_capacity) {
    if (webm->frames_head > 0) {
      memmove(webm->frames, webm->frames + webm->frames_head, webm->frames_count * sizeof(struct frequenc_webm_frame));
      webm->frames_head = 0;

      continue;
    }

    size_t capacity = webm->frames_capacity == 0 ? WEBM_FRAMES_MIN_CAPACITY : webm->frames_capacity * 2;

    webm->frames = realloc(webm->frames, capacity * sizeof(struct frequenc_webm_frame));
    if (webm->frames == NULL) return -1;

    webm->frames_capacity = capacity;
  }

  return 0;
}

static int _webm_emit(struct frequenc_webm *webm, struct _webm_packet *packets, size_t count) {
  size_t i = 0;

  while (i < count) {
    if (packets[i].samples != 0) {
      webm->total_samples += packets[i].samples;

      if (webm->queue_frames == 1) {
        if (_webm_reserve(webm) != 0) return -1;

        struct frequenc_webm_frame *frame = &webm->frames[webm->frames_head + webm->frames_count];

        frame->data = frequenc_safe_malloc(packets[i].length);
        memcpy(frame->data, packets[i].data, packets[i].length);
        frame->length = packets[i].length;
        frame->samples = packets[i].samples;

        webm->frames_count++;
        webm->queued_samples += packets[i].samples;
      }
    }

    i++;
  }

  return 0;
}

static int _webm_block(struct frequenc_webm *webm, unsigned char *data, size_t length) {
  uint64_t track = 0;
  size_t track_length = 0;

  /* INFO: a single broken block is skipped, the rest of the webm is still playable. */
  if (_webm_read_vint(data, length, &track, &track_length) != 0) return 0;
  if (track != webm->opus_track) return 0;

  struct _webm_packet packets[WEBM_SCRATCH_PACKETS];
  size_t count = 0;

  if (_webm_block_frames(data, length, packets, &count, WEBM_SCRATCH_PACKETS) != 0) return 0;

  return _webm_emit(webm, packets, count);
}

/* INFO: buffers one whole element, callers consume it before the next step. */
static int _webm_element(struct frequenc_webm *webm, size_t header_length, uint64_t size) {
  if (size > WEBM_ELEMENT_MAX) return -1;

  return _webm_fill(webm, header_length + (size_t)size);
}

static int _webm_discard(struct frequenc_webm *webm, size_t header_length, uint64_t size) {
  if (size == WEBM_UNKNOWN_SIZE) return -1;

  _webm_consume(webm, header_length);
  if (_webm_skip(webm, size) != 0) return -1;

  _webm_advance(webm, (uint64_t)header_length + size);

  return 0;
}

/* INFO: consumes an element header and enters it, its children are walked by
           the next step. */
static int _webm_descend(struct frequenc_webm *webm, uint32_t id, size_t header_length, uint64_t size) {
  _webm_consume(webm, header_length);
  _webm_push(webm, id, size, header_length);

  return 0;
}

/* INFO: buffers the tracks element and picks the Opus track out of it. */
static int _webm_tracks(struct frequenc_webm *webm, size_t header_length, uint64_t size) {
  if (_webm_element(webm, header_length, size) != 0) return -1;

  _webm_find_opus_track(webm->buffer + header_length, (size_t)size, &webm->opus_track, &webm->preskip);

  _webm_consume(webm, header_length + (size_t)size);
  _webm_advance(webm, (uint64_t)header_length + size);

  return 0;
}

/* INFO: buffers a block element and hands its body to the frame parser. */
static int _webm_block_element(struct frequenc_webm *webm, size_t header_length, uint64_t size) {
  if (_webm_element(webm, header_length, size) != 0) return -1;

  int result = _webm_block(webm, webm->buffer + header_length, (size_t)size);

  _webm_consume(webm, header_length + (size_t)size);
  _webm_advance(webm, (uint64_t)header_length + size);

  return result;
}

static int _webm_step(struct frequenc_webm *webm) {
  uint32_t id = 0;
  uint64_t size = 0;
  size_t header_length = 0;

  while (1) {
    if (webm->depth == 0) {
      if (_webm_header(webm, &id, &size, &header_length) != 0) return 1;

      _webm_consume(webm, header_length);

      /* INFO: the EBML header carries no audio, only the segment is kept. */
      if (id != WEBM_ID_SEGMENT) {
        if (_webm_skip(webm, size) != 0) return -1;

        return 0;
      }

      _webm_push(webm, id, size, header_length);

      return 0;
    }

    struct _webm_level *level = &webm->levels[webm->depth - 1];

    if (level->remaining != WEBM_UNKNOWN_SIZE && level->remaining == 0) {
      webm->depth--;

      continue;
    }

    if (_webm_header(webm, &id, &size, &header_length) != 0) return 1;

    if (level->remaining == WEBM_UNKNOWN_SIZE && _webm_accepts(level->id, id) == 0) {
      webm->depth--;

      continue;
    }

    if (level->id == WEBM_ID_SEGMENT) {
      if (id == WEBM_ID_TRACKS) return _webm_tracks(webm, header_length, size);
      if (id == WEBM_ID_CLUSTER) return _webm_descend(webm, id, header_length, size);
    } else if (level->id == WEBM_ID_CLUSTER) {
      if (id == WEBM_ID_BLOCK_GROUP) return _webm_descend(webm, id, header_length, size);
      if (id == WEBM_ID_SIMPLE_BLOCK) return _webm_block_element(webm, header_length, size);
    } else if (level->id == WEBM_ID_BLOCK_GROUP && id == WEBM_ID_BLOCK) {
      return _webm_block_element(webm, header_length, size);
    }

    /* INFO: timestamps, cues, tags and chapters carry no audio. */
    if (_webm_discard(webm, header_length, size) != 0) return -1;

    return 0;
  }
}

struct frequenc_webm *frequenc_webm_create(void *user_data, long (*read)(void *user_data, char *dest, size_t count)) {
  struct frequenc_webm *webm = frequenc_safe_malloc(sizeof(struct frequenc_webm));

  memset(webm, 0, sizeof(struct frequenc_webm));
  webm->user_data = user_data;
  webm->read = read;
  webm->opus_track = 1;

  return webm;
}

void frequenc_webm_destroy(struct frequenc_webm *webm) {
  while (webm->frames_count > 0) {
    frequenc_unsafe_free(webm->frames[webm->frames_head].data);

    webm->frames_head++;
    webm->frames_count--;
  }

  frequenc_unsafe_free(webm->frames);
  frequenc_unsafe_free(webm->buffer);
  frequenc_unsafe_free(webm);
}

void frequenc_webm_set_queue(struct frequenc_webm *webm, int queue_frames) {
  webm->queue_frames = queue_frames;
}

int frequenc_webm_pump(struct frequenc_webm *webm, unsigned long long target) {
  while (webm->exhausted == 0 && (target == 0 || webm->queued_samples < target)) {
    int result = _webm_step(webm);

    if (result == 1) {
      webm->exhausted = 1;

      break;
    }

    if (result == -1) return -1;
  }

  return webm->exhausted == 1 ? 1 : 0;
}

int frequenc_webm_pop(struct frequenc_webm *webm, struct frequenc_webm_frame *frame) {
  if (webm->frames_count == 0) return 0;

  *frame = webm->frames[webm->frames_head];

  webm->frames_head++;
  webm->frames_count--;
  webm->queued_samples -= frame->samples;

  return 1;
}

unsigned long long frequenc_webm_position(struct frequenc_webm *webm) {
  return webm->offset + webm->length;
}

unsigned long long frequenc_webm_total(struct frequenc_webm *webm) {
  return webm->total_samples;
}

unsigned long long frequenc_webm_queued(struct frequenc_webm *webm) {
  return webm->queued_samples;
}

unsigned int frequenc_webm_preskip(struct frequenc_webm *webm) {
  return webm->preskip;
}

int frequenc_webm_exhausted(struct frequenc_webm *webm) {
  return webm->exhausted;
}
