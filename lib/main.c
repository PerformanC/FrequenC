#include <stdio.h>
#include <string.h>
#include <signal.h>

#define JSMN_HEADER
#define JSMN_STRICT /* Set strict mode for jsmn (JSON tokenizer) */
#include "jsmn.h"
#include "jsmn-find.h"
#include "tablec.h"
#include "queryparser.h"
#include "urldecode.h"
#include "csocket-server.h"
#include "cthreads.h"
#include "pdvoice.h"
#include "pjsonb.h"

#include "httpserver.h"
#include "websocket.h"
#include "types.h"
#include "sources.h"
#include "track.h"
#include "utils.h"

#define VERSION "1.0.0"
#define VERSION_LENGTH "5"
#define VERSION_MAJOR 1
#define VERSION_MINOR 0
#define VERSION_PATCH 0

#define SUPPORTED_SOURCES "[\"youtube\"]"
#define SUPPORTED_FILTERS "[]"

#ifndef AUTHORIZATION
#define AUTHORIZATION "youshallnotpass"
#endif

struct client_guild_vc_info {
  char *session_id;
  char *token;
  char *endpoint;
  char *channel_id;
};

struct _main_event_target {
  struct client_authorization *session;
  char guild_id[20];
};

struct client_guild_information {
  unsigned long guild_id;
  struct client_guild_vc_info *vc_info;
  struct pdvoice *vc_connection;
  struct _main_event_target *event_target;
  char *queued_url;
  size_t queued_url_len;
  char *queued_track;
};

struct client_authorization {
  char *user_id;
  struct tablec_ht guilds;
  struct csocket_server_client *client;
  struct cthreads_mutex mutex;
  bool disconnected;
};

static struct tablec_ht clients;
static struct httpserver server;

static int _main_send_event(void *user_data, char *json, size_t length) {
  struct _main_event_target *target = user_data;

  cthreads_mutex_lock(&target->session->mutex);

  if (target->session->disconnected == false) {
    struct frequenc_ws_message message = {
      .client = target->session->client,
      .opcode = 1,
      .fin = true,
      .buffer = json,
      .payload_length = length
    };

    frequenc_send_ws_response(&message);
  }

  cthreads_mutex_unlock(&target->session->mutex);

  return 0;
}

static void _main_carry_pending(struct client_guild_information *guild_info, struct pdvoice *connection) {
  char *pending_url = NULL;
  size_t pending_url_len = 0;
  char *pending_track = NULL;

  if (connection->mutex == NULL) return;
  cthreads_mutex_lock(connection->mutex);

  pending_url = connection->pending_url;
  pending_url_len = connection->pending_url_len;
  pending_track = connection->pending_track;
  connection->pending_url = NULL;
  connection->pending_url_len = 0;
  connection->pending_track = NULL;
  frequenc_unsafe_free(connection->pending_guild);
  connection->pending_guild = NULL;

  cthreads_mutex_unlock(connection->mutex);

  if (pending_url != NULL) {
    /* INFO: the queued play outlives the connection shell, Discord voice info
               re-arrives for the same channel and the next connection resumes it. */
    frequenc_unsafe_free(guild_info->queued_url);
    frequenc_unsafe_free(guild_info->queued_track);
    guild_info->queued_url = pending_url;
    guild_info->queued_url_len = pending_url_len;
    guild_info->queued_track = pending_track;
  } else {
    frequenc_unsafe_free(pending_track);
  }
}

