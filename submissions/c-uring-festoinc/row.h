#include <stdint.h>
typedef struct {
  int64_t id, likes;
  const char *body, *date, *author;
  int nb, nd, na;
} Row;
