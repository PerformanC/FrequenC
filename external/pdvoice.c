/*
  PerformanC's Discord Voice: Minimalistic Discord voice library for C.

  License available on: licenses/performanc.license
*/

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pjsonb.h"
#include "jsmn-find.h"

#include "httpclient.h"
#include "websocket.h"
#include "utils.h"
#include "playback.h"
#include "rtp.h"

/* mingw-64 requires winsock2.h to be included before windows.h */
#include "cthreads.h"

#include "pdvoice.h"

static int _pdvoice_send_json(void *user_data, char *body, size_t body_length) {
  struct pdvoice *connection = user_data;

  if (connection->httpclient == NULL || connection->send_mutex == NULL) return -1;

  cthreads_mutex_lock(connection->send_mutex);
  int status = frequenc_send_text_ws_client(connection->httpclient, body, body_length);
  cthreads_mutex_unlock(connection->send_mutex);

  return status;
}

static int _pdvoice_send_binary(void *user_data, uint8_t opcode, char *data, size_t data_length) {
  struct pdvoice *connection = user_data;

  if (connection->httpclient == NULL || connection->send_mutex == NULL) return -1;

  cthreads_mutex_lock(connection->send_mutex);
  int status = frequenc_send_binary_ws_client(connection->httpclient, opcode, data, data_length);
  cthreads_mutex_unlock(connection->send_mutex);
  printf("[pdvoice]: Sent binary op%u, %zu bytes: %d.\n", opcode, data_length, status);

  return status;
}

