// The unit tests' text constants; see "Text" in shim.c.
#define TEXT(name, n, s)
#include "text.h"  // for SLACK_BYTES
#undef TEXT
#define TEXT(name, n, s) \
  const char name[(n) + SLACK_BYTES + 1] = s; _Static_assert(sizeof s - 1 == (n), "length of " #name);
#include "test_text.h"