void callback(struct csocket_server_client *client, int socket_index, struct httpparser_request *request) {
  struct httpparser_header *authorization = httpparser_get_header(request, "authorization");

  if (authorization == NULL || strcmp(authorization->value, AUTHORIZATION) != 0) {
    struct httpserver_response response = {
      .client = client,
      .status = 401,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "text/plain"
        },
        {
          .key = "Content-Length",
          .value = "12"
        }
      },
      .headers_length = 2,
      .body = "Unauthorized",
      .body_length = 12
    };

    httpserver_send_response(&response);

    return;
  }

  if (strcmp(request->path, "/v1/websocket") == 0) {
    struct httpparser_header *header = httpparser_get_header(request, "upgrade");
    if (header == NULL || strcmp(header->value, "websocket") != 0) {
      printf("[main]: No Upgrade header found.\n");

      goto bad_request;
    }

    struct httpparser_header *sec_websocket_key = httpparser_get_header(request, "sec-websocket-key");
    if (sec_websocket_key == NULL) {
      printf("[main]: No Sec-WebSocket-Key header found.\n");

      goto bad_request;
    }

    struct httpparser_header *session_id = httpparser_get_header(request, "session-id");

    struct httpparser_header *user_id = httpparser_get_header(request, "user-id");
    if (user_id == NULL && session_id == NULL) {
      printf("[main]: No User-Id header found.\n");

      goto bad_request;
    }

    struct httpparser_header *client_info = httpparser_get_header(request, "client-info");
    if (client_info == NULL) {
      printf("[main]: No Client-Info header found.\n");

      goto bad_request;
    }

    struct frequenc_client_info parsed_client_info;
    if (frequenc_parse_client_info(client_info->value, &parsed_client_info) == -1) {
      printf("[main]: Failed to parse Client-Info header.\n");

      goto bad_request;
    }

    printf("[main]: WebSocket connection accepted.\n - Name: %s\n - Version: %s\n - Bot name: %s\n", parsed_client_info.name, parsed_client_info.version, parsed_client_info.bot_name);

    frequenc_free_client_info(&parsed_client_info);

    char accept_key[28 + 1];
    frequenc_gen_accept_key(sec_websocket_key->value, accept_key);

    struct httpserver_response response = {
      .client = client,
      .status = 101,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Upgrade",
          .value = "websocket"
        },
        {
          .key = "Connection",
          .value = "Upgrade"
        },
        {
          .key = "Sec-WebSocket-Accept",
          .value = accept_key
        },
        {
          .key = "Sec-WebSocket-Version",
          .value = "13"
        }
      },
      .headers_length = 4
    };

    httpserver_send_response(&response);

    struct tablec_bucket *selected_client;

    /* unreachable if as of current state (no resuming support) */
    if (session_id != NULL && (selected_client = tablec_get(&clients, session_id->value)) != NULL) {
      struct client_authorization *given_session = selected_client->value;

      cthreads_mutex_lock(&given_session->mutex);

      if (given_session->disconnected == false) {
        cthreads_mutex_unlock(&given_session->mutex);

        printf("[main]: Tried to resume connection with connected client.");

        goto bad_request;
      } 

      given_session->client = client;

      httpserver_set_socket_data(&server, socket_index, session_id->value);

      cthreads_mutex_unlock(&given_session->mutex);

      char payload[45 + 16 + 1];
      int payload_length = snprintf(payload, sizeof(payload),
        "{"
          "\"op\":\"ready\","
          "\"resumed\":true,"
          "\"session_id\":\"%s\""
        "}", session_id->value
      );

      struct frequenc_ws_message ws_response;
      ws_response.opcode = 1;
      ws_response.fin = true;
      ws_response.payload_length = (size_t)payload_length;
      ws_response.buffer = payload;
      ws_response.client = client;

      frequenc_send_ws_response(&ws_response);

      httpserver_upgrade_socket(&server, socket_index);

      return;
    }

    struct client_authorization *new_session = frequenc_safe_malloc(sizeof(struct client_authorization));

    cthreads_mutex_init(&new_session->mutex, NULL);
    cthreads_mutex_lock(&new_session->mutex);

    new_session->user_id = frequenc_strdup(user_id->value, 0);
    new_session->client = client;
    new_session->disconnected = false;
    
    tablec_init(&new_session->guilds, 1);

    char *gen_session_id = frequenc_safe_malloc((16 + 1) * sizeof(char));

    generate_session:
      frequenc_generate_session_id(gen_session_id);

      if (tablec_get(&clients, gen_session_id) != NULL) {
        printf("[main]: Session ID collision detected. Generating another one.\n");

        goto generate_session;
      }

    tablec_set(&clients, gen_session_id, new_session);

    cthreads_mutex_unlock(&new_session->mutex);

    httpserver_set_socket_data(&server, socket_index, gen_session_id);

    char payload[63 + 16 + 1];
    int payload_length = snprintf(payload, sizeof(payload),
      "{"
        "\"op\":\"ready\","
        "\"resumed\":false,"
        "\"session_id\":\"%s\""
      "}", gen_session_id
    );

    struct frequenc_ws_message ws_response;
    ws_response.opcode = 1;
    ws_response.fin = true;
    ws_response.payload_length = (size_t)payload_length;
    ws_response.buffer = payload;
    ws_response.client = client;

    frequenc_send_ws_response(&ws_response);

    httpserver_upgrade_socket(&server, socket_index);
  }

  else if (strcmp(request->path, "/version") == 0) {
    if (strcmp(request->method, "GET") != 0) goto method_not_allowed;

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "text/plain"
        },
        {
          .key = "Content-Length",
          .value = VERSION_LENGTH
        }
      },
      .headers_length = 2,
      .body = VERSION,
      .body_length = sizeof(VERSION) - 1
    };

    httpserver_send_response(&response);
  }

  else if (strcmp(request->path, "/v1/info") == 0) {
    if (strcmp(request->method, "GET") != 0) goto method_not_allowed;

    char payload[1024];
    char payload_length_str[4];
    int payload_length = snprintf(payload, sizeof(payload),
      "{"
        "\"version\":{"
          "\"major\":%d,"
          "\"minor\":%d,"
          "\"patch\":%d"
        "},"
        "\"git\":{"
          "\"branch\":\"%s\","
          "\"commit\":\"%s\""
        "},"
        "\"source_managers\":%s,"
        "\"filters\":%s"
      "}",
      VERSION_MAJOR, VERSION_MINOR, VERSION_PATCH, GITHUB_BRANCH, GITHUB_COMMIT_SHA, SUPPORTED_SOURCES, SUPPORTED_FILTERS);

    frequenc_stringify_int(payload_length, payload_length_str, sizeof(payload_length_str));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "application/json"
        },
        {
          .key = "Content-Length",
          .value = payload_length_str
        }
      },
      .headers_length = 2,
      .body = payload,
      .body_length = payload_length
    };

    httpserver_send_response(&response);
  }

  else if (strcmp(request->path, "/v1/decodetracks") == 0) {
    if (strcmp(request->method, "POST") != 0) goto method_not_allowed;

    if (!request->body) {
      printf("[main]: No body found.\n");

      goto bad_request;
    }

    jsmn_parser parser;
    jsmntok_t *tokens = NULL;
    unsigned num_tokens = 0;

    jsmn_init(&parser);
    int r = jsmn_parse_auto(&parser, request->body, request->body_length, &tokens, &num_tokens);
    if (r <= 0) {
      frequenc_unsafe_free(tokens);

      printf("[main]: Failed to parse JSON: %d\n", r);

      goto bad_request;
    }

    jsmnf_loader loader;
    jsmnf_pair *pairs = NULL;
    unsigned num_pairs = 0;

    jsmnf_init(&loader);
    r = jsmnf_load_auto(&loader, request->body, tokens, num_tokens, &pairs, &num_pairs);
    if (r <= 0) {
      frequenc_unsafe_free(tokens);
      frequenc_unsafe_free(pairs);
      
      printf("[main]: Failed to load JSON: %d\n", r);

      goto bad_request;
    }

    if (pairs->size == 0) {
      frequenc_unsafe_free(pairs);
      frequenc_unsafe_free(tokens);

      printf("[main]: No tracks found in the body.\n");

      goto bad_request;
    }

    struct pjsonb tracks_json;
    pjsonb_init(&tracks_json, PJSONB_ARRAY);

    for (int i = 0; i < pairs->size; i++) {
      jsmnf_pair *f = &pairs->fields[i];

      struct frequenc_track_info decoded_track = { 0 };
      struct tstr_string encoded_track_str = {
        .string = request->body + f->v.pos,
        .length = f->v.len,
        .allocated = false
      };

      if (frequenc_decode_track(&decoded_track, &encoded_track_str) == -1) {
        pjsonb_free(&tracks_json);
        frequenc_unsafe_free(pairs);
        frequenc_unsafe_free(tokens);

        goto bad_request;
      }

      frequenc_partial_track_info_to_json(&decoded_track, &tracks_json);

      frequenc_free_track_info(&decoded_track);
    }

    pjsonb_end(&tracks_json);

    char payload_length[8 + 1];
    frequenc_stringify_int(tracks_json.position, payload_length, sizeof(payload_length));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "application/json"
        },
        {
          .key = "Content-Length",
          .value = payload_length
        }
      },
      .headers_length = 2,
      .body = tracks_json.string,
      .body_length = tracks_json.position
    };

    httpserver_send_response(&response);

    pjsonb_free(&tracks_json);
    frequenc_unsafe_free(pairs);
    frequenc_unsafe_free(tokens);
  }

  else if (strncmp(request->path, "/v1/decodetrack", sizeof("/v1/decodetrack") - 1) == 0) {
    if (strcmp(request->method, "GET") != 0) goto method_not_allowed;

    struct qparser_query queries[2];
    struct qparser_info parseInfo;

    qparser_init(&parseInfo, queries, 2);
    qparser_parse(&parseInfo, request->path);

    struct qparser_query *query = qparser_get_query(&parseInfo, "encodedTrack");

    if (query == NULL || query->value[0] == '\0') goto bad_request;

    size_t query_length = urldecoder_decode_length(query->value);
    struct tstr_string decoded_query = {
      .string = frequenc_safe_malloc((query_length + 1) * sizeof(char)),
      .length = query_length,
      .allocated = true
    };
    urldecoder_decode(decoded_query.string, query->value);

    struct frequenc_track_info decoded_track = { 0 };
    int status = frequenc_decode_track(&decoded_track, &decoded_query);

    if (status == -1) {
      tstr_free(&decoded_query);

      goto bad_request;
    }

    struct pjsonb decoded_track_json;
    pjsonb_init(&decoded_track_json, PJSONB_OBJECT);

    frequenc_track_info_to_json(&decoded_track, &decoded_query, &decoded_track_json, true);

    pjsonb_end(&decoded_track_json);

    frequenc_free_track_info(&decoded_track);
    tstr_free(&decoded_query);

    char payload_length[3 + 1];
    frequenc_stringify_int(decoded_track_json.position, payload_length, sizeof(payload_length));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "application/json"
        },
        {
          .key = "Content-Length",
          .value = payload_length
        }
      },
      .headers_length = 2,
      .body = decoded_track_json.string,
      .body_length = decoded_track_json.position
    };

    httpserver_send_response(&response);

    pjsonb_free(&decoded_track_json);
  }

  else if (strcmp(request->path, "/v1/encodetracks") == 0) {
    if (strcmp(request->method, "POST") != 0) goto method_not_allowed;

    if (!request->body) {
      printf("[main]: No body found.\n");

      goto bad_request;
    }

    jsmn_parser parser;
    jsmntok_t *tokens = NULL;
    unsigned num_tokens = 0;

    jsmn_init(&parser);
    int r = jsmn_parse_auto(&parser, request->body, request->body_length, &tokens, &num_tokens);
    if (r <= 0) {
      frequenc_unsafe_free(tokens);

      printf("[main]: Failed to parse JSON: %d\n", r);

      goto bad_request;
    }

    jsmnf_loader loader;
    jsmnf_pair *pairs = NULL;
    unsigned num_pairs = 0;

    jsmnf_init(&loader);
    r = jsmnf_load_auto(&loader, request->body, tokens, num_tokens, &pairs, &num_pairs);
    if (r <= 0) {
      frequenc_unsafe_free(pairs);
      frequenc_unsafe_free(tokens);
      
      printf("[main]: Failed to load JSON: %d\n", r);

      goto bad_request;
    }

    if (pairs->size == 0) {
      frequenc_unsafe_free(pairs);
      frequenc_unsafe_free(tokens);

      printf("[main]: No tracks found in the body.\n");

      goto bad_request;
    }

    struct pjsonb encoded_tracks_json;
    pjsonb_init(&encoded_tracks_json, PJSONB_ARRAY);

    for (int i = 0; i < pairs->size; i++) {
      char i_str[10 + 1];
      snprintf(i_str, sizeof(i_str), "%d", i);

      struct frequenc_track_info decoded_track = { 0 };
      char *path[2] = { i_str };
      if (frequenc_json_to_track_info(&decoded_track, pairs, request->body, path, 1, sizeof(path) / sizeof(*path)) == -1) {
        frequenc_free_track_info(&decoded_track);
        pjsonb_free(&encoded_tracks_json);
        frequenc_unsafe_free(pairs);
        frequenc_unsafe_free(tokens);

        goto bad_request;
      }

      struct tstr_string encoded_track = { 0 };
      frequenc_encode_track(&decoded_track, &encoded_track);

      pjsonb_set_string(&encoded_tracks_json, NULL, encoded_track.string, encoded_track.length);

      frequenc_free_track_info(&decoded_track);
      tstr_free(&encoded_track);
    }

    pjsonb_end(&encoded_tracks_json);

    char payload_length[8 + 1];
    frequenc_stringify_int(encoded_tracks_json.position, payload_length, sizeof(payload_length));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "application/json"
        },
        {
          .key = "Content-Length",
          .value = payload_length
        }
      },
      .headers_length = 2,
      .body = encoded_tracks_json.string,
      .body_length = encoded_tracks_json.position
    };

    httpserver_send_response(&response);

    pjsonb_free(&encoded_tracks_json);
    frequenc_unsafe_free(pairs);
    frequenc_unsafe_free(tokens);
  }

  else if (strcmp(request->path, "/v1/encodetrack") == 0) {
    if (strcmp(request->method, "POST") != 0) goto method_not_allowed;

    jsmn_parser parser;
    jsmntok_t tokens[32];

    jsmn_init(&parser);
    int r = jsmn_parse(&parser, request->body, request->body_length, tokens, 32);
    if (r < 0) {
      printf("[main]: Failed to parse JSON: %d\n", r);

      goto bad_request;
    }

    jsmnf_loader loader;
    jsmnf_pair pairs[32];

    jsmnf_init(&loader);
    r = jsmnf_load(&loader, request->body, tokens, parser.toknext, pairs, 32);
    if (r < 0) {
      printf("[main]: Failed to load JSON: %d\n", r);

      goto bad_request;
    }

    struct frequenc_track_info decoded_track = { 0 };
    char *path[1] = { 0 };
    if (frequenc_json_to_track_info(&decoded_track, pairs, request->body, path, 0, sizeof(path) / sizeof(*path)) == -1) {
      frequenc_free_track_info(&decoded_track);

      goto bad_request;
    }

    struct tstr_string encoded_track = { 0 };
    char payload_length[4];
    frequenc_encode_track(&decoded_track, &encoded_track);
    frequenc_stringify_int((int)encoded_track.length, payload_length, sizeof(payload_length));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "text/plain"
        },
        {
          .key = "Content-Length",
          .value = payload_length
        }
      },
      .headers_length = 2,
      .body = encoded_track.string,
      .body_length = (int)encoded_track.length
    };

    httpserver_send_response(&response);

    frequenc_free_track_info(&decoded_track);
    tstr_free(&encoded_track);
  }

  /* todo: identify bottleneck while doing loadtracks, possibly in httpclient */
  else if (strncmp(request->path, "/v1/loadtracks", sizeof("/v1/loadtracks") - 1) == 0) {
    if (strcmp(request->method, "GET") != 0) goto method_not_allowed;

    struct qparser_query queries[2];
    struct qparser_info parseInfo;

    qparser_init(&parseInfo, queries, 2);
    qparser_parse(&parseInfo, request->path);

    struct qparser_query *identifier = qparser_get_query(&parseInfo, "identifier");

    if (identifier == NULL || identifier->value[0] == '\0') goto bad_request;

    urldecoder_decode(identifier->value, identifier->value);

    printf("[main]: Loading tracks request: %s\n", identifier->value);

    struct tstr_string result;
    if (frequenc_search(&result, identifier->value) == -1) {
      printf("[main]: Failed to load tracks request: %s\n", identifier->value);

      goto bad_request;
    }

    printf("[main]: Done loading tracks request: %s\n", identifier->value);

    char payload_length[8 + 1];
    frequenc_stringify_int((int)result.length, payload_length, sizeof(payload_length));

    struct httpserver_response response = {
      .client = client,
      .status = 200,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Type",
          .value = "application/json"
        },
        {
          .key = "Content-Length",
          .value = payload_length
        }
      },
      .headers_length = 2,
      .body = result.string,
      .body_length = (int)result.length
    };

    httpserver_send_response(&response);

    tstr_free(&result);
  }

  else if (strncmp(request->path, "/v1/sessions/", sizeof("/v1/sessions") - 1) == 0) {
    struct tstr_string_token session_id;
    tstr_find_between(&session_id, request->path, NULL, (size_t)sizeof("/v1/sessions/") - 1, "/", 0);

    if (session_id.start == 0 || session_id.end == 0) {
      printf("[main]: No session ID found.\n");

      goto bad_request;
    }

    char session_id_str[16 + 1];
    frequenc_fast_copy(request->path + session_id.start, session_id_str, (size_t)(session_id.end - session_id.start));

    struct tablec_bucket *session_bucket = tablec_get(&clients, session_id_str);

    if (session_bucket == NULL) {
      printf("[main]: Session ID not found.\n");

      goto bad_request;
    }

    struct client_authorization *session = session_bucket->value;

    cthreads_mutex_lock(&session->mutex);

    if (session->disconnected == true) {
      cthreads_mutex_unlock(&session->mutex);

      printf("[main]: Cannot access a disconnected session.\n");

      goto bad_request;
    }

    struct tstr_string_token guild_id;
    tstr_find_between(&guild_id, request->path, "/players/", session_id.end, NULL, 0);

    if (guild_id.start == 0 || guild_id.end == 0) {
      cthreads_mutex_unlock(&session->mutex);

      printf("[main]: No guild ID found.\n");

      goto bad_request;
    }

    char guild_id_str[19 + 1];
    size_t guild_id_len = (size_t)(guild_id.end - guild_id.start);

    if (guild_id_len > sizeof(guild_id_str) - 1) {
      cthreads_mutex_unlock(&session->mutex);

      printf("[main]: Guild ID too long.\n");

      goto bad_request;
    }

    frequenc_fast_copy(request->path + guild_id.start, guild_id_str, guild_id_len);

    struct tablec_bucket *guild_bucket = tablec_get(&session->guilds, guild_id_str);
    struct client_guild_information *guild_info = NULL;

    if (strcmp(request->method, "GET") == 0) {
      if (guild_bucket == NULL) {
        cthreads_mutex_unlock(&session->mutex);

        printf("[main]: Guild ID not found.\n");

        struct httpserver_response response = {
          .client = client,
          .status = 404,
          .headers = (struct httpserver_header *) &(struct httpserver_header []) {
            {
              .key = "Content-Length",
              .value = "0"
            }
          },
          .headers_length = 1
        };

        httpserver_send_response(&response);

        return;
      }

      guild_info = guild_bucket->value;

      struct pjsonb json_response;
      pjsonb_init(&json_response, PJSONB_OBJECT);

      /* INFO: no voice object while the gateway is down, the bot rejoins on !play. */
      if (guild_info->vc_info != NULL && guild_info->vc_connection != NULL && guild_info->vc_connection->dead == 0 &&
        (guild_info->vc_connection->ws_connected != 0 || guild_info->vc_connection->connecting != 0)) {
        pjsonb_enter_object(&json_response, "voice");

        pjsonb_set_string(&json_response, "token", guild_info->vc_info->token, strlen(guild_info->vc_info->token));
        pjsonb_set_string(&json_response, "endpoint", guild_info->vc_info->endpoint, strlen(guild_info->vc_info->endpoint));
        pjsonb_set_string(&json_response, "session_id", guild_info->vc_info->session_id, strlen(guild_info->vc_info->session_id));

        pjsonb_leave_object(&json_response);
      }

      pjsonb_end(&json_response);

      cthreads_mutex_unlock(&session->mutex);

      char payload_length[8 + 1];
      frequenc_stringify_int(json_response.position, payload_length, sizeof(payload_length));

      struct httpserver_response response = {
        .client = client,
        .status = 200,
        .headers = (struct httpserver_header *) &(struct httpserver_header []) {
          {
            .key = "Content-Type",
            .value = "application/json"
          },
          {
            .key = "Content-Length",
            .value = payload_length
          }
        },
        .headers_length = 2,
        .body = json_response.string,
        .body_length = json_response.position
      };

      httpserver_send_response(&response);

      return;
    }

    else if (strcmp(request->method, "DELETE") == 0) {
      if (guild_bucket == NULL) {
        cthreads_mutex_unlock(&session->mutex);

        printf("[main]: Guild ID not found.\n");

        struct httpserver_response response = {
          .client = client,
          .status = 404,
          .headers = (struct httpserver_header *) &(struct httpserver_header []) {
            {
              .key = "Content-Length",
              .value = "0"
            }
          },
          .headers_length = 1
        };

        httpserver_send_response(&response);

        return;
      }

      /* Requires a copy of the structure to not loose memory addresses when deleting */
      struct tablec_bucket deferenced_guild_bucket = *guild_bucket;

      guild_info = guild_bucket->value;

      if (guild_info->vc_connection != NULL) {
        pdvoice_free(guild_info->vc_connection);
        guild_info->vc_connection->dead = 2;
        frequenc_unsafe_free(guild_info->vc_connection->guild_id);
        frequenc_unsafe_free(guild_info->vc_connection->bot_id);
        frequenc_unsafe_free(guild_info->vc_connection);

        guild_info->vc_connection = NULL;
      }

      frequenc_unsafe_free(guild_info->queued_url);
      frequenc_unsafe_free(guild_info->queued_track);
      guild_info->queued_url = NULL;
      guild_info->queued_track = NULL;

      if (guild_info->vc_info != NULL) {
        frequenc_unsafe_free(guild_info->vc_info->token);
        frequenc_unsafe_free(guild_info->vc_info->endpoint);
        frequenc_unsafe_free(guild_info->vc_info->session_id);
        frequenc_unsafe_free(guild_info->vc_info);

        guild_info->vc_info = NULL;
      }

      if (guild_info->event_target != NULL) {
        frequenc_unsafe_free(guild_info->event_target);

        guild_info->event_target = NULL;
      }

      tablec_del(&session->guilds, guild_id_str);

      frequenc_unsafe_free(deferenced_guild_bucket.value);
      frequenc_unsafe_free(deferenced_guild_bucket.key);

      cthreads_mutex_unlock(&session->mutex);

      struct httpserver_response response = {
        .client = client,
        .status = 204,
        .headers = (struct httpserver_header *) &(struct httpserver_header []) {
          {
            .key = "Content-Length",
            .value = "0"
          }
        },
        .headers_length = 1
      };

      httpserver_send_response(&response);

      return;
    }

    else if (strcmp(request->method, "PATCH") == 0) {
      if (guild_bucket == NULL) {
        cthreads_mutex_unlock(&session->mutex);

        printf("[main]: Player not found, creating new player.\n");

        guild_info = frequenc_safe_malloc(sizeof(struct client_guild_information));
        guild_info->guild_id = (size_t)strtol(guild_id_str, NULL, 10);
        guild_info->vc_info = NULL;
        guild_info->vc_connection = NULL;
        guild_info->event_target = NULL;
        guild_info->queued_url = NULL;
        guild_info->queued_url_len = 0;
        guild_info->queued_track = NULL;

        char *guild_id_str_alloced = frequenc_strdup(guild_id_str, 0);

        tablec_set(&session->guilds, guild_id_str_alloced, guild_info);
      } else {
        guild_info = guild_bucket->value;
      }

      jsmn_parser parser;
      jsmntok_t *tokens = NULL;
      unsigned num_tokens = 0;

      jsmn_init(&parser);
      int r = jsmn_parse_auto(&parser, request->body, request->body_length, &tokens, &num_tokens);
      if (r <= 0) {
        cthreads_mutex_unlock(&session->mutex);

        frequenc_unsafe_free(tokens);

        printf("[main]: Failed to parse JSON: %d\n", r);

        goto bad_request;
      }

      jsmnf_loader loader;
      jsmnf_pair *pairs = NULL;
      unsigned num_pairs = 0;

      jsmnf_init(&loader);
      r = jsmnf_load_auto(&loader, request->body, tokens, num_tokens, &pairs, &num_pairs);
      if (r <= 0) {
        cthreads_mutex_unlock(&session->mutex);

        frequenc_unsafe_free(tokens);
        frequenc_unsafe_free(pairs);
        
        printf("[main]: Failed to load JSON: %d\n", r);

        goto bad_request;
      }

      jsmnf_pair *voice = jsmnf_find(pairs, request->body, "voice", sizeof("voice") - 1);

      if (voice != NULL) {
        /* INFO: channel_id may arrive before/after the Discord voice payload. */
        jsmnf_pair *voice_channel = jsmnf_find(voice, request->body, "channel_id", sizeof("channel_id") - 1);

        if (voice_channel != NULL) {
          if (guild_info->vc_info == NULL) {
            guild_info->vc_info = frequenc_safe_malloc(sizeof(struct client_guild_vc_info));
            memset(guild_info->vc_info, 0, sizeof(struct client_guild_vc_info));
          }
          frequenc_unsafe_free(guild_info->vc_info->channel_id);
          guild_info->vc_info->channel_id = frequenc_safe_malloc(voice_channel->v.len + 1);
          frequenc_fast_copy(request->body + voice_channel->v.pos, guild_info->vc_info->channel_id, voice_channel->v.len);
          if (guild_info->vc_connection != NULL && guild_info->vc_connection->dead == 0) pdvoice_update_channel(guild_info->vc_connection, guild_info->vc_info->channel_id);
          printf("[main]: Voice channel received: %s.\n", guild_info->vc_info->channel_id);
        }

        jsmnf_pair *token = jsmnf_find(voice, request->body, "token", sizeof("token") - 1);
        jsmnf_pair *endpoint = jsmnf_find(voice, request->body, "endpoint", sizeof("endpoint") - 1);
        jsmnf_pair *discord_session_id = jsmnf_find(voice, request->body, "session_id", sizeof("session_id") - 1);

        if (token == NULL || endpoint == NULL || discord_session_id == NULL) {
          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          if (voice_channel == NULL && (guild_info->vc_info == NULL || guild_info->vc_info->token == NULL)) {
            cthreads_mutex_unlock(&session->mutex);

            printf("[main]: No voice session fields found.\n");

            goto bad_request;
          }

          cthreads_mutex_unlock(&session->mutex);

          struct httpserver_response no_content = {
            .client = client,
            .status = 204,
            .headers = (struct httpserver_header *) &(struct httpserver_header []) {
              {
                .key = "Content-Length",
                .value = "0"
              }
            },
            .headers_length = 1
          };

          httpserver_send_response(&no_content);

          return;
        }

        char *voice_token = frequenc_safe_malloc(token->v.len + 1);
        char *voice_endpoint = frequenc_safe_malloc(endpoint->v.len + 1);
        char *voice_session_id = frequenc_safe_malloc(discord_session_id->v.len + 1);

        frequenc_fast_copy(request->body + token->v.pos, voice_token, token->v.len);
        frequenc_fast_copy(request->body + endpoint->v.pos, voice_endpoint, endpoint->v.len);
        frequenc_fast_copy(request->body + discord_session_id->v.pos, voice_session_id, discord_session_id->v.len);

        frequenc_unsafe_free(tokens);
        frequenc_unsafe_free(pairs);

        if (guild_info->vc_info == NULL) {
          guild_info->vc_info = frequenc_safe_malloc(sizeof(struct client_guild_vc_info));
          memset(guild_info->vc_info, 0, sizeof(struct client_guild_vc_info));
        }
        frequenc_unsafe_free(guild_info->vc_info->token);
        frequenc_unsafe_free(guild_info->vc_info->endpoint);
        frequenc_unsafe_free(guild_info->vc_info->session_id);
        guild_info->vc_info->token = voice_token;
        guild_info->vc_info->endpoint = voice_endpoint;
        guild_info->vc_info->session_id = voice_session_id;

        printf("[main]: Voice connection received.\n - Guild ID: %s\n - Token: %s\n - Endpoint: %s\n - Session ID: %s\n", guild_id_str, guild_info->vc_info->token, guild_info->vc_info->endpoint, guild_info->vc_info->session_id);

        /* INFO: the bot echoes the same info on state and server updates, only
                   replace when something actually changed or the old one died. */
        if (guild_info->vc_connection != NULL && guild_info->vc_connection->dead == 0 &&
          guild_info->vc_connection->ws_connection_info != NULL &&
          guild_info->vc_connection->ws_connection_info->token != NULL &&
          strcmp(guild_info->vc_connection->ws_connection_info->token, guild_info->vc_info->token) == 0 &&
          guild_info->vc_connection->ws_connection_info->session_id != NULL &&
          strcmp(guild_info->vc_connection->ws_connection_info->session_id, guild_info->vc_info->session_id) == 0 &&
          guild_info->vc_connection->ws_connection_info->endpoint != NULL &&
          strcmp(guild_info->vc_connection->ws_connection_info->endpoint, guild_info->vc_info->endpoint) == 0) {
          printf("[main]: Voice info unchanged, keeping live connection.\n");

          cthreads_mutex_unlock(&session->mutex);

          struct httpserver_response same_response = {
            .client = client,
            .status = 204,
            .headers = (struct httpserver_header *) &(struct httpserver_header []) {
              {
                .key = "Content-Length",
                .value = "0"
              }
            },
            .headers_length = 1
          };

          httpserver_send_response(&same_response);

          return;
        }

        if (guild_info->vc_connection != NULL) {
          /* INFO: only audio stops here, the retiring connection's own close
                     handler tears the rest down so a live thread is never freed. */
          _main_carry_pending(guild_info, guild_info->vc_connection);
          pdvoice_stop(guild_info->vc_connection);
          guild_info->vc_connection->dead = 1;
          pdvoice_disconnect(guild_info->vc_connection);

          guild_info->vc_connection = NULL;
        }

        guild_info->vc_connection = frequenc_safe_malloc(sizeof(struct pdvoice));
        guild_info->vc_connection->bot_id = frequenc_strdup(session->user_id, 0);
        guild_info->vc_connection->guild_id = frequenc_strdup(guild_id_str, 0);

        pdvoice_init(guild_info->vc_connection);

        pdvoice_update_state(guild_info->vc_connection, guild_info->vc_info->session_id);
        pdvoice_update_server(guild_info->vc_connection, guild_info->vc_info->endpoint, guild_info->vc_info->token);
        if (guild_info->vc_info->channel_id != NULL) pdvoice_update_channel(guild_info->vc_connection, guild_info->vc_info->channel_id);

        /* INFO: a play queued before voice existed moves into the connection here. */
        if (guild_info->queued_track != NULL) {
          printf("[main]: Starting queued play.\n");

          if (guild_info->event_target == NULL) {
            guild_info->event_target = frequenc_safe_malloc(sizeof(struct _main_event_target));
            guild_info->event_target->session = session;
            frequenc_fast_copy(guild_id_str, guild_info->event_target->guild_id, strlen(guild_id_str));
          }

          struct pdvoice_event_sender sender = {
            .user_data = guild_info->event_target,
            .send = _main_send_event
          };

          pdvoice_play(guild_info->vc_connection, guild_info->queued_url, guild_info->queued_url_len,
            guild_id_str, guild_info->queued_track, &sender);

          frequenc_unsafe_free(guild_info->queued_url);
          frequenc_unsafe_free(guild_info->queued_track);
          guild_info->queued_url = NULL;
          guild_info->queued_url_len = 0;
          guild_info->queued_track = NULL;
        }

        printf("[main]: Voice connection object ready, connecting.\n");

        cthreads_mutex_unlock(&session->mutex);

        pdvoice_connect(guild_info->vc_connection);

        struct httpserver_response response = {
          .client = client,
          .status = 204,
          .headers = (struct httpserver_header *) &(struct httpserver_header []) {
            {
              .key = "Content-Length",
              .value = "0"
            }
          },
          .headers_length = 1
        };

        httpserver_send_response(&response);

        return;
      }

      jsmnf_pair *track = jsmnf_find(pairs, request->body, "track", sizeof("track") - 1);

      if (track != NULL) {
        jsmnf_pair *encoded = jsmnf_find(track, request->body, "encoded", sizeof("encoded") - 1);

        if (encoded == NULL) {
          cthreads_mutex_unlock(&session->mutex);

          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          goto bad_request;
        }

        if (encoded->v.len == sizeof("null") - 1 && strncmp(request->body + encoded->v.pos, "null", sizeof("null") - 1) == 0) {
          if (guild_info->vc_connection != NULL) pdvoice_stop(guild_info->vc_connection);

          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          printf("[main]: Stopped playback.\n");

          cthreads_mutex_unlock(&session->mutex);

          struct httpserver_response stop_response = {
            .client = client,
            .status = 204,
            .headers = (struct httpserver_header *) &(struct httpserver_header []) {
              {
                .key = "Content-Length",
                .value = "0"
              }
            },
            .headers_length = 1
          };

          httpserver_send_response(&stop_response);

          return;
        }

        struct frequenc_track_info decoded_track = { 0 };
        struct tstr_string encoded_track_str = {
          .string = request->body + encoded->v.pos,
          .length = encoded->v.len,
          .allocated = false
        };

        if (frequenc_decode_track(&decoded_track, &encoded_track_str) == -1) {
          cthreads_mutex_unlock(&session->mutex);

          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          goto bad_request;
        }

        struct frequenc_audio_stream audio_stream = { 0 };
        if (frequenc_get_stream(&audio_stream, decoded_track) == -1) {
          frequenc_free_track_info(&decoded_track);

          cthreads_mutex_unlock(&session->mutex);

          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          goto bad_request;
        }

        frequenc_free_track_info(&decoded_track);

        if (guild_info->vc_connection == NULL || guild_info->vc_connection->dead != 0) {
          if (guild_info->vc_info == NULL) {
            printf("[main]: Cannot play, voice is not connected.\n");

            frequenc_unsafe_free(audio_stream.url.string);
            frequenc_unsafe_free(tokens);
            frequenc_unsafe_free(pairs);

            cthreads_mutex_unlock(&session->mutex);

            goto bad_request;
          }

          /* INFO: the play arrived before Discord voice, it starts once voice is ready. */
          printf("[main]: Voice is not connected yet, queuing play.\n");

          frequenc_unsafe_free(guild_info->queued_url);
          frequenc_unsafe_free(guild_info->queued_track);
          guild_info->queued_url = audio_stream.url.string;
          guild_info->queued_url_len = audio_stream.url.length;
          guild_info->queued_track = frequenc_safe_malloc(encoded->v.len + 1);
          frequenc_fast_copy(request->body + encoded->v.pos, guild_info->queued_track, encoded->v.len);

          frequenc_unsafe_free(tokens);
          frequenc_unsafe_free(pairs);

          cthreads_mutex_unlock(&session->mutex);

          struct httpserver_response queued_response = {
            .client = client,
            .status = 204,
            .headers = (struct httpserver_header *) &(struct httpserver_header []) {
              {
                .key = "Content-Length",
                .value = "0"
              }
            },
            .headers_length = 1
          };

          httpserver_send_response(&queued_response);

          return;
        }

        if (guild_info->event_target == NULL) {
          guild_info->event_target = frequenc_safe_malloc(sizeof(struct _main_event_target));
          guild_info->event_target->session = session;
          frequenc_fast_copy(guild_id_str, guild_info->event_target->guild_id, strlen(guild_id_str));
        }

        char *encoded_str = frequenc_safe_malloc(encoded->v.len + 1);
        frequenc_fast_copy(request->body + encoded->v.pos, encoded_str, encoded->v.len);

        struct pdvoice_event_sender sender = {
          .user_data = guild_info->event_target,
          .send = _main_send_event
        };

        int play_status = pdvoice_play(guild_info->vc_connection, audio_stream.url.string, audio_stream.url.length,
          guild_id_str, encoded_str, &sender);

        frequenc_unsafe_free(encoded_str);
        frequenc_unsafe_free(audio_stream.url.string);
        frequenc_unsafe_free(tokens);
        frequenc_unsafe_free(pairs);

        if (play_status == -1) {
          cthreads_mutex_unlock(&session->mutex);

          goto bad_request;
        }

        printf("[main]: Playing track.\n");

        cthreads_mutex_unlock(&session->mutex);

        struct httpserver_response response = {
          .client = client,
          .status = 204,
          .headers = (struct httpserver_header *) &(struct httpserver_header []) {
            {
              .key = "Content-Length",
              .value = "0"
            }
          },
          .headers_length = 1
        };

        httpserver_send_response(&response);

        return;
      }


      frequenc_unsafe_free(tokens);
      frequenc_unsafe_free(pairs);

      goto bad_request;
    }

    printf("[main]: Update player with method \"%s\" not allowed.\n", request->method);
  }

  else {
    struct httpserver_response not_found_response = {
      .client = client,
      .status = 404,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Length",
          .value = "0"
        }
      },
      .headers_length = 1
    };

    httpserver_send_response(&not_found_response);
  }

  return;

  bad_request: {
    printf("[main]: Bad request.\n");

    struct httpserver_response response = {
      .client = client,
      .status = 400,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Length",
          .value = "0"
        }
      },
      .headers_length = 1
    };

    httpserver_send_response(&response);

    return;
  }

  method_not_allowed: {
    struct httpserver_response response = {
      .client = client,
      .status = 405,
      .headers = (struct httpserver_header *) &(struct httpserver_header []) {
        {
          .key = "Content-Length",
          .value = "0"
        }
      },
      .headers_length = 1
    };

    httpserver_send_response(&response);

    return;
  }
}

