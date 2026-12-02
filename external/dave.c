/*
  PerformanC's DAVE: Discord Audio/Video E2EE session layer for C.

  Owns versions, transitions, epochs and frame checks per daveprotocol.com.
  MLS grouping and media keys come from libdave's C API (external/libdave).
  Not thread-safe, the caller serializes.

  License available on: licenses/performanc.license
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define JSMN_HEADER
#define JSMN_STRICT
#include "jsmn.h"
#include "jsmn-find.h"
#include "dave/dave.h"

#include "utils.h"

#include "dave.h"

#define DAVE_MAX_TRANSITIONS 8
#define DAVE_MAX_PROPOSALS 50
#define DAVE_MAX_USERS 128
#define DAVE_PASS_SECS 10
#define DAVE_MAX_PENDING 65536

struct dave_transition {
  unsigned id;
  int version;
};

struct dave_session {
  unsigned long long user_id;
  unsigned long long channel_id;
  struct dave_sender sender;
  int version;
  int last_seq;
  struct dave_transition transitions[DAVE_MAX_TRANSITIONS];
  int transition_count;
  unsigned long long users[DAVE_MAX_USERS];
  int user_count;
  time_t pass_until;
  DAVESessionHandle mls;
  DAVEEncryptorHandle encryptor;
  DAVEKeyRatchetHandle ratchet;
  int mls_inited;
  int ssrc;
  int ssrc_set;
  unsigned char *pending_ext;
  size_t pending_ext_len;
  unsigned char *pending_props[DAVE_MAX_PROPOSALS];
  size_t pending_props_len[DAVE_MAX_PROPOSALS];
  int pending_props_count;
  unsigned char *kp_cache;
  size_t kp_cache_len;
  int reiniting;
};

static void _dave_key_package(struct dave_session *session);
static void _dave_clear_proposals(struct dave_session *session);
static void _dave_queue_proposals(struct dave_session *session, unsigned char *payload, size_t payload_length);

static void _dave_mls_fail(const char *source, const char *reason, void *user_data) {
  (void)user_data;

  printf("[dave]: MLS failure in %s: %s\n", source, reason);
}

struct dave_session *dave_create(char *user_id, struct dave_sender *sender) {
  struct dave_session *session = frequenc_safe_malloc(sizeof(struct dave_session));

  memset(session, 0, sizeof(struct dave_session));
  session->last_seq = -1;

  if (user_id != NULL) session->user_id = (unsigned long long)strtoull(user_id, NULL, 10);

  if (sender != NULL) session->sender = *sender;

  session->mls = daveSessionCreate(NULL, NULL, _dave_mls_fail, NULL);
  session->encryptor = daveEncryptorCreate();

  if (session->mls == NULL || session->encryptor == NULL) {
    printf("[dave]: Failed to create MLS session.\n");
    dave_destroy(session);

    return NULL;
  }

  return session;
}

void dave_destroy(struct dave_session *session) {
  if (session->ratchet != NULL) daveKeyRatchetDestroy(session->ratchet);

  if (session->encryptor != NULL) daveEncryptorDestroy(session->encryptor);

  if (session->mls != NULL) daveSessionDestroy(session->mls);

  _dave_clear_proposals(session);

  frequenc_unsafe_free(session->pending_ext);
  frequenc_unsafe_free(session->kp_cache);

  frequenc_unsafe_free(session);
}

int dave_ready(struct dave_session *session) {
  if (session == NULL) return 0;

  return daveEncryptorHasKeyRatchet(session->encryptor);
}

int dave_has_channel(struct dave_session *session) {
  if (session == NULL) return 0;

  return session->channel_id != 0;
}

void dave_set_ssrc(struct dave_session *session, int ssrc) {
  if (session == NULL) return;

  session->ssrc = ssrc;
  session->ssrc_set = 1;

  daveEncryptorAssignSsrcToCodec(session->encryptor, (uint32_t)ssrc, DAVE_CODEC_OPUS);
}

int dave_encrypt_audio(struct dave_session *session, unsigned char *opus, size_t opus_length, unsigned char *output, size_t output_size) {
  if (session == NULL || daveEncryptorHasKeyRatchet(session->encryptor) == 0) return -1;

  static unsigned char silence[3] = { 0xF8, 0xFF, 0xFE };

  if (opus_length == 3 && memcmp(opus, silence, 3) == 0) {
    if (opus_length > output_size) return -1;

    memcpy(output, opus, opus_length);

    return (int)opus_length;
  }

  size_t written = 0;
  DAVEEncryptorResultCode result = daveEncryptorEncrypt(session->encryptor, DAVE_MEDIA_TYPE_AUDIO, (uint32_t)session->ssrc, opus, opus_length, output, output_size, &written);
  if (result != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) return -1;

  return (int)written;
}

int dave_heartbeat(struct dave_session *session, char *out, size_t out_size) {
  struct timespec now;

  if (session == NULL) {
    return snprintf(out, out_size, "{\"op\":3,\"d\":{\"t\":0,\"seq_ack\":-1}}");
  }

  clock_gettime(CLOCK_REALTIME, &now);

  unsigned long long ms = (unsigned long long)now.tv_sec * 1000ULL + (unsigned long long)now.tv_nsec / 1000000ULL;
  int seq = session->last_seq;

  if (session->pass_until != 0 && time(NULL) > session->pass_until) {
    session->pass_until = 0;

    daveEncryptorSetPassthroughMode(session->encryptor, 0);
  }

  return snprintf(out, out_size, "{\"op\":3,\"d\":{\"t\":%llu,\"seq_ack\":%d}}", ms, seq);
}

static void _dave_json_send(struct dave_session *session, int op, unsigned tid) {
  char body[96];

  int length = snprintf(body, sizeof(body), "{\"op\":%d,\"d\":{\"transition_id\":%u}}", op, tid);

  if (session->sender.send_json != NULL) {
    session->sender.send_json(session->sender.user_data, body, (size_t)length);
  }
}

static void _dave_key_package(struct dave_session *session) {
  uint8_t *bytes = NULL;
  size_t length = 0;

  if (session->mls_inited == 0) return;

  /* INFO: every marshal mints a new keypair, so a groupless refresh must
             resend the same bytes. A fresh invite would orphan the one in flight. */
  if (session->kp_cache != NULL && session->kp_cache_len > 0) {
    printf("[dave]: Resending key package, %zu bytes.\n", session->kp_cache_len);

    bytes = session->kp_cache;
    length = session->kp_cache_len;
  } else {
    daveSessionGetMarshalledKeyPackage(session->mls, &bytes, &length);

    if (bytes == NULL || length == 0) {
      printf("[dave]: Failed to marshal key package.\n");

      return;
    }

    frequenc_unsafe_free(session->kp_cache);
    session->kp_cache = frequenc_safe_malloc(length);
    memcpy(session->kp_cache, bytes, length);
    session->kp_cache_len = length;

    printf("[dave]: Sending key package, %zu bytes.\n", length);
  }

  if (session->sender.send_binary != NULL) {
    session->sender.send_binary(session->sender.user_data, DAVE_OP_MLS_KEY_PACKAGE, (char *)bytes, length);
  }

  if (bytes != session->kp_cache) daveFree(bytes);
}

