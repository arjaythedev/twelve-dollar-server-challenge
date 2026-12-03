#include "json.hpp"
#include <cassert>
#include <random>
#include <string>
#include <cstdio>
int main(){std::mt19937 rng(42); for(size_t n=0;n<2048;++n){std::string s(n,'x');for(auto &c:s)c=static_cast<char>(rng());app::ByteBuf b; app::json::escape_into(b,reinterpret_cast<const uint8_t*>(s.data()),n);auto size=app::json::escaped_size(reinterpret_cast<const uint8_t*>(s.data()),n);assert(size==b.len);app::ByteBuf out;app::buf_reserve(out,static_cast<uint32_t>(size+32));app::json::Cur cur{out.p,out.p+size};cur.esc(reinterpret_cast<const uint8_t*>(s.data()),n);assert(cur.p==out.p+size);assert(!b.len||!memcmp(out.p,b.p,b.len));app::buf_release(out);app::buf_release(b);} for(int c=0;c<256;++c){std::string s(4097,static_cast<char>(c));app::ByteBuf b;app::json::escape_into(b,reinterpret_cast<const uint8_t*>(s.data()),s.size());assert(b.len==app::json::escaped_size(reinterpret_cast<const uint8_t*>(s.data()),s.size()));app::buf_release(b);} puts("escaped_size: random lengths, all bytes and SIMD tails PASS");}