int ws_callback(struct csocket_server_client *client, int socket_index, struct frequenc_ws_frame *ws_frame) {
  printf("[main]: WS message: %d\n", csocket_server_client_get_id(client));

  if (ws_frame->opcode == 8) {
    httpserver_disconnect_client(&server, client, socket_index);

    return 1;
  }

  printf("[main]: Socket: %d\n", csocket_server_client_get_id(client));
  printf("[main]: Opcode: %d\n", ws_frame->opcode);
  printf("[main]: FIN: %s\n", ws_frame->fin ? "true" : "false");
  printf("[main]: Length: %zu\n", ws_frame->payload_length);
  printf("[main]: Buffer: |%.*s|\n", (int)ws_frame->payload_length, ws_frame->buffer);

  return 0;
}

void disconnect_callback(struct csocket_server_client *client, int socket_index) {
  /* TODO: Add resuming mechanism; set client_auth->disconnected to true */
  char socket_str[4];
  snprintf(socket_str, sizeof(socket_str), "%d", csocket_server_client_get_id(client));

  char *session_id = httpserver_get_socket_data(&server, socket_index);

  if (session_id == NULL) return;

  struct tablec_bucket *session_bucket = tablec_get(&clients, session_id);

  if (session_bucket->value == NULL) {
    printf("[main]: Client disconnected not properly. Report it.\n - Reason: Can't find saved session_id on hashtable.\n - Socket: %d\n - Socket index: %d\n - Thread ID: %lu\n", csocket_server_client_get_id(client), socket_index, cthreads_thread_id(cthreads_thread_self()));

    exit(1);

    return;
  }

  struct client_authorization *session = session_bucket->value;

  cthreads_mutex_lock(&session->mutex);

  for (size_t i = 0; i < session->guilds.capacity; i++) {
    struct tablec_bucket *bucket = &session->guilds.buckets[i];

    if (bucket->key == NULL) continue;

    struct client_guild_information *guild_info = bucket->value;

    if (guild_info->vc_connection != NULL) {
      pdvoice_free(guild_info->vc_connection);
      guild_info->vc_connection->dead = 2;
      frequenc_unsafe_free(guild_info->vc_connection->guild_id);
      frequenc_unsafe_free(guild_info->vc_connection->bot_id);
      frequenc_unsafe_free(guild_info->vc_connection);

      guild_info->vc_connection = NULL;
    }

    frequenc_unsafe_free(guild_info->queued_url);
    frequenc_unsafe_free(guild_info->queued_track);
    guild_info->queued_url = NULL;
    guild_info->queued_track = NULL;

    if (guild_info->vc_info != NULL) {
      frequenc_unsafe_free(guild_info->vc_info->token);
      frequenc_unsafe_free(guild_info->vc_info->endpoint);
      frequenc_unsafe_free(guild_info->vc_info->session_id);
      frequenc_unsafe_free(guild_info->vc_info);

      guild_info->vc_info = NULL;
    }

    if (guild_info->event_target != NULL) {
      frequenc_unsafe_free(guild_info->event_target);

      guild_info->event_target = NULL;
    }

    frequenc_unsafe_free(bucket->key);
    frequenc_unsafe_free(bucket->value);
  }

  tablec_cleanup(&session->guilds);

  tablec_del(&clients, session_bucket->key);
  cthreads_mutex_unlock(&session->mutex);
  cthreads_mutex_destroy(&session->mutex);

  frequenc_unsafe_free(session->user_id);
  frequenc_unsafe_free(session);
  frequenc_unsafe_free(session_id);

  return;
}