static void _dave_ratchet(struct dave_session *session) {
  char user_id_str[32];

  snprintf(user_id_str, sizeof(user_id_str), "%llu", session->user_id);

  DAVEKeyRatchetHandle ratchet = daveSessionGetKeyRatchet(session->mls, user_id_str);

  if (ratchet == NULL) {
    printf("[dave]: No key ratchet available yet.\n");

    return;
  }

  if (session->ratchet != NULL) daveKeyRatchetDestroy(session->ratchet);

  session->ratchet = ratchet;
  session->pass_until = 0;
  daveEncryptorSetPassthroughMode(session->encryptor, 0);

  daveEncryptorSetKeyRatchet(session->encryptor, session->ratchet);

  if (session->ssrc_set == 1) {
    daveEncryptorAssignSsrcToCodec(session->encryptor, (uint32_t)session->ssrc, DAVE_CODEC_OPUS);
  }

  printf("[dave]: Media keys ready.\n");
}

static void _dave_init_mls(struct dave_session *session) {
  char user_id_str[32];

  if (session->channel_id == 0) return;

  if (session->version <= 0 || session->version > DAVE_MAX_PROTOCOL_VERSION) return;

  snprintf(user_id_str, sizeof(user_id_str), "%llu", session->user_id);
  daveSessionInit(session->mls, (uint16_t)session->version, session->channel_id, user_id_str);
  session->mls_inited = 1;

  /* INFO: a reset starts a new epoch, frames buffered for the old one are stale. */
  _dave_clear_proposals(session);

  frequenc_unsafe_free(session->kp_cache);
  session->kp_cache = NULL;
  session->kp_cache_len = 0;

  printf("[dave]: MLS session on channel %llu as user %llu, v%d.\n", session->channel_id, session->user_id, session->version);

  if (session->pending_ext != NULL) daveSessionSetExternalSender(session->mls, session->pending_ext, session->pending_ext_len);

  _dave_key_package(session);
}