static int _pdvoice_send_rtp(void *user_data, char *header, char *media, size_t media_length) {
  struct pdvoice *connection = user_data;

  cthreads_mutex_lock(connection->mutex);

  if (connection->udp_connection_info == NULL || connection->udp_connection_info->has_secret == 0) {
    cthreads_mutex_unlock(connection->mutex);

    return -1;
  }

  size_t body_length = media_length;
  unsigned char sframe[2048];
  unsigned char *body = (unsigned char *)media;

  /* INFO: E2EE channels carry SFrame inside the RTP transport. Without MLS keys
             yet (or on plain AEAD channels) media goes out transport-only instead of
             being dropped, so audio starts immediately. */
  int length = 0;
  if (strcmp(connection->udp_connection_info->mode, RTP_MODE_AEAD) == 0 &&
    connection->dave != NULL && dave_ready(connection->dave) == 1) {
    length = dave_encrypt_audio(connection->dave, body, body_length, sframe, sizeof(sframe));
    if (length >= 0) {
      body = sframe;
      body_length = (size_t)length;
    }
  }

  unsigned char packet[2176];

  length = rtp_encrypt(connection->udp_connection_info->mode, connection->udp_connection_info->secret_key, connection->transport_nonce,
                       (unsigned char *)header, body, body_length, packet, sizeof(packet));
  connection->transport_nonce++;
  connection->rtp_sent++;
  if (connection->rtp_sent == 1 || connection->rtp_sent % 1000 == 0) {
    printf("[pdvoice]: Sent %llu rtp packets (sframe %d, nonce %u).\n",
      connection->rtp_sent, body == sframe ? 1 : 0, connection->transport_nonce);
  }

  /* INFO: Remember the last RTP sequence and timestamp so the next track on
             this session continues instead of resetting, which the receiver would
             drop as a backwards jump. */
  connection->rtp_seq = (unsigned short)(((unsigned char)header[2] << 8) | (unsigned char)header[3]);
  connection->rtp_timestamp = ((unsigned int)(unsigned char)header[4] << 24) | ((unsigned int)(unsigned char)header[5] << 16) |
                              ((unsigned int)(unsigned char)header[6] << 8) | (unsigned int)(unsigned char)header[7];

  cthreads_mutex_unlock(connection->mutex);

  if (length < 0) {
    printf("[pdvoice]: Failed to encrypt audio packet.\n");

    return -1;
  }

  socklen_t addr_len = sizeof(connection->udp_destination);

  #ifdef _WIN32
    long sent = sendto(connection->udp_sender, (char *)packet, (int)length, 0, (struct sockaddr *)&connection->udp_destination, addr_len);
    if (sent == SOCKET_ERROR) {
  #else
    long sent = sendto(connection->udp_sender, (char *)packet, length, 0, (struct sockaddr *)&connection->udp_destination, addr_len);
    if (sent == -1) {
  #endif
    printf("[pdvoice]: Failed to send audio packet.\n");

    return -1;
  }

  return 0;
}

static int _pdvoice_send_ws(void *user_data, char *json, size_t length) {
  struct pdvoice *connection = user_data;

  int status = -1;
  if (connection->httpclient == NULL || connection->send_mutex == NULL) return -1;

  cthreads_mutex_lock(connection->send_mutex);
  status = frequenc_send_text_ws_client(connection->httpclient, json, length);
  cthreads_mutex_unlock(connection->send_mutex);

  return status;
}

static int _pdvoice_send_event(void *user_data, char *json, size_t length) {
  struct pdvoice *connection = user_data;

  if (connection->has_event_sender == 0) return -1;

  return connection->event_sender.send(connection->event_sender.user_data, json, length);
}

static int _pdvoice_start_locked(struct pdvoice *connection, char *url, size_t url_len, char *guild_id, char *track_encoded, struct pdvoice_event_sender *sender) {
  if (strcmp(connection->udp_connection_info->mode, RTP_MODE_AEAD) != 0 && strcmp(connection->udp_connection_info->mode, RTP_MODE_XCHACHA) != 0) {
    printf("[pdvoice]: Unsupported voice encryption mode: %s.\n", connection->udp_connection_info->mode);

    return -1;
  }

  if (connection->playback != NULL) {
    struct frequenc_playback *old = connection->playback;
    connection->playback = NULL;

    cthreads_mutex_unlock(connection->mutex);
    frequenc_playback_destroy(old);
    cthreads_mutex_lock(connection->mutex);
  }

  if (connection->udp_sender_ready == 0) {
    #ifdef _WIN32
      connection->udp_sender = socket(AF_INET, SOCK_DGRAM, 0);
      if (connection->udp_sender == INVALID_SOCKET) {
    #else
      connection->udp_sender = socket(AF_INET, SOCK_DGRAM, 0);
      if (connection->udp_sender == -1) {
    #endif
      printf("[pdvoice]: Failed to create audio UDP socket.\n");

      return -1;
    }

    connection->udp_destination.sin_family = AF_INET;
    connection->udp_destination.sin_port = htons(connection->udp_connection_info->port);
    connection->udp_destination.sin_addr.s_addr = inet_addr(connection->udp_connection_info->ip);

    connection->udp_sender_ready = 1;
  }

  connection->event_sender = *sender;
  connection->has_event_sender = 1;

  struct frequenc_playback_callbacks callbacks = {
    .user_data = connection,
    .send_rtp = _pdvoice_send_rtp,
    .send_ws = _pdvoice_send_ws,
    .send_event = _pdvoice_send_event
  };

  connection->playback = frequenc_playback_start(url, url_len, guild_id, track_encoded, connection->udp_connection_info->ssrc,
                                                 connection->rtp_seq, connection->rtp_timestamp, &callbacks);

  return 0;
}

int pdvoice_play(struct pdvoice *connection, char *url, size_t url_len, char *guild_id, char *track_encoded, struct pdvoice_event_sender *sender) {
  if (connection->mutex == NULL) return -1;

  cthreads_mutex_lock(connection->mutex);

  /* INFO: tracks arriving before UDP is ready wait here instead of failing. */
  if (connection->udp_connection_info == NULL || connection->udp_connection_info->has_secret == 0) {
    frequenc_unsafe_free(connection->pending_url);
    frequenc_unsafe_free(connection->pending_track);
    frequenc_unsafe_free(connection->pending_guild);
    connection->pending_url = frequenc_strdup(url, url_len);
    connection->pending_url_len = url_len;
    connection->pending_track = frequenc_strdup(track_encoded, 0);
    connection->pending_guild = frequenc_strdup(guild_id, 0);
    connection->event_sender = *sender;
    connection->has_event_sender = 1;
    cthreads_mutex_unlock(connection->mutex);

    printf("[pdvoice]: Voice UDP is not ready, queued play until it is.\n");

    return 0;
  }

  int status = _pdvoice_start_locked(connection, url, url_len, guild_id, track_encoded, sender);

  cthreads_mutex_unlock(connection->mutex);

  return status;
}

void pdvoice_stop(struct pdvoice *connection) {
  struct frequenc_playback *old = NULL;
  if (connection->mutex == NULL) return;
  cthreads_mutex_lock(connection->mutex);

  old = connection->playback;
  connection->playback = NULL;

  cthreads_mutex_unlock(connection->mutex);

  frequenc_playback_destroy(old);
}

void pdvoice_init(struct pdvoice *connection) {
  connection->ws_connection_info = frequenc_safe_malloc(sizeof(struct pdvoice_ws_connection_info));
  connection->ws_connection_info->token = NULL;
  connection->ws_connection_info->endpoint = NULL;
  connection->ws_connection_info->session_id = NULL;

  connection->playback = NULL;

  connection->has_event_sender = 0;
  connection->udp_sender_ready = 0;

  struct dave_sender sender = {
    .user_data = connection,
    .send_json = _pdvoice_send_json,
    .send_binary = _pdvoice_send_binary
  };
  connection->dave = dave_create(connection->bot_id, &sender);

  connection->transport_nonce = 0;

  connection->rtp_sent = 0;
  connection->rtp_timestamp = 0;
  connection->rtp_seq = 0;

  connection->pending_url = NULL;
  connection->pending_url_len = 0;
  connection->pending_track = NULL;
  connection->pending_guild = NULL;

  connection->dead = 0;
  connection->httpclient = NULL;
  connection->ws_connected = 0;

  connection->udp_connection_info = NULL;
  connection->udp_thread_data = NULL;

  connection->hb_thread_data = NULL;

  connection->mutex = frequenc_safe_malloc(sizeof(struct cthreads_mutex));
  cthreads_mutex_init(connection->mutex, NULL);
  connection->send_mutex = frequenc_safe_malloc(sizeof(struct cthreads_mutex));
  cthreads_mutex_init(connection->send_mutex, NULL);

  connection->hb_interval = 0;

  connection->connecting = 0;

  connection->ws_thread_started = 0;
}

void pdvoice_update_state(struct pdvoice *connection, char *session_id) {
  if (connection->mutex == NULL) return;

  cthreads_mutex_lock(connection->mutex);

  frequenc_unsafe_free(connection->ws_connection_info->session_id);
  connection->ws_connection_info->session_id = frequenc_strdup(session_id, 0);
  cthreads_mutex_unlock(connection->mutex);
}

void pdvoice_update_channel(struct pdvoice *connection, char *channel_id) {
  if (connection->mutex == NULL) return;

  cthreads_mutex_lock(connection->mutex);
  dave_set_channel(connection->dave, channel_id);
  cthreads_mutex_unlock(connection->mutex);
}

void pdvoice_update_server(struct pdvoice *connection, char *endpoint, char *token) {
  if (connection->mutex == NULL) return;

  cthreads_mutex_lock(connection->mutex);

  frequenc_unsafe_free(connection->ws_connection_info->endpoint);
  frequenc_unsafe_free(connection->ws_connection_info->token);
  connection->ws_connection_info->endpoint = frequenc_strdup(endpoint, 0);
  connection->ws_connection_info->token = frequenc_strdup(token, 0);
  cthreads_mutex_unlock(connection->mutex);
}

static void _pdvoice_on_connect(struct httpclient_response *client, void *user_data) {
  struct pdvoice *connection = user_data;

  /* INFO: a replaced connection must not identify, its fields are gone. */
  if (connection->dead != 0) return;
  if (connection->guild_id == NULL || connection->bot_id == NULL ||
      connection->ws_connection_info == NULL || connection->ws_connection_info->token == NULL ||
      connection->ws_connection_info->session_id == NULL) return;

  struct pjsonb jsonb;
  pjsonb_init(&jsonb, PJSONB_OBJECT);

  pjsonb_set_int(&jsonb, "op", 0);

  cthreads_mutex_lock(connection->mutex);

  pjsonb_enter_object(&jsonb, "d");
  pjsonb_set_string(&jsonb, "server_id", connection->guild_id, strlen(connection->guild_id));
  pjsonb_set_string(&jsonb, "user_id", connection->bot_id, strlen(connection->bot_id));
  pjsonb_set_string(&jsonb, "token", connection->ws_connection_info->token, strlen(connection->ws_connection_info->token));
  pjsonb_set_string(&jsonb, "session_id", connection->ws_connection_info->session_id, strlen(connection->ws_connection_info->session_id));
  pjsonb_set_int(&jsonb, "max_dave_protocol_version", dave_has_channel(connection->dave) == 1 ? DAVE_MAX_PROTOCOL_VERSION : 0);
  pjsonb_leave_object(&jsonb);

  cthreads_mutex_unlock(connection->mutex);

  pjsonb_end(&jsonb);

  cthreads_mutex_lock(connection->send_mutex);
  frequenc_send_text_ws_client(client, jsonb.string, (size_t)jsonb.position);
  cthreads_mutex_unlock(connection->send_mutex);

  pjsonb_free(&jsonb);
}

static void _pdvoice_on_close(struct httpclient_response *client, struct frequenc_ws_frame *message, void *user_data) {
  (void) client;

  struct pdvoice *connection = user_data;

  printf("[pdvoice]: Connection with Discord voice gateway has been closed: %d\n", message->close_code);

  /* INFO: dead 2 means main already destroyed the shell, dead 1 means a replace
             dropped it and this handler owns the final free. */
  if (connection->dead == 2) return;

  int retired = connection->dead;
  pdvoice_free(connection);
  if (retired == 1) {
    frequenc_unsafe_free(connection->guild_id);
    frequenc_unsafe_free(connection->bot_id);
    frequenc_unsafe_free(connection);
  }
}

/* INFO: the receive timeout only wakes the loop so it can observe the dead flag. */
static int _pdvoice_udp_timeout(void) {
  #ifdef _WIN32
    int error = WSAGetLastError();

    return error == WSAETIMEDOUT || error == WSAEWOULDBLOCK;
  #else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
  #endif
}

/* INFO: the thread owns the UDP socket, every exit has to release it. */
#ifdef _WIN32
  static void _pdvoice_udp_release(SOCKET socket) {
    closesocket(socket);
  }
#else
  static void _pdvoice_udp_release(int socket) {
    close(socket);
  }
#endif

static void *_pdvoice_udp(void *data) {
  struct _pdvoice_udp_thread_data *thread_data = data;

  #ifdef _WIN32
    SOCKET udp_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_socket == INVALID_SOCKET) {
      printf("[pdvoice]: Failed to create UDP socket. Check your firewall.\n");

      return NULL;
    }
  #else
    int udp_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp_socket == -1) {
      printf("[pdvoice]: Failed to create UDP socket. Check your firewall.\n");

      return NULL;
    }

    /* INFO: join on free must not hang, wake the recv loop every second. */
    struct timeval udp_timeout = {
      .tv_sec = 1,
      .tv_usec = 0
    };
    setsockopt(udp_socket, SOL_SOCKET, SO_RCVTIMEO, &udp_timeout, sizeof(udp_timeout));
  #endif

  #ifdef _WIN32
    BOOL enable = 1;
    if (setsockopt(udp_socket, SOL_SOCKET, SO_REUSEADDR, (const char *)&enable, sizeof(BOOL)) == -1) {
      printf("[pdvoice]: Failed to set UDP socket options.\n");

      _pdvoice_udp_release(udp_socket);

      return NULL;
    }
  #else
    int enable = 1;
    if (setsockopt(udp_socket, SOL_SOCKET, SO_REUSEADDR, &enable, sizeof(int)) == -1) {
      printf("[pdvoice]: Failed to set UDP socket options.\n");

      _pdvoice_udp_release(udp_socket);

      return NULL;
    }
  #endif

  struct sockaddr_in udp_server;
  udp_server.sin_family = AF_INET;
  udp_server.sin_addr = (struct in_addr){
    INADDR_ANY
  };
  cthreads_mutex_lock(thread_data->connection->mutex);
  if (thread_data->dead != 0 || thread_data->connection->udp_connection_info == NULL) {
    cthreads_mutex_unlock(thread_data->connection->mutex);

    _pdvoice_udp_release(udp_socket);

    return NULL;
  }

  udp_server.sin_port = htons(thread_data->connection->udp_connection_info->port);

  cthreads_mutex_unlock(thread_data->connection->mutex);

  if (bind(udp_socket, (struct sockaddr *)&udp_server, sizeof(udp_server)) == -1) {
    printf("[pdvoice]: Failed to bind UDP socket.\n");

    _pdvoice_udp_release(udp_socket);

    return NULL;
  }

  unsigned char discovery_buffer[74];

  #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    discovery_buffer[0] = 1 >> 8;
    discovery_buffer[1] = 1 & 0xFF;
  #else
    discovery_buffer[0] = 1 & 0xFF;
    discovery_buffer[1] = 1 >> 8;
  #endif

  #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    discovery_buffer[2] = 70 >> 8;
    discovery_buffer[3] = 70 & 0xFF;
  #else
    discovery_buffer[2] = 70 & 0xFF;
    discovery_buffer[3] = 70 >> 8;
  #endif

  cthreads_mutex_lock(thread_data->connection->mutex);

  #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    discovery_buffer[4] = thread_data->connection->udp_connection_info->ssrc >> 24;
    discovery_buffer[5] = thread_data->connection->udp_connection_info->ssrc >> 16;
    discovery_buffer[6] = thread_data->connection->udp_connection_info->ssrc >> 8;
    discovery_buffer[7] = thread_data->connection->udp_connection_info->ssrc & 0xFF;
  #else
    discovery_buffer[4] = thread_data->connection->udp_connection_info->ssrc & 0xFF;
    discovery_buffer[5] = thread_data->connection->udp_connection_info->ssrc >> 8;
    discovery_buffer[6] = thread_data->connection->udp_connection_info->ssrc >> 16;
    discovery_buffer[7] = thread_data->connection->udp_connection_info->ssrc >> 24;
  #endif

  struct sockaddr_in destination;
  destination.sin_family = AF_INET;
  destination.sin_port = htons(thread_data->connection->udp_connection_info->port);
  destination.sin_addr.s_addr = inet_addr(thread_data->connection->udp_connection_info->ip);

  cthreads_mutex_unlock(thread_data->connection->mutex);

  #ifdef _WIN32
    long sent = sendto(udp_socket, (const char *)discovery_buffer, sizeof(discovery_buffer), 0, (struct sockaddr *)&destination, sizeof(destination));
  #else
    long sent = sendto(udp_socket, discovery_buffer, sizeof(discovery_buffer), 0, (struct sockaddr *)&destination, sizeof(destination));
  #endif
  if (sent == -1) {
    perror("[pdvoice]: Failed to send discovery packet to UDP socket");

    _pdvoice_udp_release(udp_socket);

    return NULL;
  }

  char buffer[2048];
  struct sockaddr_in udp_client;
  socklen_t udp_client_length = sizeof(udp_client);

  long received = recvfrom(udp_socket, buffer, sizeof(buffer), 0, (struct sockaddr *)&udp_client, &udp_client_length);
  while (received == -1 && _pdvoice_udp_timeout() != 0) {
    if (thread_data->dead != 0) {
      _pdvoice_udp_release(udp_socket);

      return NULL;
    }

    received = recvfrom(udp_socket, buffer, sizeof(buffer), 0, (struct sockaddr *)&udp_client, &udp_client_length);
  }

  if (received == -1) {
    perror("[pdvoice]: Failed to receive from UDP socket");

    _pdvoice_udp_release(udp_socket);

    return NULL;
  }

  #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t *type_ptr = (uint8_t *)&buffer[0];
    int type = (type_ptr[0] << 8) | type_ptr[1];
  #else
    uint8_t *type_ptr = (uint8_t *)&buffer[1];
    int type = (type_ptr[1] << 8) | type_ptr[0];
  #endif

  if (type != 2) {
    printf("[pdvoice]: Received an invalid packet from UDP socket.\n");

    _pdvoice_udp_release(udp_socket);

    return NULL;
  }

  /* INFO: IPv4 text is 15 bytes at most, plus the terminator. */
  char ip[17];
  frequenc_fast_copy(buffer + 8, ip, 16);

  #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint8_t *port_ptr = (uint8_t *)&buffer[received - 2];
    int port = (port_ptr[0] << 8) | port_ptr[1];
  #else
    uint8_t *port_ptr = (uint8_t *)&buffer[received - 1];
    int port = (port_ptr[1] << 8) | port_ptr[0];
  #endif

  printf("[pdvoice]: Realized IP discovery: %.*s.xxx:%d\n", 6, ip, port);

  char mode[64];

  cthreads_mutex_lock(thread_data->connection->mutex);
  frequenc_fast_copy(thread_data->connection->udp_connection_info->mode, mode, strlen(thread_data->connection->udp_connection_info->mode));
  cthreads_mutex_unlock(thread_data->connection->mutex);

  int buffer_length = snprintf(buffer, sizeof(buffer), "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{\"address\":\"%s\",\"port\":%d,\"mode\":\"%s\"}}}", ip, port, mode);

  cthreads_mutex_lock(thread_data->connection->mutex);
  cthreads_mutex_lock(thread_data->connection->send_mutex);

  frequenc_send_text_ws_client(thread_data->client, buffer, (size_t)buffer_length);

  cthreads_mutex_unlock(thread_data->connection->send_mutex);
  cthreads_mutex_unlock(thread_data->connection->mutex);

  while (thread_data->dead == 0) {
    received = recvfrom(udp_socket, buffer, sizeof(buffer), 0, (struct sockaddr *)&udp_client, &udp_client_length);
    if (received == -1) {
      if (_pdvoice_udp_timeout() != 0) continue;

      perror("[pdvoice]: Failed to receive from UDP socket");

      _pdvoice_udp_release(udp_socket);

      return NULL;
    }

    printf("[pdvoice]: Received data from UDP server with Discord.\n");
  }

  _pdvoice_udp_release(udp_socket);

  return NULL;
}

