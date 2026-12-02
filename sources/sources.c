#include <string.h>

#include "pjsonb.h"

#include "utils.h"
#include "track.h"
#include "youtube.h"
#include "playback.h"

#include "sources.h"

static int _frequenc_local_search(struct tstr_string *result, char *query) {
  char *path = query + sizeof("file://") - 1;
  char *slash = strrchr(path, '/');
  char *title = slash != NULL ? slash + 1 : path;

  if (title[0] == '\0') return -1;

  unsigned long long length_ms = 0;
  if (frequenc_playback_probe(path, &length_ms) != 0) {
    result->string = "{"
                       "\"loadType\":\"error\","
                       "\"data\":\"File not found or not a playable Opus/WebM file.\""
                     "}";
    result->length = strlen(result->string);
    result->allocated = false;

    return 0;
  }

  struct frequenc_track_info track_info = {
    .title = (struct tstr_string) {
      .string = title,
      .length = strlen(title),
      .allocated = false
    },
    .author = (struct tstr_string) {
      .string = "Local",
      .length = sizeof("Local") - 1,
      .allocated = false
    },
    .length = (size_t)length_ms,
    .identifier = (struct tstr_string) {
      .string = query,
      .length = strlen(query),
      .allocated = false
    },
    .is_stream = false,
    .uri = (struct tstr_string) {
      .string = query,
      .length = strlen(query),
      .allocated = false
    },
    .artwork_url = (struct tstr_string) {
      .string = NULL,
      .length = 0,
      .allocated = false
    },
    .isrc = (struct tstr_string) {
      .string = NULL,
      .length = 0,
      .allocated = false
    },
    .source_name = (struct tstr_string) {
      .string = "local",
      .length = sizeof("local") - 1,
      .allocated = false
    },
  };

  struct tstr_string encoded_track = { 0 };
  frequenc_encode_track(&track_info, &encoded_track);

  struct pjsonb track_json;
  pjsonb_init(&track_json, PJSONB_OBJECT);

  pjsonb_set_string(&track_json, "loadType", "track", sizeof("track") - 1);
  pjsonb_enter_object(&track_json, "data");

  frequenc_track_info_to_json(&track_info, &encoded_track, &track_json, true);

  pjsonb_leave_object(&track_json);

  pjsonb_end(&track_json);
  tstr_free(&encoded_track);

  result->string = track_json.string;
  result->length = (size_t)track_json.position;
  result->allocated = true;

  return 0;
}

int frequenc_search(struct tstr_string *result, char *query) {
  if (strncmp(query, "ytsearch:", sizeof("ytsearch:") - 1) == 0) {
    frequenc_youtube_search(result, query + (sizeof("ytsearch:") - 1), 0);

    return 0;
  }

  if (strncmp(query, "file://", sizeof("file://") - 1) == 0) {
    return _frequenc_local_search(result, query);
  }

  return -1;
}

int frequenc_get_stream(struct frequenc_audio_stream *stream, struct frequenc_track_info track_info) {
  if (track_info.source_name.length == 0) return -1;

  if (strncmp(track_info.source_name.string, "YouTube", track_info.source_name.length) == 0) {
    /* INFO: VISIONOS gives plain googlevideo URLs that download fully. */
    return frequenc_youtube_get_stream(stream, track_info);
  }

  if (strncmp(track_info.source_name.string, "local", track_info.source_name.length) == 0) {
    stream->url.string = frequenc_safe_malloc(track_info.identifier.length + 1);
    frequenc_fast_copy(track_info.identifier.string, stream->url.string, track_info.identifier.length);
    stream->url.length = track_info.identifier.length;
    stream->url.allocated = true;
    stream->type = FREQUENC_AUDIO_STREAM_TYPE_WEBM_OPUS;

    return 0;
  }

  return -1;
}