void dave_set_channel(struct dave_session *session, char *channel_id) {
  if (session == NULL) return;

  session->channel_id = 0;

  if (channel_id != NULL) session->channel_id = (unsigned long long)strtoull(channel_id, NULL, 10);

  if (session->mls_inited == 0) _dave_init_mls(session);
}

static int _dave_others(struct dave_session *session, char ids[][32], const char **storage) {
  int i = 0;
  int count = 0;

  while (i < session->user_count && count < DAVE_MAX_USERS) {
    if (session->users[i] == session->user_id) {
      i++;

      continue;
    }

    snprintf(ids[count], 32, "%llu", session->users[i]);
    storage[count] = ids[count];
    count++;

    i++;
  }

  return count;
}

static void _dave_proposals(struct dave_session *session, unsigned char *payload, size_t payload_length) {
  if (session->mls_inited == 0 || session->pending_ext == NULL) {
    _dave_queue_proposals(session, payload, payload_length);

    return;
  }

  if (payload_length < 1) return;

  const char *storage[DAVE_MAX_USERS];
  char ids[DAVE_MAX_USERS][32];
  int count = _dave_others(session, ids, storage);
  uint8_t *out = NULL;
  size_t out_length = 0;

  daveSessionProcessProposals(session->mls, payload, payload_length, storage, (size_t)count, &out, &out_length);

  if (out == NULL || out_length == 0) {
    printf("[dave]: Proposals ignored.\n");

    return;
  }

  printf("[dave]: Sending commit+welcome, %zu bytes.\n", out_length);

  if (session->sender.send_binary != NULL) {
    session->sender.send_binary(session->sender.user_data, DAVE_OP_MLS_COMMIT_WELCOME, (char *)out, out_length);
  }

  daveFree(out);
}

static void _dave_clear_proposals(struct dave_session *session) {
  for (int i = 0; i < session->pending_props_count; i++) {
    frequenc_unsafe_free(session->pending_props[i]);
  }

  session->pending_props_count = 0;
}

static void _dave_queue_proposals(struct dave_session *session, unsigned char *payload, size_t payload_length) {
  int i = 0;

  if (payload_length == 0 || payload_length > DAVE_MAX_PENDING) return;

  if (session->pending_props_count >= DAVE_MAX_PROPOSALS) {
    frequenc_unsafe_free(session->pending_props[0]);

    while (i + 1 < session->pending_props_count) {
      session->pending_props[i] = session->pending_props[i + 1];
      session->pending_props_len[i] = session->pending_props_len[i + 1];
      i++;
    }

    session->pending_props_count--;
  }

  session->pending_props[session->pending_props_count] = frequenc_safe_malloc(payload_length);
  memcpy(session->pending_props[session->pending_props_count], payload, payload_length);
  session->pending_props_len[session->pending_props_count] = payload_length;
  session->pending_props_count++;

  printf("[dave]: Buffering proposals until external sender arrives.\n");
}

static void _dave_pending(struct dave_session *session, unsigned tid, int version) {
  for (int i = 0; i < session->transition_count; i++) {
    if (session->transitions[i].id == tid) {
      session->transitions[i].version = version;

      return;
    }
  }

  if (session->transition_count >= DAVE_MAX_TRANSITIONS) return;

  session->transitions[session->transition_count].id = tid;
  session->transitions[session->transition_count].version = version;
  session->transition_count++;
}

