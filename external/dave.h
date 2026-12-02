/*
  PerformanC's DAVE: Discord Audio/Video E2EE session layer for C.

  License available on: licenses/performanc.license
*/

#ifndef DAVE_H
#define DAVE_H

#include <stddef.h>
#include <stdint.h>

#define DAVE_MAX_PROTOCOL_VERSION 1

#define DAVE_OP_PREPARE_TRANSITION 21
#define DAVE_OP_EXECUTE_TRANSITION 22
#define DAVE_OP_TRANSITION_READY 23
#define DAVE_OP_PREPARE_EPOCH 24
#define DAVE_OP_MLS_EXTERNAL_SENDER 25
#define DAVE_OP_MLS_KEY_PACKAGE 26
#define DAVE_OP_MLS_PROPOSALS 27
#define DAVE_OP_MLS_COMMIT_WELCOME 28
#define DAVE_OP_MLS_ANNOUNCE_COMMIT_TRANSITION 29
#define DAVE_OP_MLS_WELCOME 30
#define DAVE_OP_MLS_INVALID_COMMIT_WELCOME 31

struct dave_sender {
  void *user_data;
  int (*send_json)(void *user_data, char *body, size_t body_length);
  int (*send_binary)(void *user_data, uint8_t opcode, char *data, size_t data_length);
};

struct dave_session;

struct dave_session *dave_create(char *user_id, struct dave_sender *sender);

void dave_destroy(struct dave_session *session);


int dave_ready(struct dave_session *session);

int dave_has_channel(struct dave_session *session);


void dave_set_ssrc(struct dave_session *session, int ssrc);

void dave_set_channel(struct dave_session *session, char *channel_id);

int dave_encrypt_audio(struct dave_session *session, unsigned char *opus, size_t opus_length, unsigned char *output, size_t output_size);

int dave_heartbeat(struct dave_session *session, char *output, size_t output_size);

int dave_on_text(struct dave_session *session, char *body, size_t body_length);

int dave_on_binary(struct dave_session *session, char *data, size_t data_length);

#endif