static void *_pdvoice_hb_interval(void *data) {
  struct _pdvoice_hb_thread_data *thread_data = data;

  char buffer[96];

  /* INFO: the gateway times out fast, heartbeat once before waiting. */
  cthreads_mutex_lock(thread_data->connection->mutex);
  if (thread_data->dead == 0) {
    cthreads_mutex_lock(thread_data->connection->send_mutex);
    if (thread_data->connection->dave != NULL) {
      dave_heartbeat(thread_data->connection->dave, buffer, sizeof(buffer));
      frequenc_send_text_ws_client(thread_data->client, buffer, strlen(buffer));
    }
    cthreads_mutex_unlock(thread_data->connection->send_mutex);
  }
  cthreads_mutex_unlock(thread_data->connection->mutex);

  while (1) {
    int waited = 0;
    while (waited < thread_data->interval) {
      frequenc_sleep(1000);
      waited += 1000;
      if (thread_data->dead != 0) return NULL;
    }

    cthreads_mutex_lock(thread_data->connection->mutex);
    if (thread_data->dead != 0) {
      cthreads_mutex_unlock(thread_data->connection->mutex);

      return NULL;
    }

    cthreads_mutex_lock(thread_data->connection->send_mutex);
    if (thread_data->connection->dave != NULL) {
      dave_heartbeat(thread_data->connection->dave, buffer, sizeof(buffer));
      frequenc_send_text_ws_client(thread_data->client, buffer, strlen(buffer));
    }
    cthreads_mutex_unlock(thread_data->connection->send_mutex);

    cthreads_mutex_unlock(thread_data->connection->mutex);
  }

  return NULL;
}