/* INFO: at most one invalidation per transition, like the reference client.
           A failed frame is answered with a fresh invite for the tutor to retry. */
static void _dave_invalidate(struct dave_session *session, unsigned tid) {
  if (session->reiniting != 0) {
    printf("[dave]: Still reinitializing, staying quiet.\n");

    return;
  }

  session->reiniting = 1;
  session->mls_inited = 0;

  daveSessionReset(session->mls);
  _dave_init_mls(session);

  /* INFO: failed reinit keeps the session recoverable, the next invalid frame
             retries instead of being swallowed by the latch forever. */
  if (session->mls_inited == 0) session->reiniting = 0;

  _dave_json_send(session, DAVE_OP_MLS_INVALID_COMMIT_WELCOME, tid);
}

static void _dave_exec(struct dave_session *session, unsigned tid) {
  session->reiniting = 0;

  for (int i = 0; i < session->transition_count; i++) {
    if (session->transitions[i].id == tid) {
      int old = session->version;

      session->version = session->transitions[i].version;

      printf("[dave]: Transition %u executed, v%d -> v%d.\n", tid, old, session->version);

      if (session->version == 0 || old == 0) {
        session->pass_until = time(NULL) + DAVE_PASS_SECS;

        daveEncryptorSetPassthroughMode(session->encryptor, 1);
      }

      session->transitions[i] = session->transitions[--session->transition_count];

      return;
    }
  }

  printf("[dave]: Unknown transition %u executed.\n", tid);
}

static int _dave_number(char *body, jsmnf_pair *pairs, const char *key) {
  char *path[2] = { "d", (char *)key };
  char num[24];
  jsmnf_pair *pair = jsmnf_find_path(pairs, body, path, 2);

  if (pair == NULL || pair->v.len >= sizeof(num)) return -1;

  frequenc_fast_copy(body + pair->v.pos, num, pair->v.len);

  return atoi(num);
}

static void _dave_users(struct dave_session *session, char *body, jsmnf_pair *pairs, int add) {
  char *path[2] = { "d", add == 1 ? "user_ids" : "user_id" };
  jsmnf_pair *pair = jsmnf_find_path(pairs, body, path, 2);

  if (pair == NULL) return;

  if (add == 1) {
    for (int i = 0; i < (int)pair->size; i++) {
      jsmnf_pair *f = &pair->fields[i];
      char num[24];
      unsigned long long user = 0;
      int k = 0;

      if (f->v.len >= sizeof(num)) continue;

      frequenc_fast_copy(body + f->v.pos, num, f->v.len);
      user = (unsigned long long)strtoull(num, NULL, 10);

      while (k < session->user_count && session->users[k] != user) {
        k++;
      }

      if (k == session->user_count && session->user_count < DAVE_MAX_USERS) {
        session->users[session->user_count++] = user;
      }
    }

    return;
  }

  char num[24];
  unsigned long long user = 0;
  int j = 0;

  if (pair->v.len >= sizeof(num)) return;

  frequenc_fast_copy(body + pair->v.pos, num, pair->v.len);
  user = (unsigned long long)strtoull(num, NULL, 10);

  while (j < session->user_count && session->users[j] != user) {
    j++;
  }

  if (j < session->user_count) session->users[j] = session->users[--session->user_count];
}

