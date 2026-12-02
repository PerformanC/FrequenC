#include <stdio.h>
#include <string.h>

#include "libtstr.h"
#include "pjsonb.h"

#include "utils.h"
#include "httpclient.h"
#include "sources.h"

#include "youtube.h"

#define _frequenc_youtube_get_client_name(type) (type == 0 ? "ANDROID" : "ANDROID_MUSIC")
#define _frequenc_youtube_get_client_version(type) (type == 0 ? "20.01.35" : "8.47.54")

/* TODO: Replace for a macro for using stack allocated chars */
/* INFO: lengthText comes as SS, M:SS or H:MM:SS, atoi in each segment stops
           at the next colon so no explicit split or heap time parses are needed. */
static size_t _youtube_length_to_ms(char *length_str) {
  int amount = tstr_find_amount(length_str, ":");
  size_t ms = 0;
  char *segment = length_str;
  int i = 0;

  while (i <= amount) {
    size_t multiplier = 1000;
    int j = amount - i;
    while (j > 0) {
      multiplier *= 60;
      j--;
    }

    ms += (size_t)atoi(segment) * multiplier;

    i++;
    if (i <= amount) segment = strchr(segment, ':') + 1;
  }

  return ms;
}

void frequenc_youtube_search(struct tstr_string *result, char *query, int type) {
  /* todo: add YouTube music support based on NodeLink */
  (void)type;

  struct pjsonb body_json;
  pjsonb_init(&body_json, PJSONB_OBJECT);

  pjsonb_enter_object(&body_json, "context");
  pjsonb_enter_object(&body_json, "client");
  pjsonb_set_string(&body_json, "userAgent", "com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity", sizeof("com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity") - 1);
  pjsonb_set_string(&body_json, "clientName", "ANDROID", sizeof("ANDROID") - 1);
  pjsonb_set_string(&body_json, "clientVersion", "20.01.35", sizeof("20.01.35") - 1);
  pjsonb_set_string(&body_json, "deviceMake", "Google", sizeof("Google") - 1);
  pjsonb_set_string(&body_json, "deviceModel", "Pixel 6", sizeof("Pixel 6") - 1);
  pjsonb_set_string(&body_json, "osName", "Android", sizeof("Android") - 1);
  pjsonb_set_string(&body_json, "osVersion", "14", sizeof("14") - 1);
  pjsonb_set_int(&body_json, "androidSdkVersion", 34);
  pjsonb_set_string(&body_json, "hl", "en", sizeof("en") - 1);
  pjsonb_set_string(&body_json, "gl", "US", sizeof("US") - 1);
  pjsonb_leave_object(&body_json);

  pjsonb_enter_object(&body_json, "user");
  pjsonb_set_bool(&body_json, "lockedSafetyMode", false);
  pjsonb_leave_object(&body_json);

  pjsonb_enter_object(&body_json, "request");
  pjsonb_set_bool(&body_json, "useSsl", true);
  pjsonb_leave_object(&body_json);

  pjsonb_leave_object(&body_json);

  pjsonb_set_string(&body_json, "query", query, strlen(query));
  pjsonb_set_string(&body_json, "params", "oAIBEgIQAQ==", sizeof("oAIBEgIQAQ==") - 1);

  pjsonb_end(&body_json);

  struct httpclient_request_params request = {
    .host = "youtubei.googleapis.com",
    .port = 443,
    .secure = true,
    .method = "POST",
    .path = "/youtubei/v1/search?prettyPrint=false",
    .headers_length = 5,
    .headers = (struct httpparser_header[]) {
      {
        .key = "User-Agent",
        .value = "com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity"
      },
      {
        .key = "Content-Type",
        .value = "application/json"
      },
      {
        .key = "X-YouTube-Client-Name",
        .value = "3"
      },
      {
        .key = "X-YouTube-Client-Version",
        .value = "20.01.35"
      },
      {
        .key = "X-Goog-Api-Format-Version",
        .value = "2"
      }
    },
    .body = &(struct tstr_string) {
      .string = body_json.string,
      .length = (size_t)body_json.position,
      .allocated = true
    }
  };

  struct httpclient_response response;
  if (httpclient_request(&request, &response) == -1) {
    /* Should be printed by httpclient
       printf("[youtube]: Failed to make request.\n"); */

    pjsonb_free(&body_json);

    result->string = "{"
                       "\"loadType\":\"error\","
                       "\"data\":\"Failed to connect to YouTube.\""
                     "}";
    result->length = 59;
    result->allocated = false;

    return;
  }

  httpclient_shutdown(&response);
  pjsonb_free(&body_json);

  jsmn_parser parser;
  jsmntok_t *tokens = NULL;
  unsigned num_tokens = 0;

  jsmn_init(&parser);
  int r = jsmn_parse_auto(&parser, response.body, response.body_length, &tokens, &num_tokens);
  if (r <= 0) {
    frequenc_unsafe_free(tokens);
    httpclient_free(&response);

    printf("[youtube]: Failed to parse JSON: %d\n", r);

    result->string = "{"
                       "\"loadType\":\"error\","
                       "\"data\":\"Failed to parse the JSON.\""
                       "}";
    result->length = 55;
    result->allocated = false;

    return;
  }

  jsmnf_loader loader;
  jsmnf_pair *pairs = NULL;
  unsigned num_pairs = 0;

  jsmnf_init(&loader);
  r = jsmnf_load_auto(&loader, response.body, tokens, num_tokens, &pairs, &num_pairs);
  if (r <= 0) {
    frequenc_unsafe_free(pairs);
    frequenc_unsafe_free(tokens);
    httpclient_free(&response);

    printf("[youtube]: Error while loading tokens: %d\n", r);

    result->string = "{"
                       "\"loadType\":\"error\","
                       "\"data\":\"Failed to load the JSON tokens.\""
                     "}";
    result->length = 61;
    result->allocated = false;

    return;
  }

  char *path[20] = { "error", "message" };
  jsmnf_pair *error = jsmnf_find_path(pairs, response.body, path, 1);

  if (error != NULL) {
    frequenc_unsafe_free(pairs);
    frequenc_unsafe_free(tokens);
    httpclient_free(&response);

    printf("[youtube]: Error: %.*s\n", (int)error->v.len, response.body + error->v.pos);

    char *error_json = malloc(((30 + error->v.len) + 1) * sizeof(char));
    int error_json_length = snprintf(error_json, ((30 + error->v.len) + 1) * sizeof(char),
      "{"
        "\"loadType\":\"error\","
        "\"data\":\"%.*s\""
      "}", (int)error->v.len, response.body + error->v.pos);

    result->string = error_json;
    result->length = (size_t)error_json_length;
    result->allocated = true;

    return;
  }

  path[0] = "contents";
  path[1] = "sectionListRenderer";
  path[2] = "contents";

  jsmnf_pair *contents = jsmnf_find_path(pairs, response.body, path, 3);

  struct pjsonb track_json;
  pjsonb_init(&track_json, PJSONB_OBJECT);

  pjsonb_set_string(&track_json, "loadType", "search", sizeof("search") - 1);

  pjsonb_enter_array(&track_json, "data");

  int loaded = 0;

  /* INFO: walk every section like NodeLink, the results are not always in the
             last one and items can be either renderer type. */
  int s = 0;
  while (contents != NULL && s < contents->size) {
    char i_str[11 + 1];
    snprintf(i_str, sizeof(i_str), "%d", s);

    path[3] = i_str;
    path[4] = "itemSectionRenderer";
    path[5] = "contents";

    jsmnf_pair *videos = jsmnf_find_path(pairs, response.body, path, 6);

    if (videos == NULL) {
      s++;

      continue;
    }

    int i = 0;
    while (i < videos->size) {
      char i2_str[11 + 1];
      snprintf(i2_str, sizeof(i2_str), "%d", i);

      path[6] = i2_str;

      path[7] = "compactVideoRenderer";
      jsmnf_pair *video = jsmnf_find_path(pairs, response.body, path, 8);

      if (video != NULL) {
        path[8] = "videoId";
        jsmnf_pair *identifier = jsmnf_find_path(pairs, response.body, path, 9);

        path[8] = "longBylineText";
        path[9] = "runs";
        path[10] = "0";
        path[11] = "text";
        jsmnf_pair *author = jsmnf_find_path(pairs, response.body, path, 12);

        path[8] = "lengthText";
        path[9] = "runs";
        path[10] = "0";
        path[11] = "text";
        jsmnf_pair *length = jsmnf_find_path(pairs, response.body, path, 12);

        path[8] = "title";
        path[9] = "runs";
        path[10] = "0";
        path[11] = "text";
        jsmnf_pair *title = jsmnf_find_path(pairs, response.body, path, 12);

        path[8] = "thumbnail";
        path[9] = "thumbnails";
        jsmnf_pair *thumbnails = jsmnf_find_path(pairs, response.body, path, 10);

        char i3_str[11 + 1];
        snprintf(i3_str, sizeof(i3_str), "%d", thumbnails->size - 1);

        path[10] = i3_str;
        path[11] = "url";
        jsmnf_pair *artwork_url = jsmnf_find_path(pairs, response.body, path, 12);

        char *identifier_str = frequenc_safe_malloc((identifier->v.len + 1) * sizeof(char));
        frequenc_fast_copy(response.body + identifier->v.pos, identifier_str, identifier->v.len);

        char *author_str = frequenc_safe_malloc((author->v.len + 1) * sizeof(char));
        frequenc_fast_copy(response.body + author->v.pos, author_str, author->v.len);

        char *length_str = frequenc_safe_malloc((length->v.len + 1) * sizeof(char));
        frequenc_fast_copy(response.body + length->v.pos, length_str, length->v.len);

        size_t length_int = 0;
        if (length != NULL) length_int = _youtube_length_to_ms(length_str);

        frequenc_unsafe_free(length_str);

        char *title_str = frequenc_safe_malloc((title->v.len + 1) * sizeof(char));
        frequenc_fast_copy(response.body + title->v.pos, title_str, title->v.len);

        char *uri_str = frequenc_safe_malloc(((sizeof("https://www.youtube.com/watch?v=") - 1) + identifier->v.len + 1) * sizeof(char));
        size_t uri_len = (size_t)snprintf(uri_str, ((sizeof("https://www.youtube.com/watch?v=") - 1) + identifier->v.len + 1) * sizeof(char), "https://www.youtube.com/watch?v=%s", identifier_str);

        char *artwork_url_str = frequenc_safe_malloc((artwork_url->v.len + 1) * sizeof(char));
        frequenc_fast_copy(response.body + artwork_url->v.pos, artwork_url_str, artwork_url->v.len);

        struct frequenc_track_info track_info = {
          .title = (struct tstr_string) {
            .string = title_str,
            .length = title->v.len,
            .allocated = true
          },
          .author = (struct tstr_string) {
            .string = author_str,
            .length = author->v.len,
            .allocated = true
          },
          .length = length_int,
          .identifier = (struct tstr_string) {
            .string = identifier_str,
            .length = identifier->v.len,
            .allocated = true
          },
          .is_stream = !length_int,
          .uri = (struct tstr_string) {
            .string = uri_str,
            .length = uri_len,
            .allocated = true
          },
          .artwork_url = (struct tstr_string) {
            .string = artwork_url_str,
            .length = artwork_url->v.len,
            .allocated = true
          },
          .isrc = (struct tstr_string) {
            .string = NULL,
            .length = 0,
            .allocated = false
          },
          .source_name = (struct tstr_string) {
            .string = "YouTube",
            .length = sizeof("YouTube") - 1,
            .allocated = false
          },
        };

        struct tstr_string encoded_track = { 0 };
        frequenc_encode_track(&track_info, &encoded_track);

        frequenc_track_info_to_json(&track_info, &encoded_track, &track_json, false);

        frequenc_free_track_info(&track_info);
        tstr_free(&encoded_track);
        loaded++;
      }

      i++;
    }

    s++;
  }

  if (loaded == 0) {
    pjsonb_free(&track_json);
    frequenc_unsafe_free(response.body);
    frequenc_unsafe_free(pairs);
    frequenc_unsafe_free(tokens);
    httpclient_free(&response);

    result->string = "{"
                       "\"loadType\":\"empty\""
                     "}";
    result->length = 20;
    result->allocated = false;

    return;
  }

  pjsonb_leave_array(&track_json);

  pjsonb_end(&track_json);

  frequenc_unsafe_free(pairs);
  frequenc_unsafe_free(tokens);
  httpclient_free(&response);

  result->string = track_json.string;
  result->length = (size_t)track_json.position;
  result->allocated = true;

  return;
}

