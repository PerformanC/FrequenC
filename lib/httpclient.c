#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tcplimits.h"
#include "csocket-client.h"

#include "httpparser.h"
#include "libtstr.h"
#include "utils.h"

#include "httpclient.h"

static size_t _httpclient_calculate_request_length(struct httpclient_request_params *request) {
  size_t length = 0;

  length += sizeof("HTTP/1.1 ") - 1;
  length += strlen(request->method) + 1;
  length += strlen(request->path) + 1;
  length += (sizeof("\r\nHost: \r\n") - 1) + strlen(request->host);

  for (int i = 0; i < request->headers_length; i++) {
    length += strlen(request->headers[i].key);
    length += strlen(request->headers[i].value);

    length += 4;
  }

  if (request->body != NULL) {
    length += (sizeof("Content-Length: \r\n\r\n") - 1) + (size_t)snprintf(NULL, 0, "%zu", request->body->length) + request->body->length;
  } else {
    length += 2;
  }

  return length;
}

static void _httpclient_build_request(struct httpclient_request_params *request, struct tstr_string *response) {
  size_t length = _httpclient_calculate_request_length(request);
  size_t current_length = 0;
  char *request_string = frequenc_safe_malloc(length * sizeof(char));

  current_length = (size_t)snprintf(request_string, length, "%s %s HTTP/1.1\r\nHost: %s\r\n", request->method, request->path, request->host);

  for (int i = 0; i < request->headers_length; i++) {
    current_length += (size_t)snprintf(request_string + current_length, (length + 1) - current_length, "%s: %s\r\n", request->headers[i].key, request->headers[i].value);
  }

  if (request->body != NULL) {
    tstr_append(request_string, "Content-Length: ", &current_length, 16);

    char content_length_str[16];
    int content_length_length = snprintf(content_length_str, 16, "%zu", request->body->length);
    tstr_append(request_string, content_length_str, &current_length, content_length_length);

    tstr_append(request_string, "\r\n\r\n", &current_length, 4);
    tstr_append(request_string, request->body->string, &current_length, (int)request->body->length);
  } else {
    tstr_append(request_string, "\r\n", &current_length, 2);
  }

  response->string = request_string;
  response->length = length - 1;
}

static long _httpclient_recv(struct httpclient_response *http_response, char *dest, size_t count) {
  if (http_response->carry_position < http_response->carry_length) {
    size_t take = http_response->carry_length - http_response->carry_position;
    if (take > count) take = count;

    memcpy(dest, http_response->carry + http_response->carry_position, take);
    http_response->carry_position += take;

    return (long)take;
  }

  return csocket_client_recv(&http_response->connection, dest, count);
}

static long _httpclient_chunk_size(struct httpclient_response *http_response) {
  char byte = 0;
  char size_str[32];
  int i = 0;

  if (_httpclient_recv(http_response, &byte, 1) != 1) return -1;
  if (byte == '\r') {
    if (_httpclient_recv(http_response, &byte, 1) != 1 || byte != '\n') return -1;
    if (_httpclient_recv(http_response, &byte, 1) != 1) return -1;
  }

  while (byte != '\r') {
    if (i >= (int)sizeof(size_str) - 1) return -1;
    size_str[i++] = byte;
    if (_httpclient_recv(http_response, &byte, 1) != 1) return -1;
  }

  size_str[i] = '\0';

  if (_httpclient_recv(http_response, &byte, 1) != 1 || byte != '\n') return -1;

  char *end;
  long size = strtol(size_str, &end, 16);
  if (end == size_str || size < 0) return -1;

  return size;
}