int dave_on_text(struct dave_session *session, char *body, size_t body_length) {
  jsmn_parser parser;
  jsmntok_t *tokens = NULL;
  unsigned num_tokens = 0;

  if (session == NULL) return 1;

  jsmn_init(&parser);

  int r = jsmn_parse_auto(&parser, body, body_length, &tokens, &num_tokens);
  if (r <= 0) {
    frequenc_unsafe_free(tokens);

    return 1;
  }

  jsmnf_loader loader;
  jsmnf_pair *pairs = NULL;
  unsigned num_pairs = 0;

  jsmnf_init(&loader);
  r = jsmnf_load_auto(&loader, body, tokens, num_tokens, &pairs, &num_pairs);

  if (r <= 0) goto fail;

  char *path[1] = { "seq" };
  jsmnf_pair *op_pair = jsmnf_find_path(pairs, body, path, 1);
  char seq_str[8];
  char op_str[4];

  if (op_pair != NULL && op_pair->v.len < sizeof(seq_str)) {
    frequenc_fast_copy(body + op_pair->v.pos, seq_str, op_pair->v.len);
    session->last_seq = atoi(seq_str);
  }

  path[0] = "op";
  op_pair = jsmnf_find_path(pairs, body, path, 1);

  if (op_pair == NULL) goto fail;

  if (op_pair->v.len >= sizeof(op_str)) goto fail;

  frequenc_fast_copy(body + op_pair->v.pos, op_str, op_pair->v.len);

  int op = atoi(op_str);
  int shared = 0;

  switch (op) {
    case 4: {
      int server = _dave_number(body, pairs, "dave_protocol_version");

      if (server < 0) server = 0;

      if (server > DAVE_MAX_PROTOCOL_VERSION) server = DAVE_MAX_PROTOCOL_VERSION;

      session->version = server;

      printf("[dave]: Negotiated protocol version: %d.\n", server);

      if (server > 0 && session->mls_inited == 0) {
        _dave_init_mls(session);
      } else if (server > 0) {
        _dave_key_package(session);
      }

      /* INFO: pdvoice still needs op4 for mode + secret_key. */
      shared = 1;

      break;
    }
    case 11: {
      _dave_users(session, body, pairs, 1);

      break;
    }
    case 13: {
      _dave_users(session, body, pairs, 0);

      break;
    }
    case DAVE_OP_PREPARE_TRANSITION: {
      int version = _dave_number(body, pairs, "protocol_version");
      int tid = _dave_number(body, pairs, "transition_id");

      if (tid < 0) break;

      printf("[dave]: Preparing transition %d to v%d.\n", tid, version);

      if (version > 0 && session->mls_inited == 0) {
        session->version = version > DAVE_MAX_PROTOCOL_VERSION ? DAVE_MAX_PROTOCOL_VERSION : version;
        _dave_init_mls(session);
      }

      if (version >= 0) _dave_pending(session, (unsigned)tid, version);

      if (tid == 0) {
        _dave_exec(session, 0);
      } else {
        _dave_json_send(session, DAVE_OP_TRANSITION_READY, (unsigned)tid);
      }

      break;
    }
    case DAVE_OP_EXECUTE_TRANSITION: {
      int tid = _dave_number(body, pairs, "transition_id");

      if (tid < 0) break;

      _dave_exec(session, (unsigned)tid);

      break;
    }
    case DAVE_OP_PREPARE_EPOCH: {
      int epoch = _dave_number(body, pairs, "epoch");
      int version = _dave_number(body, pairs, "protocol_version");
      int tid = _dave_number(body, pairs, "transition_id");

      printf("[dave]: Preparing epoch %d, v%d.\n", epoch, version);

      if (epoch == 1) {
        /* INFO: sole member reset, drop transition state with the group. */
        session->transition_count = 0;

        if (version > DAVE_MAX_PROTOCOL_VERSION) {
          session->version = DAVE_MAX_PROTOCOL_VERSION;
        } else if (version < 0) {
          session->version = 0;
        } else {
          session->version = version;
        }

        if (session->version > 0) {
          session->mls_inited = 0;
          _dave_init_mls(session);
        }
      }

      if (tid >= 0) _dave_json_send(session, DAVE_OP_TRANSITION_READY, (unsigned)tid);

      break;
    }
    default: {
      goto fail;
    }
  }

  goto cleanup;

  fail:
  shared = 1;

  cleanup:
  frequenc_unsafe_free(tokens);
  frequenc_unsafe_free(pairs);

  return shared;
}

