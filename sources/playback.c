#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include "cthreads.h"

#include "utils.h"
#include "httpclient.h"
#include "webm.h"

#include "playback.h"

#define PLAYBACK_QUEUE_TARGET (48000 * 3)
#define PLAYBACK_RESUME_ATTEMPTS 5

struct frequenc_playback {
  struct cthreads_thread thread;
  struct cthreads_mutex mutex;
  int stopped;
  int finished;

  char *url;
  char *guild_id;
  char *track_encoded;
  int ssrc;
  unsigned short start_seq;
  unsigned int start_timestamp;
  struct frequenc_playback_callbacks callbacks;

  /* INFO: a dropped transfer reopens the transport in place, so the demuxer
             keeps its buffer and offset and the byte stream stays continuous. */
  void *stream_handle;
  int stream_http;
  int resumes;
};

static long _playback_read(void *user_data, char *dest, size_t count) {
  struct frequenc_playback *playback = user_data;

  if (playback->stream_http == 1) return httpclient_read((struct httpclient_response *)playback->stream_handle, dest, count);

  return (long)fread(dest, 1, count, (FILE *)playback->stream_handle);
}

static long _playback_file_read(void *handle, char *dest, size_t count) {
  return (long)fread(dest, 1, count, (FILE *)handle);
}

static void _playback_http_close(struct httpclient_response *response) {
  httpclient_shutdown(response);
  httpclient_free(response);
  frequenc_unsafe_free(response);
}

static void _playback_close(struct frequenc_playback *playback) {
  if (playback->stream_handle == NULL) return;

  if (playback->stream_http == 1) _playback_http_close(playback->stream_handle);
  else fclose((FILE *)playback->stream_handle);

  playback->stream_handle = NULL;
}

static int _playback_parse_http_url(char *url, size_t url_len, char **out_host, unsigned short *out_port, int *out_secure, char **out_path) {
  char *host_start = url;
  int secure = 1;
  unsigned short port = 443;

  if (url_len > 8 && strncmp(url, "https://", 8) == 0) host_start = url + 8;
  else if (url_len > 7 && strncmp(url, "http://", 7) == 0) {
    host_start = url + 7;
    secure = 0;
    port = 80;
  }

  char *slash = strchr(host_start, '/');
  if (slash == NULL) return -1;

  char *colon = strchr(host_start, ':');
  if (colon != NULL && colon > slash) colon = NULL;

  size_t host_len = (size_t)(colon != NULL ? colon - host_start : slash - host_start);
  char *host = frequenc_safe_malloc(host_len + 1);
  frequenc_fast_copy(host_start, host, host_len);

  if (colon != NULL) {
    char port_str[6];
    size_t port_len = (size_t)(slash - colon - 1);
    if (port_len >= sizeof(port_str)) {
      frequenc_unsafe_free(host);

      return -1;
    }
    frequenc_fast_copy(colon + 1, port_str, port_len);

    port = (unsigned short)atoi(port_str);
  }

  char *path = frequenc_safe_malloc(url_len);
  frequenc_fast_copy(slash, path, (size_t)(url_len - (size_t)(slash - url)));

  *out_host = host;
  *out_port = port;
  *out_secure = secure;
  *out_path = path;

  return 0;
}

static struct httpclient_response *_playback_http_connect(char *host, unsigned short port, int secure, char *path, char *range) {
  struct httpparser_header dl_headers[2];
  frequenc_fast_copy("User-Agent", dl_headers[0].key, sizeof("User-Agent") - 1);
  frequenc_fast_copy("FrequenC/1.0", dl_headers[0].value, sizeof("FrequenC/1.0") - 1);
  frequenc_fast_copy("Range", dl_headers[1].key, sizeof("Range") - 1);
  frequenc_fast_copy(range, dl_headers[1].value, strlen(range));

  struct httpclient_request_params request = {
    .host = host,
    .port = port,
    .secure = secure,
    .method = "GET",
    .path = path,
    .headers_length = 2,
    .headers = dl_headers,
    .body = NULL
  };

  struct httpclient_response *response = frequenc_safe_malloc(sizeof(struct httpclient_response));

  if (httpclient_open(&request, response) != 0) {
    frequenc_unsafe_free(response);

    return NULL;
  }

  return response;
}