static int _youtube_fetch_visitor_data(char *out, size_t out_size) {
  /* INFO: The homepage only serves visitorData to a browser UA; Android gets a 302. */
  struct httpclient_request_params request = {
    .host = "www.youtube.com",
    .port = 443,
    .secure = true,
    .method = "GET",
    .path = "/",
    .headers_length = 1,
    .headers = (struct httpparser_header[]) {
      {
        .key = "User-Agent",
        .value = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15"
      }
    },
    .body = NULL
  };

  struct httpclient_response response;
  if (httpclient_request(&request, &response) == -1) return -1;
  httpclient_shutdown(&response);

  if (response.status != 200) {
    httpclient_free(&response);

    return -1;
  }

  char *found = strstr(response.body, "\"visitorData\":\"");
  if (found == NULL) {
    httpclient_free(&response);

    return -1;
  }

  char *value_start = found + sizeof("\"visitorData\":\"") - 1;
  char *value_end = strchr(value_start, '"');
  if (value_end == NULL) {
    httpclient_free(&response);

    return -1;
  }

  size_t value_len = (size_t)(value_end - value_start);
  if (value_len == 0 || value_len >= out_size) {
    httpclient_free(&response);

    return -1;
  }

  size_t di = 0;
  size_t oi = 0;
  while (di < value_len && oi + 1 < out_size) {
    if (value_start[di] == '%' && di + 2 < value_len) {
      char hex[3];
      hex[0] = value_start[di + 1];
      hex[1] = value_start[di + 2];
      hex[2] = 0;
      out[oi] = (char)strtol(hex, NULL, 16);
      di += 3;
    } else {
      out[oi] = value_start[di];
      di++;
    }
    oi++;
  }
  out[oi] = 0;

  httpclient_free(&response);

  return oi == 0 ? -1 : 0;
}