static void _dave_commit(struct dave_session *session, unsigned char *payload, size_t payload_length) {
  if (payload_length < 2) return;

  unsigned tid = (unsigned)((payload[0] << 8) | payload[1]);
  DAVECommitResultHandle result = daveSessionProcessCommit(session->mls, payload + 2, payload_length - 2);

  if (result == NULL || daveCommitResultIsFailed(result) == 1) {
    printf("[dave]: Commit %u failed, invalidating.\n", tid);

    if (result != NULL) daveCommitResultDestroy(result);

    _dave_invalidate(session, tid);

    return;
  }

  if (daveCommitResultIsIgnored(result) == 0) _dave_ratchet(session);

  daveCommitResultDestroy(result);

  _dave_pending(session, tid, session->version);

  if (tid != 0) _dave_json_send(session, DAVE_OP_TRANSITION_READY, tid);
}

static void _dave_welcome(struct dave_session *session, unsigned char *payload, size_t payload_length) {
  if (session->mls_inited == 0) _dave_init_mls(session);

  if (session->mls_inited == 0 || payload_length < 2) return;

  unsigned tid = (unsigned)((payload[0] << 8) | payload[1]);

  /* INFO: the welcome names every group member, anyone not passed as
             recognized fails verification, so the whole channel roster goes. */
  const char *storage[DAVE_MAX_USERS + 1];
  char ids[DAVE_MAX_USERS + 1][32];
  int count = 0;

  snprintf(ids[count], 32, "%llu", session->user_id);
  storage[count] = ids[count];
  count++;

  count += _dave_others(session, ids + count, storage + count);

  DAVEWelcomeResultHandle result = daveSessionProcessWelcome(session->mls, payload + 2, payload_length - 2, storage, (size_t)count);
  if (result == NULL) {
    printf("[dave]: Welcome %u failed, invalidating.\n", tid);

    _dave_invalidate(session, tid);

    return;
  }

  _dave_ratchet(session);

  daveWelcomeResultDestroy(result);

  _dave_pending(session, tid, session->version);

  if (tid != 0) _dave_json_send(session, DAVE_OP_TRANSITION_READY, tid);
}

int dave_on_binary(struct dave_session *session, char *data, size_t data_length) {
  if (session == NULL || data_length < 3) return -1;

  session->last_seq = (int)(((unsigned char)data[0] << 8) | (unsigned char)data[1]);

  unsigned op = (unsigned char)data[2];
  unsigned char *payload = (unsigned char *)data + 3;
  size_t payload_length = data_length - 3;

  printf("[dave]: MLS frame op%u, %zu bytes.\n", op, payload_length);

  switch (op) {
    case DAVE_OP_MLS_EXTERNAL_SENDER: {
      if (payload_length > DAVE_MAX_PENDING) return 0;

      frequenc_unsafe_free(session->pending_ext);
      session->pending_ext = frequenc_safe_malloc(payload_length);
      memcpy(session->pending_ext, payload, payload_length);
      session->pending_ext_len = payload_length;

      daveSessionSetExternalSender(session->mls, payload, payload_length);

      printf("[dave]: External sender set, %zu bytes.\n", payload_length);

      while (session->pending_props_count > 0) {
        unsigned char *queued = session->pending_props[0];
        size_t queued_len = session->pending_props_len[0];
        int i = 0;

        printf("[dave]: Flushing buffered proposals.\n");

        while (i + 1 < session->pending_props_count) {
          session->pending_props[i] = session->pending_props[i + 1];
          session->pending_props_len[i] = session->pending_props_len[i + 1];
          i++;
        }

        session->pending_props_count--;

        _dave_proposals(session, queued, queued_len);
        frequenc_unsafe_free(queued);
      }

      break;
    }
    case DAVE_OP_MLS_PROPOSALS: {
      _dave_proposals(session, payload, payload_length);

      break;
    }
    case DAVE_OP_MLS_ANNOUNCE_COMMIT_TRANSITION: {
      if (session->mls_inited == 1 && session->pending_ext != NULL) {
        _dave_commit(session, payload, payload_length);
      } else {
        printf("[dave]: Dropping op29 MLS frame (%zu bytes) without external sender.\n", payload_length);
      }

      break;
    }
    case DAVE_OP_MLS_WELCOME: {
      _dave_welcome(session, payload, payload_length);

      break;
    }
    default: {
      printf("[dave]: Ignoring MLS frame %u, %zu bytes.\n", op, payload_length);

      break;
    }
  }

  return 0;
}

