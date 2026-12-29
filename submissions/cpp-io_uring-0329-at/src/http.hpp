#pragma once
#include <cstddef>
#include <cstdint>

namespace td {

enum Method : uint8_t { M_OTHER = 0, M_GET = 1, M_POST = 2 };

struct HttpReq {
  const uint8_t* path = nullptr;
  uint32_t path_len = 0;
  const uint8_t* auth = nullptr;
  uint32_t auth_len = 0;
  const uint8_t* body = nullptr;
  uint32_t body_len = 0;
  uint32_t total_len = 0;
  uint8_t method = M_OTHER;
  bool has_auth = false;
  bool keep_alive = true;
};

enum class HP : uint8_t { Done, Partial, Bad };

HP http_parse(const uint8_t* buf, size_t len, HttpReq& out);

}  // namespace td