void handle_sig_int(int signal) {
  (void) signal;

  printf("\n[main]: Stopping server. Checking the hashtable...\n");

  bool detected = false;
  for (size_t i = 0; i < clients.capacity; i++) {
    struct tablec_bucket bucket = clients.buckets[i];

    if (bucket.key == NULL) continue;

    struct client_authorization *client_auth = bucket.value;

    for (size_t j = 0; j < client_auth->guilds.capacity; j++) {
      struct tablec_bucket guild_bucket = client_auth->guilds.buckets[j];

      if (guild_bucket.key == NULL) continue;

      struct client_guild_information *guild_info = guild_bucket.value;

      if (guild_info->vc_connection != NULL) {
        pdvoice_free(guild_info->vc_connection);
        guild_info->vc_connection->dead = 2;
        frequenc_unsafe_free(guild_info->vc_connection->guild_id);
        frequenc_unsafe_free(guild_info->vc_connection->bot_id);
        frequenc_unsafe_free(guild_info->vc_connection);

        guild_info->vc_connection = NULL;
      }

      frequenc_unsafe_free(guild_info->queued_url);
      frequenc_unsafe_free(guild_info->queued_track);
      guild_info->queued_url = NULL;
      guild_info->queued_track = NULL;

      if (guild_info->vc_info != NULL) {
        frequenc_unsafe_free(guild_info->vc_info->token);
        frequenc_unsafe_free(guild_info->vc_info->endpoint);
        frequenc_unsafe_free(guild_info->vc_info->session_id);
        frequenc_unsafe_free(guild_info->vc_info);

        guild_info->vc_info = NULL;
      }

      if (guild_info->event_target != NULL) {
        frequenc_unsafe_free(guild_info->event_target);

        guild_info->event_target = NULL;
      }

      frequenc_unsafe_free(guild_bucket.key);
      frequenc_unsafe_free(guild_bucket.value);
    }

    printf("[main]: Found data in the hashtable.\n - Key: %s\n - Value: %p\n", bucket.key, bucket.value);

    frequenc_unsafe_free(client_auth->guilds.buckets);
    frequenc_unsafe_free(client_auth->user_id);

    frequenc_unsafe_free(bucket.key);
    frequenc_unsafe_free(bucket.value);

    detected = true;
  }

  if (!detected) printf("[main]: No data found in the hashtable.\n");
  else printf("[main]: Data found in the hashtable. If there weren't clients connected, please, contribute to the project and report that bug.\n");

  httpserver_stop_server(&server);
  tablec_cleanup(&clients);

  printf("[main]: Checking done. Server stopped. Goodbye.\n");
}