static void _pdvoice_on_message(struct httpclient_response *client, struct frequenc_ws_frame *message, void *user_data) {
  struct pdvoice *connection = user_data;

  /* INFO: control frames can arrive as binary, sniff JSON first like the reference. */
  if (message->opcode == 2 && (message->payload_length == 0 || (message->buffer[0] != '{' && message->buffer[0] != '['))) {
    cthreads_mutex_lock(connection->mutex);
    dave_on_binary(connection->dave, message->buffer, message->payload_length);
    cthreads_mutex_unlock(connection->mutex);

    return;
  }

  printf("[pdvoice]: Received message from Discord voice gateway: %.*s\n", (int)message->payload_length, message->buffer);

  cthreads_mutex_lock(connection->mutex);
  if (dave_on_text(connection->dave, message->buffer, message->payload_length) == 0) {
    cthreads_mutex_unlock(connection->mutex);

    return;
  }
  cthreads_mutex_unlock(connection->mutex);

  jsmn_parser parser;
  jsmntok_t *tokens = NULL;
  unsigned num_tokens = 0;

  jsmn_init(&parser);
  int r = jsmn_parse_auto(&parser, message->buffer, message->payload_length, &tokens, &num_tokens);
  if (r <= 0) {
    free(tokens);

    printf("[pdvoice]: Failed to parse JSON: %d\n", r);

    goto bad_request;
  }

  jsmnf_loader loader;
  jsmnf_pair *pairs = NULL;
  unsigned num_pairs = 0;

  jsmnf_init(&loader);
  r = jsmnf_load_auto(&loader, message->buffer, tokens, num_tokens, &pairs, &num_pairs);
  if (r <= 0) {
    free(tokens);
    free(pairs);
    
    printf("[pdvoice]: Failed to load JSON: %d\n", r);

    goto bad_request;
  }

  jsmnf_pair *op_pair = jsmnf_find(pairs, message->buffer, "op", sizeof("op") - 1);

  char op_str[4];
  frequenc_fast_copy(message->buffer + op_pair->v.pos, op_str, op_pair->v.len);

  int op = atoi(op_str);

  switch (op) {
    case 2: {
      cthreads_mutex_lock(connection->mutex);

      connection->udp_connection_info = frequenc_safe_malloc(sizeof(struct pdvoice_udp_connection_info));

      char *path[] = { "d", "ssrc", NULL };
      jsmnf_pair *ssrc_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

      char ssrc[32];
      frequenc_fast_copy(message->buffer + ssrc_pair->v.pos, ssrc, ssrc_pair->v.len);

      connection->udp_connection_info->ssrc = atoi(ssrc);
      connection->rtp_timestamp = 0;
      connection->rtp_seq = 0;
      dave_set_ssrc(connection->dave, connection->udp_connection_info->ssrc);

      path[1] = "ip";
      jsmnf_pair *ip_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

      connection->udp_connection_info->ip = malloc(ip_pair->v.len + 1);
      frequenc_fast_copy(message->buffer + ip_pair->v.pos, connection->udp_connection_info->ip, ip_pair->v.len);

      path[1] = "port";
      jsmnf_pair *port_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

      char port[8];
      frequenc_fast_copy(message->buffer + port_pair->v.pos, port, port_pair->v.len);

      connection->udp_connection_info->port = atoi(port);

      path[1] = "modes";
      jsmnf_pair *modes_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

      /* INFO: lite modes are discontinued, only use a mode the gateway offers. */
      connection->udp_connection_info->mode[0] = '\0';

      int modes = 0;
      while (modes_pair != NULL && modes < modes_pair->size) {
        jsmnf_pair *f = &modes_pair->fields[modes];
        if (f->v.len == sizeof(RTP_MODE_AEAD) - 1 && strncmp(message->buffer + f->v.pos, RTP_MODE_AEAD, f->v.len) == 0) {
          frequenc_fast_copy(RTP_MODE_AEAD, connection->udp_connection_info->mode, sizeof(RTP_MODE_AEAD) - 1);

          break;
        }

        if (f->v.len == sizeof(RTP_MODE_XCHACHA) - 1 && strncmp(message->buffer + f->v.pos, RTP_MODE_XCHACHA, f->v.len) == 0) {
          frequenc_fast_copy(RTP_MODE_XCHACHA, connection->udp_connection_info->mode, sizeof(RTP_MODE_XCHACHA) - 1);
        }

        modes++;
      }

      if (connection->udp_connection_info->mode[0] == '\0') {
        printf("[pdvoice]: No supported encryption mode offered.\n");

        cthreads_mutex_unlock(connection->mutex);

        goto bad_request;
      }

      printf("[pdvoice]: Transport mode: %s.\n", connection->udp_connection_info->mode);

      struct cthreads_args args;

      connection->udp_thread_data = frequenc_safe_malloc(sizeof(struct _pdvoice_udp_thread_data));
      connection->udp_thread_data->connection = connection;
      connection->udp_thread_data->client = client;
      connection->udp_thread_data->dead = 0;

      cthreads_thread_create(&connection->udp_thread, NULL, _pdvoice_udp, connection->udp_thread_data, &args);

      cthreads_mutex_unlock(connection->mutex);

      break;
    }
    case 4: {
      cthreads_mutex_lock(connection->mutex);

      if (connection->udp_connection_info != NULL) {
        char *path[] = { "d", "mode", NULL };
        jsmnf_pair *mode_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

        if (mode_pair != NULL && mode_pair->v.len < sizeof(connection->udp_connection_info->mode)) {
          frequenc_fast_copy(message->buffer + mode_pair->v.pos, connection->udp_connection_info->mode, mode_pair->v.len);
        }

        path[1] = "secret_key";
        jsmnf_pair *secret_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

        if (secret_pair != NULL && secret_pair->size == 32) {
          unsigned int i = 0;
          while (i < 32) {
            char num[4];
            if (secret_pair->fields[i].v.len >= sizeof(num)) break;

            frequenc_fast_copy(message->buffer + secret_pair->fields[i].v.pos, num, secret_pair->fields[i].v.len);

            connection->udp_connection_info->secret_key[i] = (unsigned char)(atoi(num) & 0xFF);

            i++;
          }

          if (i == 32) {
            connection->udp_connection_info->has_secret = 1;

            printf("[pdvoice]: Voice session ready (mode %s).\n", connection->udp_connection_info->mode);

            if (connection->pending_url != NULL) {
              printf("[pdvoice]: Starting queued play.\n");
              _pdvoice_start_locked(connection, connection->pending_url, connection->pending_url_len,
                                    connection->pending_guild, connection->pending_track, &connection->event_sender);
              frequenc_unsafe_free(connection->pending_url);
              frequenc_unsafe_free(connection->pending_track);
              frequenc_unsafe_free(connection->pending_guild);
              connection->pending_url = NULL;
              connection->pending_url_len = 0;
              connection->pending_track = NULL;
              connection->pending_guild = NULL;
            }
          }
        }
      }

      cthreads_mutex_unlock(connection->mutex);

      break;
    }
    case 8: {
      char *path[] = { "d", "heartbeat_interval", NULL };
      jsmnf_pair *interval_pair = jsmnf_find_path(pairs, message->buffer, path, 2);

      char interval[32];
      frequenc_fast_copy(message->buffer + interval_pair->v.pos, interval, interval_pair->v.len);

      cthreads_mutex_lock(connection->mutex);
      connection->hb_interval = atoi(interval);
      if (connection->hb_interval > 0 && connection->hb_thread_data == NULL) {
        struct cthreads_args hb_args;
        connection->hb_thread_data = frequenc_safe_malloc(sizeof(struct _pdvoice_hb_thread_data));
        connection->hb_thread_data->connection = connection;
        connection->hb_thread_data->client = client;
        connection->hb_thread_data->interval = connection->hb_interval;
        connection->hb_thread_data->dead = 0;

        cthreads_thread_create(&connection->hb_thread, NULL, _pdvoice_hb_interval, connection->hb_thread_data, &hb_args);
      }
      cthreads_mutex_unlock(connection->mutex);

      break;
    }
  }

  free(tokens);
  free(pairs);

  return;

  bad_request: {
    printf("[pdvoice]: Discord sent a bad request.\n");

    return;
  }
}

