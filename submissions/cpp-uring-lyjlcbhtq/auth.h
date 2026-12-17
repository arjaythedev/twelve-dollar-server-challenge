#pragma once
#include "wire.h"
#include "yyjson.h"
#include <array>
#include <cmath>
#include <ctime>
#include <stdexcept>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#endif

namespace winnow {
struct Json {
    yyjson_doc* doc;
    explicit Json(View in) : doc(yyjson_read(in.data(), in.size(), YYJSON_READ_NOFLAG)) {}
    Json(const Json&) = delete;
    Json& operator=(const Json&) = delete;
    ~Json() { if (doc) yyjson_doc_free(doc); }
    yyjson_val* root() const { return doc ? yyjson_doc_get_root(doc) : nullptr; }
};
inline View text_of(const yyjson_val* v) {
    if (!yyjson_is_str(v)) return {};
    return {yyjson_get_str(v), yyjson_get_len(v)};
}

// Strict unpadded RFC 4648 base64url. Reject nonzero tail bits too.
inline bool unbase64(View from, std::string& out) {
    static constexpr auto decode_table = [] {
        std::array<int,256> table{};
        table.fill(-1);
        constexpr View letters="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        for (int i=0; i<64; ++i) table[letters[i]]=i;
        return table;
    }();
    if (from.empty() || from.size()%4==1) return false;
    out.clear();
    out.reserve(from.size()*3/4);
    unsigned bits=0, count=0;
    for (unsigned char c : from) {
        int x=decode_table[c];
        if (x<0) return false;
        bits=(bits<<6) | unsigned(x);
        count+=6;
        if (count>=8) {
            count-=8;
            out.push_back(static_cast<char>((bits >> count) & 0xff));
        }
    }
    return (bits & ((1u<<count)-1))==0;
}

struct Identity {
    std::int64_t user=0;
    std::string name;
};
enum class Auth { missing, bad, payload, valid };
class Verifier {
    std::string key;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm=nullptr;
    static PUCHAR bytes(View v) {
        return reinterpret_cast<PUCHAR>(const_cast<char*>(v.data()));
    }
#endif
    bool signed_by_us(View data, View mac) const {
        if (mac.size()!=32) return false;
        unsigned char digest[32];
#ifdef _WIN32
        BCRYPT_HASH_HANDLE hash=nullptr;
        if (BCryptCreateHash(algorithm,&hash,nullptr,0,bytes(key),ULONG(key.size()),0)<0)
            return false;
        bool ok=BCryptHashData(hash,bytes(data),ULONG(data.size()),0)>=0 &&
                BCryptFinishHash(hash,digest,sizeof(digest),0)>=0;
        BCryptDestroyHash(hash);
        if (!ok) return false;
        unsigned diff=0;
        for (std::size_t i=0;i<32;++i) diff|=digest[i]^static_cast<unsigned char>(mac[i]);
        return diff==0;
#else
        unsigned len=0;
        auto input=reinterpret_cast<const unsigned char*>(data.data());
        if (!HMAC(EVP_sha256(),key.data(),int(key.size()),input,data.size(),digest,&len))
            return false;
        return len==32 && CRYPTO_memcmp(digest,mac.data(),32)==0;
#endif
    }
public:
    explicit Verifier(std::string secret) : key(std::move(secret)) {
        if (key.empty() || key.size()>0x7fffffff) throw std::runtime_error("JWT_SECRET length");
#ifdef _WIN32
        if (BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,
                                        BCRYPT_ALG_HANDLE_HMAC_FLAG)<0)
            throw std::runtime_error("HMAC provider failed");
#endif
    }
    Verifier(const Verifier&)=delete;
    Verifier& operator=(const Verifier&)=delete;
    ~Verifier() {
#ifdef _WIN32
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm,0);
#endif
    }

    Auth check(View token, Identity& who) const {
        if (token.empty()) return Auth::missing;
        auto first=token.find('.');
        if (first==View::npos) return Auth::bad;
        auto second=token.find('.',first+1);
        if (second==View::npos || token.size()-second!=44) return Auth::bad;
        std::string scratch;
        if (!unbase64(token.substr(second+1),scratch) ||
            !signed_by_us(token.substr(0,second),scratch)) return Auth::bad;
        if (!unbase64(token.substr(0,first),scratch)) return Auth::bad;
        Json head(scratch);
        auto h=head.root();
        if (!yyjson_is_obj(h)) return Auth::bad;
        std::size_t idx,count;
        yyjson_val *k,*v;
        bool alg=false;
        yyjson_obj_foreach(h,idx,count,k,v) {
            View name=text_of(k);
            if (name=="alg") {
                if (alg || text_of(v)!="HS256") return Auth::bad;
                alg=true;
            } else if (name=="crit" || name=="b64") return Auth::bad;
        }
        if (!alg || !unbase64(token.substr(first+1,second-first-1),scratch)) return Auth::bad;
        Json claims(scratch);
        auto obj=claims.root();
        if (!yyjson_is_obj(obj)) return Auth::bad;
        yyjson_val *sub=nullptr,*name=nullptr,*exp=nullptr;
        yyjson_obj_foreach(obj,idx,count,k,v) {
            auto field=text_of(k);
            auto slot=(field=="sub") ? &sub : (field=="username") ? &name :
                      (field=="exp") ? &exp : nullptr;
            if (slot) {
                if (*slot) return Auth::bad;
                *slot=v;
            }
        }
        double until=yyjson_get_num(exp);
        if (!yyjson_is_num(exp) || !std::isfinite(until) ||
            until<=static_cast<double>(std::time(nullptr))) return Auth::bad;
        if (!positive(text_of(sub),who.user) || !yyjson_is_str(name)) return Auth::payload;
        who.name.assign(text_of(name));
        return Auth::valid;
    }
};

// yyjson has already validated UTF-8. Count Unicode scalar values after
// trimming both ends. Preserve spaces, escapes and line breaks inside.
inline bool space(unsigned code) {
    return (code>=9 && code<=13) || code==32 || code==0x85 || code==0xa0 ||
           code==0x1680 || (code>=0x2000 && code<=0x200a) || code==0x2028 ||
           code==0x2029 || code==0x202f || code==0x205f || code==0x3000 ||
           code==0xfeff;
}
inline std::pair<View,std::size_t> trimmed(View s) {
    std::size_t begin=View::npos,end=0,total=0,kept=0;
    for (std::size_t i=0; i<s.size();) {
        auto at=i;
        unsigned ch=static_cast<unsigned char>(s[i++]);
        if (ch>=128) {
            unsigned n=(ch<224) ? 1 : (ch<240 ? 2 : 3);
            ch&=(1u<<(6-n))-1;
            while (n-- && i<s.size()) ch=(ch<<6)|(s[i++]&63);
        }
        if (!space(ch)) {
            if (begin==View::npos) begin=at;
            end=i;
            kept=total+1;
        }
        if (begin!=View::npos) ++total;
    }
    return {kept ? s.substr(begin,end-begin) : View{},kept};
}
} // namespace winnow