static int _playback_open(struct frequenc_playback *playback, char *url, size_t url_len, char *range) {
  if (url_len > sizeof("file://") - 1 && strncmp(url, "file://", sizeof("file://") - 1) == 0) {
    FILE *file = fopen(url + sizeof("file://") - 1, "rb");
    if (file == NULL) return -1;

    playback->stream_handle = file;
    playback->stream_http = 0;

    return 0;
  }

  char *host = NULL;
  unsigned short port = 0;
  int secure = 1;
  char *path = NULL;
  if (_playback_parse_http_url(url, url_len, &host, &port, &secure, &path) != 0) return -1;

  /* INFO: a resume must land on a partial body, a full body would rewind the parser. */
  int resuming = playback->resumes > 0;

  int attempt = 0;
  while (attempt <= 3) {
    struct httpclient_response *http = _playback_http_connect(host, port, secure, path, range);

    if (http == NULL) {
      frequenc_unsafe_free(host);
      frequenc_unsafe_free(path);

      return -1;
    }

    int status = http->status;
    if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
      frequenc_unsafe_free(host);
      frequenc_unsafe_free(path);

      if (status != 200 && status != 206) {
        printf("[playback]: Download failed with status %d.\n", status);
        _playback_http_close(http);

        return -1;
      }

      if (resuming == 1 && status != 206) {
        printf("[playback]: Resume was ignored by the server.\n");
        _playback_http_close(http);

        return -1;
      }

      playback->stream_handle = http;
      playback->stream_http = 1;

      return 0;
    }

    /* INFO: a redirect without a location is a dead end, bail instead of retrying. */
    char *location = NULL;
    int i = 0;
    while (i < http->headers_length) {
      if (strcmp(http->headers[i].key, "location") == 0) {
        location = frequenc_safe_malloc(strlen(http->headers[i].value) + 1);
        frequenc_fast_copy(http->headers[i].value, location, strlen(http->headers[i].value));

        break;
      }
      i++;
    }

    _playback_http_close(http);

    if (location == NULL) {
      printf("[playback]: Redirect has no location.\n");
      frequenc_unsafe_free(host);
      frequenc_unsafe_free(path);

      return -1;
    }

    size_t location_length = strlen(location);
    int is_absolute = (location_length > 8 && strncmp(location, "https://", 8) == 0) ||
      (location_length > 7 && strncmp(location, "http://", 7) == 0);

    char *old_path = path;

    if (is_absolute != 0) {
      frequenc_unsafe_free(host);
      if (_playback_parse_http_url(location, location_length, &host, &port, &secure, &path) != 0) {
        frequenc_unsafe_free(location);
        frequenc_unsafe_free(old_path);

        return -1;
      }
    } else {
      /* INFO: relative Locations reuse the last authority, keeping the host,
                 port and scheme untouched. */
      path = frequenc_safe_malloc(location_length + 1);
      frequenc_fast_copy(location, path, location_length);
    }

    frequenc_unsafe_free(old_path);
    frequenc_unsafe_free(location);
    attempt++;
  }

  printf("[playback]: Too many redirects.\n");

  return -1;
}

static int _playback_pump(struct frequenc_playback *playback, struct frequenc_webm *webm, unsigned long long target) {
  int result = frequenc_webm_pump(webm, target);

  /* INFO: googlevideo drops long transfers, the resource is immutable so
             reopening at the offset read so far continues the same byte stream. */
  while (result == -1 && playback->resumes < PLAYBACK_RESUME_ATTEMPTS) {
    char range[32];
    snprintf(range, sizeof(range), "bytes=%llu-", frequenc_webm_position(webm));

    playback->resumes++;
    _playback_close(playback);

    if (_playback_open(playback, playback->url, strlen(playback->url), range) != 0) break;

    printf("[playback]: Resuming audio stream at byte %llu.\n", frequenc_webm_position(webm));

    result = frequenc_webm_pump(webm, target);
  }

  if (result != -1) {
    playback->resumes = 0;

    return result;
  }

  printf("[playback]: Malformed or truncated audio stream.\n");

  return -1;
}

int frequenc_playback_probe(char *path, unsigned long long *length_ms) {
  FILE *file = fopen(path, "rb");
  if (file == NULL) return -1;

  struct frequenc_webm *webm = frequenc_webm_create(file, _playback_file_read);

  frequenc_webm_pump(webm, 0);

  unsigned long long total = frequenc_webm_total(webm);

  frequenc_webm_destroy(webm);
  fclose(file);

  if (total == 0) return -1;

  *length_ms = total * 1000ULL / 48000ULL;

  return 0;
}

static void _playback_send_event(struct frequenc_playback *playback, char *type, char *extra) {
  char json[4096];
  int length = snprintf(json, sizeof(json),
    "{\"op\":\"event\",\"type\":\"%s\",\"guildId\":\"%s\",\"track\":{\"encoded\":\"%s\"}%s%s}",
    type, playback->guild_id, playback->track_encoded, extra != NULL ? "," : "", extra != NULL ? extra : "");

  playback->callbacks.send_event(playback->callbacks.user_data, json, (size_t)length);
}

