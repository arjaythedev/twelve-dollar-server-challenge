#pragma once
#include "transport.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace winnow {
using View = std::string_view;
constexpr std::size_t max_header = 16384, max_body = 16384;

inline bool matches(View a, View b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto lower = [](unsigned char c) { return (c >= 'A' && c <= 'Z') ? c + 32 : int(c); };
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}
inline View trim_ows(View s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}
inline bool connection_close(View s) {
    for (;;) {
        auto comma = s.find(',');
        if (matches(trim_ows(s.substr(0,comma)), "close")) return true;
        if (comma == View::npos) return false;
        s.remove_prefix(comma+1);
    }
}
inline bool parse_number(View s, std::uint64_t& n, int base = 10) {
    if (s.empty()) return false;
    const char* end = s.data()+s.size();
    auto r = std::from_chars(s.data(),end,n,base);
    return r.ec == std::errc{} && r.ptr == end;
}
inline bool positive(View s, std::int64_t& id) {
    std::uint64_t n = 0;
    if (!parse_number(s,n) || n == 0 || n > std::uint64_t(INT64_MAX)) return false;
    id = static_cast<std::int64_t>(n);
    return true;
}
inline bool token(View s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if ((c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') || c=='-') continue;
        if (!c || !std::strchr("!#$%&'*+.^_|~" "\x60", c)) return false;
    }
    return true;
}
struct Request {
    View method, path, bearer, body;
    std::size_t consumed = 0;
    bool close = false, expect = false;
    std::string decoded;
};
enum class Frame { more, complete, invalid, too_large, expectation };

// An ordinary request does not allocate. Decode chunks only when required.
// Bound the sum of chunk framing independently of the decoded payload.
inline Frame chunks(View in, std::size_t pos, Request& r) {
    auto origin = pos;
    for (;;) {
        auto end = in.find("\r\n",pos);
        if (end == View::npos)
            return in.size()-origin > max_header+max_body ? Frame::too_large : Frame::more;
        if (end-origin > max_header+max_body || end-pos>256) return Frame::too_large;
        View line = in.substr(pos,end-pos);
        std::uint64_t n = 0;
        if (!parse_number(line.substr(0,line.find(';')),n,16)) return Frame::invalid;
        pos = end+2;
        if (n > max_body-r.decoded.size()) return Frame::too_large;
        if (in.size()-pos < n+2) return Frame::more;
        if (in.substr(pos+n,2)!="\r\n") return Frame::invalid;
        if (!n) {
            r.body = r.decoded;
            r.consumed = pos+2;
            return Frame::complete;
        }
        r.decoded.append(in.data()+pos,std::size_t(n));
        pos += std::size_t(n)+2;
    }
}
inline Frame decode(View in, Request& r) {
    auto end = in.find("\r\n\r\n");
    if (end == View::npos) return in.size() >= max_header ? Frame::too_large : Frame::more;
    if (end+4 > max_header) return Frame::too_large;
    auto first = in.find("\r\n");
    auto line = in.substr(0,first);
    auto sp = line.find(' ');
    if (sp == View::npos || !token(line.substr(0,sp))) return Frame::invalid;
    r.method = line.substr(0,sp);
    line.remove_prefix(sp+1);
    sp = line.find(' ');
    if (sp==View::npos || !sp || line.front()!='/' || line.substr(sp+1)!="HTTP/1.1")
        return Frame::invalid;
    auto raw = line.substr(0,sp);
    for (unsigned char c: raw) if (c <= 32 || c == 127) return Frame::invalid;
    r.path = raw.substr(0,raw.find('?'));

    bool host=false, has_len=false, auth=false, chunked=false;
    std::uint64_t length=0;
    for (auto pos=first+2; pos<end; ) {
        auto next = in.find("\r\n",pos);
        if (next==View::npos || next>end) return Frame::invalid;
        auto h = in.substr(pos,next-pos);
        auto colon = h.find(':');
        if (colon==View::npos || !token(h.substr(0,colon))) return Frame::invalid;
        auto key=h.substr(0,colon), value=trim_ows(h.substr(colon+1));
        for (unsigned char c: value) if ((c<32 && c!='\t') || c==127) return Frame::invalid;
        pos=next+2;
        if (matches(key,"Host")) {
            if (host || value.empty()) return Frame::invalid;
            host=true;
        } else if (matches(key,"Content-Length")) {
            if (has_len || chunked || !parse_number(value,length)) return Frame::invalid;
            if (length>max_body) return Frame::too_large;
            has_len=true;
        } else if (matches(key,"Transfer-Encoding")) {
            if (has_len || chunked || !matches(value,"chunked")) return Frame::invalid;
            chunked=true;
        } else if (matches(key,"Authorization")) {
            if (auth) return Frame::invalid;
            auth=true;
            if (value.starts_with("Bearer ")) r.bearer=value.substr(7);
        } else if (matches(key,"Connection")) {
            r.close |= connection_close(value);
        } else if (matches(key,"Expect")) {
            if (!matches(value,"100-continue")) return Frame::expectation;
            r.expect=true;
        }
    }
    if (!host) return Frame::invalid;
    std::size_t pos=end+4;
    if (chunked) return chunks(in,pos,r);
    if (in.size()-pos<length) return Frame::more;
    r.consumed=pos+static_cast<std::size_t>(length);
    r.body=in.substr(pos,static_cast<std::size_t>(length));
    return Frame::complete;
}

template<class I> inline void number(std::string& out, I n) {
    char temp[32];
    out.append(temp, std::to_chars(temp,temp+sizeof(temp),n).ptr);
}

// Copy ordinary stretches of UTF-8 as a unit, retaining JSON escaping.
inline void quote(std::string& out, View s) {
    out.push_back('"');
    if (!s.empty()) {
        auto p=s.data(), start=p, end=p+s.size();
        while (p<end) {
#if defined(__SSE2__) || defined(_M_X64)
            if (end-p>=16) {
                auto v=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                auto control=_mm_cmpeq_epi8(_mm_min_epu8(v,_mm_set1_epi8(31)),v);
                auto special=_mm_or_si128(_mm_cmpeq_epi8(v,_mm_set1_epi8('"')),
                                          _mm_cmpeq_epi8(v,_mm_set1_epi8('\\')));
                unsigned mask=unsigned(_mm_movemask_epi8(_mm_or_si128(control,special)));
                if (!mask) { p+=16; continue; }
                p+=std::countr_zero(mask);
            }
#endif
            unsigned char ch=static_cast<unsigned char>(*p++);
            if (ch>=32 && ch!='"' && ch!='\\') continue;
            out.append(start,std::size_t((p-1)-start));
            start=p;
            switch (ch) {
                case '"': out+="\\\""; break;
                case '\\': out+="\\\\"; break;
                case '\n': out+="\\n"; break;
                case '\r': out+="\\r"; break;
                case '\t': out+="\\t"; break;
                case '\b': out+="\\b"; break;
                case '\f': out+="\\f"; break;
                default: {
                    constexpr char hex[]="0123456789abcdef";
                    const char escape[]={'\\','u','0','0',hex[ch>>4],hex[ch&15]};
                    out.append(escape,sizeof(escape));
                }
            }
        }
        out.append(start,std::size_t(end-start));
    }
    out.push_back('"');
}

inline View status_line(int status) {
    switch (status) {
        case 200: return "200 OK";
        case 201: return "201 Created";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 404: return "404 Not Found";
        case 413: return "413 Content Too Large";
        case 417: return "417 Expectation Failed";
        case 503: return "503 Service Unavailable";
        default: return "500 Internal Server Error";
    }
}
struct Response {
    std::string& bytes;
    std::size_t start;
    Response(Exchange& x,int status): bytes(x.output) {
        bytes.assign("HTTP/1.1 ");
        bytes+=status_line(status);
        bytes+="\r\nContent-Type: application/json\r\n";
        if (x.close) bytes+="Connection: close\r\n";
        bytes+="Content-Length:           \r\n\r\n";
        start=bytes.size();
    }
    void finish() {
        char len[24];
        auto count=std::to_chars(len,len+sizeof(len),bytes.size()-start).ptr-len;
        std::memcpy(bytes.data()+start-4-count,len,static_cast<std::size_t>(count));
    }
};
inline Next error(Exchange& x, int code, View message) {
    Response r(x,code);
    r.bytes+="{\"error\":";
    quote(r.bytes,message);
    r.bytes+='}';
    r.finish();
    return Next::reply;
}
} // namespace winnow