static void *_pdvoice_connect(void *data) {
  struct pdvoice *connection = data;

  char path[4 + 1 + 1];
  snprintf(path, sizeof(path), "/?v=%d", PDVOICE_DISCORD_GW_VERSION);

  int port = 443;
  int i = 0;
  while (connection->ws_connection_info->endpoint[i] != '\0') {
    if (connection->ws_connection_info->endpoint[i] == ':') {
      connection->ws_connection_info->endpoint[i] = '\0';
      port = atoi(connection->ws_connection_info->endpoint + i + 1);

      break;
    }

    i++;
  }

  struct httpclient_request_params params = {
    .host = connection->ws_connection_info->endpoint,
    .port = (unsigned short)port,
    .secure = true,
    .path = path,
    .method = "GET",
    .headers = (struct httpparser_header[4 + 1]) {
      {
        .key = "User-Agent",
        .value = "DiscordBot (https://github.com/PerformanC/FrequenC, 1.0.0)"
      }
    },
    .headers_length = 1,
    .body = NULL
  };

  struct frequenc_ws_cbs cbs = {
    .user_data = connection,
    .on_connect = _pdvoice_on_connect,
    .on_close = _pdvoice_on_close,
    .on_message = _pdvoice_on_message
  };

  connection->httpclient = frequenc_safe_malloc(sizeof(struct httpclient_response));
  memset(connection->httpclient, 0, sizeof(struct httpclient_response));
  printf("[pdvoice]: Connecting to Discord voice gateway at %s.\n", connection->ws_connection_info->endpoint);
  if (frequenc_connect_ws_client(&params, connection->httpclient, &cbs) == -1) {
    printf("[pdvoice]: Failed to connect to Discord voice gateway.\n");

    return NULL;
  }
  /* INFO: a replace may have retired this connection while it connected. */
  if (connection->dead != 0) {
    printf("[pdvoice]: Voice connection was retired, closing it.\n");

    httpclient_shutdown(connection->httpclient);
    free(connection->httpclient);
    connection->httpclient = NULL;

    return NULL;
  }
  connection->ws_connected = 1;
  printf("[pdvoice]: Voice gateway websocket connected.\n");

  return NULL;
}