int httpclient_open(struct httpclient_request_params *request, struct httpclient_response *http_response) {
  pcll_init_ssl_library();

  memset(http_response, 0, sizeof(*http_response));

  int ret = csocket_client_init(&http_response->connection, request->secure, request->host, request->port);
  if (ret == CSOCKET_CLIENT_ERROR) {
    perror("[https-client]: Failed to initialize connection");

    return -1;
  }

  struct tstr_string http_request;
  _httpclient_build_request(request, &http_request);

  ret = csocket_client_send(&http_response->connection, http_request.string, http_request.length);
  frequenc_unsafe_free(http_request.string);
  if (ret == CSOCKET_CLIENT_ERROR) {
    csocket_client_close(&http_response->connection);

    perror("[https-client]: Failed to send HTTP request");

    return -1;
  }

  struct httpparser_header *headers = frequenc_safe_malloc(64 * sizeof(struct httpparser_header));
  httpparser_init_response((struct httpparser_response *)http_response, headers, 64);

  size_t header_cap = 65536;
  char *header_buf = frequenc_safe_malloc(header_cap + 1);
  size_t header_len = 0;

  while (1) {
    size_t space = header_cap - header_len;
    if (space == 0) {
      printf("[https-client]: Response headers too large.\n");

      goto fail;
    }

    long len = csocket_client_recv(&http_response->connection, header_buf + header_len, space > TCPLIMITS_PACKET_SIZE ? TCPLIMITS_PACKET_SIZE : space);
    if (len == CSOCKET_CLIENT_ERROR) {
      perror("[https-client]: Failed to receive HTTP response");

      goto fail;
    }

    header_len += (size_t)len;
    header_buf[header_len] = '\0';

    int result = httpparser_parse_response((struct httpparser_response *)http_response, header_buf);
    if (result == 1 && len > 0) continue;

    int unframed = result == 0 && http_response->chunked == 0 && http_response->chunk_length == 0 && header_len > http_response->consumed;
    if (result != 0 || unframed) {
      if (unframed) printf("[https-client]: Response body has no length.\n");
      else printf("[https-client]: Failed to parse HTTP response.\n");

      goto fail;
    }

    break;
  }

  if (header_len > http_response->consumed) {
    http_response->carry_length = header_len - http_response->consumed;
    http_response->carry = frequenc_safe_malloc(http_response->carry_length);
    memcpy(http_response->carry, header_buf + http_response->consumed, http_response->carry_length);
  }
  frequenc_unsafe_free(header_buf);
  http_response->consumed = 0;

  return 0;

  fail:
  frequenc_unsafe_free(header_buf);
  httpclient_free(http_response);
  httpclient_shutdown(http_response);

  return -1;
}

long httpclient_read(struct httpclient_response *http_response, char *dest, size_t count) {
  size_t done = 0;

  while (done < count && http_response->finished == 0) {
    if (http_response->chunked == 1 && http_response->chunk_length == 0) {
      long size = _httpclient_chunk_size(http_response);
      if (size <= 0) {
        http_response->finished = 1;

        return (size == 0 || done > 0) ? (long)done : -1;
      }

      http_response->chunk_length = (int)size;
    }

    size_t want = count - done;
    if (http_response->chunk_length >= 0 && (size_t)http_response->chunk_length < want) want = (size_t)http_response->chunk_length;

    long got = _httpclient_recv(http_response, dest + done, want);
    if (got <= 0) {
      http_response->finished = 1;

      return done > 0 ? (long)done : (got == 0 ? 0 : -1);
    }

    done += (size_t)got;

    if (http_response->chunk_length >= 0) {
      http_response->chunk_length -= (int)got;
      if (http_response->chunk_length == 0 && http_response->chunked == 0) http_response->finished = 1;
    }
  }

  return (long)done;
}

int httpclient_request(struct httpclient_request_params *request, struct httpclient_response *http_response) {
  if (httpclient_open(request, http_response) != 0) return -1;

  char packet[TCPLIMITS_PACKET_SIZE];

  while (http_response->finished == 0) {
    long got = httpclient_read(http_response, packet, TCPLIMITS_PACKET_SIZE);
    if (got < 0) {
      perror("[https-client]: Failed to receive HTTP response");

      goto fail;
    }

    if (got == 0) break;

    char *body = realloc(http_response->body, http_response->body_length + (size_t)got + 1);
    if (body == NULL) {
      perror("[https-client]: Failed to allocate memory for response");

      goto fail;
    }

    http_response->body = body;
    memcpy(http_response->body + http_response->body_length, packet, (size_t)got);
    http_response->body_length += (size_t)got;
    http_response->body[http_response->body_length] = '\0';
  }

  return 0;

  fail:
  httpclient_free(http_response);
  httpclient_shutdown(http_response);

  return -1;
}

void httpclient_shutdown(struct httpclient_response *response) {
  csocket_client_close(&response->connection);
}

void httpclient_free(struct httpclient_response *response) {
  frequenc_safe_free(response->body);
  response->body = NULL;
  frequenc_safe_free(response->headers);
  response->headers = NULL;
  frequenc_safe_free(response->carry);
  response->carry = NULL;
}
