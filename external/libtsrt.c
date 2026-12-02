/*
  libtstr: PerformanC's string utilities (library token string)

  License available on: licenses/performanc.license
*/

#include <stdlib.h> // size_t, NULL
#include <string.h> // strlen, strstr

#include "libtstr.h"

/* INFO: strstr finds the first match, so a match reaching past the limit means
           no match is left within it. */
static const char *_tstr_find(const char *str, const char *find, const char *limit) {
  const char *found = strstr(str, find);

  if (found == NULL) return NULL;
  if (limit != NULL && found + strlen(find) > limit) return NULL;

  return found;
}

void tstr_find_between(struct tstr_string_token *result, const char *str, const char *start, int start_index, const char *end, int len) {
  const char *limit = NULL;
  const char *found;
  int i = 0;

  result->start = 0;
  result->end = 0;

  while (i < start_index && str[i] != '\0') {
    i++;
  }

  if (len != 0) limit = str + len;

  if (start != NULL) {
    found = _tstr_find(str + i, start, limit);

    if (found == NULL) return;

    result->start = (int)(found - str) + (int)strlen(start);

    /* INFO: The end delimiter may start on the start delimiter's last byte, which
               is what lets a search for the same delimiter report its own position. */
    i = result->start - 1;
  } else result->start = i;

  if (end == NULL) {
    result->end = (int)strlen(str);

    return;
  }

  found = _tstr_find(str + i, end, limit);

  if (found != NULL) result->end = (int)(found - str);
}

void tstr_append(char *str, const char *append, size_t *length, int limiter) {
  int i = 0;

  while (limiter == 0 ? append[i] != '\0' : i < limiter) {
    str[*length] = append[i];

    (*length)++;
    i++;
  }
}

int tstr_find_amount(const char *str, const char *find) {
  int i = 0;
  int j = 0;
  int amount = 0;

  while (str[i] != '\0') {
    if (str[i] == find[j]) {
      j++;

      if (find[j] == '\0') {
        amount++;
        j = 0;
      }
    } else {
      j = 0;
    }

    i++;
  }

  return amount;
}

void tstr_free(struct tstr_string *str) {
  if (!str->allocated || str->string == NULL) return;

  free(str->string);
}