int frequenc_youtube_get_stream(struct frequenc_audio_stream *stream, struct frequenc_track_info track_info) {
  if (track_info.identifier.length == 0 || track_info.identifier.length > 64) return -1;

  char visitor_data[1024];
  if (_youtube_fetch_visitor_data(visitor_data, sizeof(visitor_data)) != 0) return -1;

  struct pjsonb body_json;
  pjsonb_init(&body_json, PJSONB_OBJECT);

  pjsonb_enter_object(&body_json, "context");
  pjsonb_enter_object(&body_json, "client");
  pjsonb_set_string(&body_json, "userAgent", "com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity", sizeof("com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity") - 1);
  pjsonb_set_string(&body_json, "clientName", "VISIONOS", sizeof("VISIONOS") - 1);
  pjsonb_set_string(&body_json, "clientVersion", "1.02", sizeof("1.02") - 1);
  pjsonb_set_string(&body_json, "deviceMake", "Apple", sizeof("Apple") - 1);
  pjsonb_set_string(&body_json, "deviceModel", "RealityDevice17,1", sizeof("RealityDevice17,1") - 1);
  pjsonb_set_string(&body_json, "osName", "visionOS", sizeof("visionOS") - 1);
  pjsonb_set_string(&body_json, "osVersion", "26.5.23O471", sizeof("26.5.23O471") - 1);
  pjsonb_set_string(&body_json, "hl", "en", sizeof("en") - 1);
  pjsonb_set_string(&body_json, "gl", "US", sizeof("US") - 1);
  pjsonb_leave_object(&body_json);

  pjsonb_enter_object(&body_json, "user");
  pjsonb_set_bool(&body_json, "lockedSafetyMode", false);
  pjsonb_leave_object(&body_json);

  pjsonb_enter_object(&body_json, "request");
  pjsonb_set_bool(&body_json, "useSsl", true);
  pjsonb_leave_object(&body_json);

  pjsonb_leave_object(&body_json);
  pjsonb_set_string(&body_json, "videoId", track_info.identifier.string, track_info.identifier.length);

  pjsonb_end(&body_json);

  struct httpclient_request_params request = {
    .host = "youtubei.googleapis.com",
    .port = 443,
    .secure = true,
    .method = "POST",
    .path = "/youtubei/v1/player?prettyPrint=false",
    .headers_length = 7,
    .headers = (struct httpparser_header[]) {
      {
        .key = "User-Agent",
        .value = "com.google.android.youtube/20.01.35 (Linux; U; Android 14) identity"
      },
      {
        .key = "Content-Type",
        .value = "application/json"
      },
      {
        .key = "X-YouTube-Client-Name",
        .value = "101"
      },
      {
        .key = "X-YouTube-Client-Version",
        .value = "1.02"
      },
      {
        .key = "X-Goog-Visitor-Id",
        .value = ""
      },
      {
        .key = "Origin",
        .value = "https://www.youtube.com"
      },
      {
        .key = "Referer",
        .value = "https://www.youtube.com/"
      }
    },
    .body = &(struct tstr_string) {
      .string = body_json.string,
      .length = (size_t)body_json.position,
      .allocated = true
    }
  };

  /* INFO: the visitor ID is runtime-fetched, literals cannot hold it. */
  frequenc_fast_copy(visitor_data, request.headers[4].value, strlen(visitor_data));

  struct httpclient_response response;
  if (httpclient_request(&request, &response) == -1) {
    pjsonb_free(&body_json);

    return -1;
  }

  httpclient_shutdown(&response);
  pjsonb_free(&body_json);

  if (response.status != 200) {
    httpclient_free(&response);

    printf("[frequenc:youtube]: Player request failed with status %d.\n", response.status);

    return -1;
  }

  jsmn_parser parser;
  jsmntok_t *tokens = NULL;
  unsigned num_tokens = 0;
  jsmn_init(&parser);
  if (jsmn_parse_auto(&parser, response.body, response.body_length, &tokens, &num_tokens) <= 0) {
    httpclient_free(&response);

    return -1;
  }

  jsmnf_loader loader;
  jsmnf_pair *pairs = NULL;
  unsigned num_pairs = 0;
  jsmnf_init(&loader);
  if (jsmnf_load_auto(&loader, response.body, tokens, num_tokens, &pairs, &num_pairs) <= 0) {
    frequenc_unsafe_free(tokens);
    httpclient_free(&response);

    return -1;
  }
  frequenc_unsafe_free(tokens);
  if (num_pairs == 0) {
    httpclient_free(&response);

    return -1;
  }

  char *path[5];
  path[0] = "playabilityStatus";
  path[1] = "status";
  jsmnf_pair *status_pair = jsmnf_find_path(pairs, response.body, path, 2);
  if (status_pair == NULL || status_pair->v.len != sizeof("OK") - 1 ||
    strncmp(response.body + status_pair->v.pos, "OK", status_pair->v.len) != 0) {
    path[1] = "reason";
    jsmnf_pair *reason_pair = jsmnf_find_path(pairs, response.body, path, 2);
    if (reason_pair != NULL) {
      printf("[frequenc:youtube]: Track not playable: %.*s\n", (int)reason_pair->v.len, response.body + reason_pair->v.pos);
    }
    frequenc_unsafe_free(pairs);
    httpclient_free(&response);

    return -1;
  }

  path[0] = "streamingData";
  path[1] = "adaptiveFormats";
  jsmnf_pair *formats_pair = jsmnf_find_path(pairs, response.body, path, 2);
  if (formats_pair == NULL) {
    frequenc_unsafe_free(pairs);
    httpclient_free(&response);

    return -1;
  }

  jsmnf_pair *audio_url = NULL;
  int i = 0;
  while (i < formats_pair->size) {
    char i_str[11 + 1];
    snprintf(i_str, sizeof(i_str), "%d", i);
    path[2] = i_str;
    path[3] = "url";

    jsmnf_pair *url_pair = jsmnf_find_path(pairs, response.body, path, 4);
    if (url_pair == NULL) {
      i++;

      continue;
    }

    path[3] = "mimeType";
    jsmnf_pair *mime_type = jsmnf_find_path(pairs, response.body, path, 4);
    if (mime_type == NULL || mime_type->v.len != sizeof("audio/webm; codecs=\\\"opus\\\"") - 1 ||
      strncmp(response.body + mime_type->v.pos, "audio/webm; codecs=\\\"opus\\\"", mime_type->v.len) != 0) {
      i++;

      continue;
    }

    path[3] = "itag";

    jsmnf_pair *itag_pair = jsmnf_find_path(pairs, response.body, path, 4);
    if (itag_pair == NULL) {
      i++;

      continue;
    }

    char itag_str[8 + 1];
    frequenc_fast_copy(response.body + itag_pair->v.pos, itag_str, itag_pair->v.len);
    if (atoi(itag_str) == FREQUENC_YOUTUBE_AUDIO_ITAG) {
      audio_url = url_pair;

      break;
    }
    i++;
  }

  if (audio_url == NULL) {
    printf("[frequenc:youtube]: No opus audio format with itag %d found.\n", FREQUENC_YOUTUBE_AUDIO_ITAG);

    frequenc_unsafe_free(pairs);
    httpclient_free(&response);

    return -1;
  }

  stream->url.string = frequenc_safe_malloc(audio_url->v.len + 1);
  stream->url.length = audio_url->v.len;
  frequenc_unsafe_fast_copy(response.body + audio_url->v.pos, stream->url.string, audio_url->v.len);
  stream->url.allocated = true;
  stream->type = FREQUENC_AUDIO_STREAM_TYPE_WEBM_OPUS;

  frequenc_unsafe_free(pairs);
  httpclient_free(&response);

  return 0;
}