int pdvoice_connect(struct pdvoice *connection) {
  struct cthreads_args args;

  cthreads_mutex_lock(connection->mutex);
  connection->connecting = 1;
  cthreads_mutex_unlock(connection->mutex);
  cthreads_thread_create(&connection->ws_thread, NULL, _pdvoice_connect, connection, &args);
  connection->ws_thread_started = 1;

  return 0;
}

void pdvoice_disconnect(struct pdvoice *connection) {
  if (connection->mutex == NULL) return;

  cthreads_mutex_lock(connection->mutex);
  if (connection->httpclient != NULL && connection->ws_connected != 0) {
    connection->ws_connected = 0;
    httpclient_shutdown(connection->httpclient);
  }
  cthreads_mutex_unlock(connection->mutex);
}

void pdvoice_free(struct pdvoice *connection) {
  if (connection->mutex == NULL) return;

  printf("[pdvoice]: Freeing voice connection %p.\n", (void *)connection);

  /* INFO: spin briefly instead of trylock, a half-freed connection is worse than a short wait. */
  int waits = 0;
  while (cthreads_mutex_trylock(connection->mutex) == -1) {
    if (++waits >= 1000) {
      printf("[pdvoice]: Failed to lock mutex.\n");

      return;
    }

    frequenc_sleep(1);
  }

  connection->connecting = 0;
  if (connection->udp_thread_data) {
    connection->udp_thread_data->dead = 1;
    cthreads_mutex_unlock(connection->mutex);
    cthreads_thread_join(connection->udp_thread, NULL);
    cthreads_mutex_lock(connection->mutex);

    free(connection->udp_thread_data);
    connection->udp_thread_data = NULL;
  }

  if (connection->hb_thread_data) {
    connection->hb_thread_data->dead = 1;
    cthreads_mutex_unlock(connection->mutex);
    cthreads_thread_join(connection->hb_thread, NULL);
    cthreads_mutex_lock(connection->mutex);

    free(connection->hb_thread_data);
    connection->hb_thread_data = NULL;
  }

  /* INFO: closing the gateway socket retires its reader, which has to stop
             before the encryption state and the client it uses are freed. */
  if (connection->httpclient != NULL) {
    httpclient_shutdown(connection->httpclient);
    connection->ws_connected = 0;
  }

  if (connection->ws_thread_started != 0) {
    cthreads_mutex_unlock(connection->mutex);
    cthreads_thread_join(connection->ws_thread, NULL);
    cthreads_mutex_lock(connection->mutex);

    connection->ws_thread_started = 0;
  }

  if (connection->ws_connection_info != NULL) {
    frequenc_unsafe_free(connection->ws_connection_info->endpoint);
    frequenc_unsafe_free(connection->ws_connection_info->token);
    frequenc_unsafe_free(connection->ws_connection_info->session_id);
    free(connection->ws_connection_info);
    connection->ws_connection_info = NULL;
  }

  /* INFO: the stream encrypts through the session, so it stops first. */
  struct frequenc_playback *old = connection->playback;
  connection->playback = NULL;
  cthreads_mutex_unlock(connection->mutex);
  frequenc_playback_destroy(old);
  cthreads_mutex_lock(connection->mutex);

  if (connection->dave != NULL) {
    dave_destroy(connection->dave);
    connection->dave = NULL;
  }

  if (connection->udp_sender_ready != 0) {
    #ifdef _WIN32
      closesocket(connection->udp_sender);
    #else
      close(connection->udp_sender);
    #endif
    connection->udp_sender_ready = 0;
  }

  frequenc_unsafe_free(connection->pending_url);
  frequenc_unsafe_free(connection->pending_track);
  frequenc_unsafe_free(connection->pending_guild);

  connection->pending_url = NULL;
  connection->pending_track = NULL;
  connection->pending_guild = NULL;

  if (connection->udp_connection_info != NULL) {
    frequenc_safe_free(connection->udp_connection_info->ip);

    free(connection->udp_connection_info);
    connection->udp_connection_info = NULL;
  }

  if (connection->httpclient != NULL) {
    if (connection->ws_connected != 0) httpclient_shutdown(connection->httpclient);

    free(connection->httpclient);
    connection->httpclient = NULL;
  }

  /* TODO: add close for the websocket */

  cthreads_mutex_unlock(connection->mutex);
  cthreads_mutex_destroy(connection->mutex);
  frequenc_safe_free(connection->mutex);
  connection->mutex = NULL;
  if (connection->send_mutex != NULL) {
    cthreads_mutex_destroy(connection->send_mutex);
    frequenc_safe_free(connection->send_mutex);
    connection->send_mutex = NULL;
  }
  connection->dead = 1;

  printf("[pdvoice]: Voice connection freed.\n");
}