static void _playback_send_speaking(struct frequenc_playback *playback, int speaking) {
  char json[128];
  int length = snprintf(json, sizeof(json),
    "{\"op\":5,\"d\":{\"speaking\":%d,\"delay\":0,\"ssrc\":%d}}", speaking, playback->ssrc);

  playback->callbacks.send_ws(playback->callbacks.user_data, json, (size_t)length);
}

static int _playback_stopped(struct frequenc_playback *playback) {
  int stopped = 0;

  cthreads_mutex_lock(&playback->mutex);
  stopped = playback->stopped;
  cthreads_mutex_unlock(&playback->mutex);

  return stopped;
}

static void *_playback_thread(void *data) {
  struct frequenc_playback *playback = data;
  struct frequenc_webm *webm = NULL;
  int failed = 0;

  printf("[playback]: Opening audio stream.\n");

  if (_playback_open(playback, playback->url, strlen(playback->url), "bytes=0-") != 0) {
    printf("[playback]: Failed to open the audio stream.\n");

    _playback_send_event(playback, "TrackEndEvent", "\"reason\":\"loadFailed\"");

    goto cleanup;
  }

  webm = frequenc_webm_create(playback, _playback_read);
  frequenc_webm_set_queue(webm, 1);

  if (_playback_pump(playback, webm, PLAYBACK_QUEUE_TARGET) == -1) failed = 1;

  if (frequenc_webm_total(webm) == 0) {
    printf("[playback]: Stream holds no opus frames.\n");

    _playback_send_event(playback, "TrackEndEvent", "\"reason\":\"loadFailed\"");

    goto cleanup;
  }

  printf("[playback]: Streaming audio (preskip %u).\n", frequenc_webm_preskip(webm));

  _playback_send_event(playback, "TrackStartEvent", NULL);
  _playback_send_speaking(playback, 1);

  unsigned short seq = playback->start_seq;
  unsigned int timestamp = playback->start_timestamp;
  unsigned long long played = 0;
  struct timespec now;
  unsigned long long deadline = 0;
  unsigned long frame_index = 0;

  clock_gettime(CLOCK_MONOTONIC, &now);
  deadline = (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;

  while (1) {
    if (_playback_stopped(playback)) break;

    /* INFO: keep a few seconds downloaded ahead, the queue caps the memory used. */
    if (failed == 0 && frequenc_webm_queued(webm) < PLAYBACK_QUEUE_TARGET / 3) {
      if (_playback_pump(playback, webm, PLAYBACK_QUEUE_TARGET) == -1) failed = 1;
    }

    struct frequenc_webm_frame frame;

    if (frequenc_webm_pop(webm, &frame) == 0) {
      if (frequenc_webm_exhausted(webm) == 1 || failed == 1) break;

      continue;
    }

    unsigned char header[12];

    header[0] = 0x80;
    header[1] = 0x78;
    header[2] = (unsigned char)(seq >> 8);
    header[3] = (unsigned char)(seq & 0xFF);
    header[4] = (unsigned char)(timestamp >> 24);
    header[5] = (unsigned char)((timestamp >> 16) & 0xFF);
    header[6] = (unsigned char)((timestamp >> 8) & 0xFF);
    header[7] = (unsigned char)(timestamp & 0xFF);
    header[8] = (unsigned char)(playback->ssrc >> 24);
    header[9] = (unsigned char)((playback->ssrc >> 16) & 0xFF);
    header[10] = (unsigned char)((playback->ssrc >> 8) & 0xFF);
    header[11] = (unsigned char)(playback->ssrc & 0xFF);

    playback->callbacks.send_rtp(playback->callbacks.user_data, (char *)header, (char *)frame.data, frame.length);
    frequenc_unsafe_free(frame.data);

    seq++;
    timestamp += frame.samples;
    played += frame.samples;

    deadline += (unsigned long long)frame.samples * 1000000000ULL / 48000ULL;

    clock_gettime(CLOCK_MONOTONIC, &now);
    unsigned long long current = (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;

    if (deadline > current) {
      unsigned long long wait = deadline - current;
      struct timespec ts = {
        .tv_sec = (time_t)(wait / 1000000000ULL),
        .tv_nsec = (long)(wait % 1000000000ULL)
      };

      nanosleep(&ts, NULL);
    } else if (current - deadline > 500000000ULL) {
      deadline = current;
    }

    if (frame_index % 500 == 0) printf("[playback]: Playing, frame %lu (%llu ms).\n", frame_index, played * 1000ULL / 48000ULL);

    if (frame_index % 100 == 0) {
      char json[256];
      unsigned long long position = played * 1000ULL / 48000ULL;
      int length = snprintf(json, sizeof(json),
        "{\"op\":\"playerUpdate\",\"guildId\":\"%s\",\"state\":{\"time\":%llu,\"position\":%llu,\"connected\":true,\"ping\":-1}}",
        playback->guild_id, position, position);

      playback->callbacks.send_event(playback->callbacks.user_data, json, (size_t)length);
    }

    frame_index++;
  }

  /* INFO: five silence frames so receivers don't interpolate into the next stream. */
  unsigned char silence[3] = { 0xF8, 0xFF, 0xFE };
  unsigned char header[12];
  int s = 0;
  header[0] = 0x80;
  header[1] = 0x78;
  header[8] = (unsigned char)(playback->ssrc >> 24);
  header[9] = (unsigned char)((playback->ssrc >> 16) & 0xFF);
  header[10] = (unsigned char)((playback->ssrc >> 8) & 0xFF);
  header[11] = (unsigned char)(playback->ssrc & 0xFF);
  while (s < 5) {
    header[2] = (unsigned char)(seq >> 8);
    header[3] = (unsigned char)(seq & 0xFF);
    header[4] = (unsigned char)(timestamp >> 24);
    header[5] = (unsigned char)((timestamp >> 16) & 0xFF);
    header[6] = (unsigned char)((timestamp >> 8) & 0xFF);
    header[7] = (unsigned char)(timestamp & 0xFF);
    playback->callbacks.send_rtp(playback->callbacks.user_data, (char *)header, (char *)silence, sizeof(silence));
    seq++;
    timestamp += 960;
    s++;
  }

  _playback_send_speaking(playback, 0);

  if (_playback_stopped(playback)) {
    printf("[playback]: Stopped.\n");

    _playback_send_event(playback, "TrackEndEvent", "\"reason\":\"stopped\"");
  } else {
    if (failed == 1) printf("[playback]: Stream ended early.\n");
    else printf("[playback]: Finished.\n");

    _playback_send_event(playback, "TrackEndEvent", "\"reason\":\"finished\"");
  }

  cleanup:
  if (webm != NULL) frequenc_webm_destroy(webm);

  _playback_close(playback);

  /* INFO: the struct outlives the thread, the owner frees it in frequenc_playback_destroy. */
  cthreads_mutex_lock(&playback->mutex);
  playback->finished = 1;
  cthreads_mutex_unlock(&playback->mutex);

  return NULL;
}

struct frequenc_playback *frequenc_playback_start(char *url, size_t url_len, char *guild_id, char *track_encoded,
  int ssrc, unsigned short start_seq, unsigned int start_timestamp, struct frequenc_playback_callbacks *callbacks) {
  struct frequenc_playback *playback = frequenc_safe_malloc(sizeof(struct frequenc_playback));

  playback->stopped = 0;
  playback->finished = 0;

  playback->stream_handle = NULL;
  playback->stream_http = 0;
  playback->resumes = 0;

  playback->url = frequenc_safe_malloc(url_len + 1);
  frequenc_fast_copy(url, playback->url, url_len);

  playback->guild_id = frequenc_strdup(guild_id, 0);
  playback->track_encoded = frequenc_strdup(track_encoded, 0);

  playback->ssrc = ssrc;
  playback->start_seq = start_seq;
  playback->start_timestamp = start_timestamp;

  playback->callbacks = *callbacks;

  cthreads_mutex_init(&playback->mutex, NULL);

  struct cthreads_args args;
  cthreads_thread_create(&playback->thread, NULL, _playback_thread, playback, &args);
  cthreads_thread_detach(playback->thread);

  return playback;
}

void frequenc_playback_stop(struct frequenc_playback *playback) {
  if (playback == NULL) return;

  cthreads_mutex_lock(&playback->mutex);
  playback->stopped = 1;
  cthreads_mutex_unlock(&playback->mutex);
}

void frequenc_playback_destroy(struct frequenc_playback *playback) {
  int waits = 0;
  int finished = 0;
  if (playback == NULL) return;

  cthreads_mutex_lock(&playback->mutex);
  playback->stopped = 1;
  cthreads_mutex_unlock(&playback->mutex);

  while (waits < 5000) {
    cthreads_mutex_lock(&playback->mutex);
    finished = playback->finished;
    cthreads_mutex_unlock(&playback->mutex);
    if (finished == 1) break;
    frequenc_sleep(1);
    waits++;
  }
  if (finished == 0) {
    /* INFO: freeing state a live thread still reads corrupts the heap, so a
               stream that refuses to stop is leaked instead of being freed. */
    printf("[playback]: Thread did not exit in time.\n");

    return;
  }

  frequenc_unsafe_free(playback->url);
  frequenc_unsafe_free(playback->guild_id);
  frequenc_unsafe_free(playback->track_encoded);
  cthreads_mutex_destroy(&playback->mutex);
  frequenc_unsafe_free(playback);
}