int main(void) {
  /* INFO: unbuffered so live logs reflect packet timing instead of flush batches. */
  setvbuf(stdout, NULL, _IONBF, 0);
  /* INFO: a dropping bot must not take the server with it. */
  signal(SIGPIPE, SIG_IGN);

  #if HARDCODED_SESSION_ID
    printf("[main]: Hardcoded session id macro found. ONLY use this for development. Do not connect more than one client with this macro enabled.\n");
  #endif

  #if !__linux__ && !_WIN32 && ALLOW_UNSECURE_RANDOM
    printf("[main]: Warning! Using unsecure random seed. If your system supports /dev/urandom, disable ALLOW_UNSECURE_RANDOM and compile again.\n");
  #endif

  signal(SIGINT, handle_sig_int);
  tablec_init(&clients, 2);

  httpserver_start_server(&server);

  httpserver_handle_request(&server, callback, ws_callback, disconnect_callback);
}

#ifdef _WIN32
  int APIENTRY WinMain(HINSTANCE h_instance, HINSTANCE h_prev_instance, LPSTR lp_cmd_line, int n_cmd_show) {
    (void) h_instance; (void) h_prev_instance; (void) lp_cmd_line; (void) n_cmd_show;

    /* INFO: Set stdout to unbuffered */
    setbuf(stdout, NULL);

    return main();
  }
#endif
