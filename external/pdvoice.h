#ifndef PDVOICE_H
#define PDVOICE_H

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
#endif

#include "cthreads.h"

#include "dave.h"
#include "httpclient.h"

struct pdvoice_ws_connection_info {
  char *token;
  char *endpoint;
  char *session_id;
};

#define PDVOICE_DISCORD_GW_VERSION 8

struct pdvoice_udp_connection_info {
  int ssrc;
  char *ip;
  int port;
  char mode[64];
  unsigned char secret_key[32];
  int has_secret;

  #ifdef _WIN32
    SOCKET socket;
  #else
    int socket;
  #endif
};

struct _pdvoice_udp_thread_data {
  struct pdvoice *connection;
  struct httpclient_response *client;
  int dead;
};

struct _pdvoice_hb_thread_data {
  struct pdvoice *connection;
  struct httpclient_response *client;
  int interval;
  int dead;
};

struct pdvoice_event_sender {
  void *user_data;
  int (*send)(void *user_data, char *json, size_t length);
};

struct frequenc_playback;

struct pdvoice {
  struct pdvoice_ws_connection_info *ws_connection_info;
  struct pdvoice_udp_connection_info *udp_connection_info;
  struct frequenc_playback *playback;
  struct pdvoice_event_sender event_sender;
  int has_event_sender;
  #ifdef _WIN32
    SOCKET udp_sender;
  #else
    int udp_sender;
  #endif
  struct sockaddr_in udp_destination;
  int udp_sender_ready;
  struct dave_session *dave;
  struct cthreads_thread ws_thread;
  struct cthreads_thread udp_thread;
  struct cthreads_thread hb_thread;
  int ws_thread_started;
  struct _pdvoice_udp_thread_data *udp_thread_data;
  struct _pdvoice_hb_thread_data *hb_thread_data;
  struct httpclient_response *httpclient;
  struct cthreads_mutex *mutex;
  struct cthreads_mutex *send_mutex;
  int hb_interval;
  int connecting;
  char *bot_id;
  char *guild_id;
  unsigned int transport_nonce;
  unsigned long long rtp_sent;
  unsigned int rtp_timestamp;
  unsigned short rtp_seq;
  char *pending_url;
  size_t pending_url_len;
  char *pending_track;
  char *pending_guild;
  int dead;
  int ws_connected;
};

void pdvoice_init(struct pdvoice *connection);

void pdvoice_update_state(struct pdvoice *connection, char *session_id);

void pdvoice_update_channel(struct pdvoice *connection, char *channel_id);

void pdvoice_update_server(struct pdvoice *connection, char *endpoint, char *token);

int pdvoice_connect(struct pdvoice *connection);

void pdvoice_disconnect(struct pdvoice *connection);

int pdvoice_play(struct pdvoice *connection, char *url, size_t url_len, char *guild_id, char *track_encoded, struct pdvoice_event_sender *sender);

void pdvoice_stop(struct pdvoice *connection);

void pdvoice_free(struct pdvoice *connection);

#endif
