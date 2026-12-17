# HS256 JWT verification. Every token's signature is recomputed (rule 5: no remembered verifications).

const LIBCRYPTO = "libcrypto.so.3"
const JWT_KEY = UInt8[]
const EVP_SHA256 = Ref{Ptr{Cvoid}}(C_NULL)

const AUTH_OK = 0
const AUTH_MISSING = 1     # 401 missing bearer token
const AUTH_INVALID = 2     # 401 invalid or expired token
const AUTH_PAYLOAD = 3     # 401 invalid token payload

const MAC = zeros(UInt8, 32)
const JSIG = Buf(64)
const JHDR = Buf(256)
const JPAY = Buf(512)
const JSUB = Buf(32)
const JKEY = Buf(64)
const JF = Fields()
const USERNAME = Buf(128)  # decoded username of the last verified token

# One HMAC context keyed once at startup, re-initialised per token (PLAN 7.1): the one-shot HMAC() of
# OpenSSL 3 sets up a context and hashes both key pads on every call, 2.0 vs 0.66 µs (dev/jwtbench.jl).
# Every token's MAC is still computed in full. JR_HMAC=oneshot: HMAC() per call, for dev A/B.
const HMAC_ONESHOT = get(ENV, "JR_HMAC", "") == "oneshot"
const HCTX = Ref{Ptr{Cvoid}}(C_NULL)

function init_jwt(secret::String)
    append!(empty!(JWT_KEY), codeunits(secret))
    EVP_SHA256[] = ccall((:EVP_sha256, LIBCRYPTO), Ptr{Cvoid}, ())
    HCTX[] = ccall((:HMAC_CTX_new, LIBCRYPTO), Ptr{Cvoid}, ())
    HCTX[] == C_NULL && error("HMAC_CTX_new failed")
    ccall((:HMAC_Init_ex, LIBCRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Cint, Ptr{Cvoid}, Ptr{Cvoid}),
        HCTX[], JWT_KEY, length(JWT_KEY), EVP_SHA256[], C_NULL) == 1 || error("HMAC_Init_ex failed")
    nothing
end

const B64URL = let table = fill(Int8(-1), 256)
    for (index, char) in enumerate("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")
        table[UInt8(char)+1] = Int8(index - 1)
    end
    table
end

function b64url_decode!(out::Buf, data::Vector{UInt8}, first::Int, last::Int)
    reset!(out)
    @inbounds while last >= first && data[last] == UInt8('=')      # tolerate padding
        last -= 1
    end
    count = last - first + 1
    count % 4 == 1 && return false
    acc = UInt32(0)
    bits = 0
    @inbounds for idx in first:last
        sextet = B64URL[data[idx]+1]
        sextet < 0 && return false
        acc = (acc << 6) | UInt32(sextet)
        bits += 6
        if bits >= 8
            bits -= 8
            pushb!(out, ((acc >> bits) & 0xff) % UInt8)
        end
    end
    true
end

@inline function str_is(fields::Fields, field::Int, data::Vector{UInt8}, scratch::Buf, lit::String)
    fields.typ[field] == JT_STRING || return false
    decode_string!(scratch, data, fields.vs[field], fields.ve[field])
    bufeq(scratch, lit)
end

# Verifies the token data[first:last]. Returns (status, user_id); on AUTH_OK the username is in USERNAME.
function verify_jwt(data::Vector{UInt8}, first::Int, last::Int, now::Float64)
    dot1 = 0; dot2 = 0
    @inbounds for idx in first:last
        if data[idx] == UInt8('.')
            if dot1 == 0
                dot1 = idx
            elseif dot2 == 0
                dot2 = idx
            else
                return (AUTH_INVALID, 0)
            end
        end
    end
    (dot1 > first && dot2 > dot1 + 1 && dot2 < last) || return (AUTH_INVALID, 0)

    b64url_decode!(JHDR, data, first, dot1 - 1) || return (AUTH_INVALID, 0)
    scan_doc!(JF, JKEY, JHDR.data, 1, JHDR.len, ("alg",)) || return (AUTH_INVALID, 0)
    (JF.isobject && str_is(JF, 1, JHDR.data, JKEY, "HS256")) || return (AUTH_INVALID, 0)

    b64url_decode!(JSIG, data, dot2 + 1, last) || return (AUTH_INVALID, 0)
    JSIG.len == 32 || return (AUTH_INVALID, 0)
    if HMAC_ONESHOT
        GC.@preserve data ccall((:HMAC, LIBCRYPTO), Ptr{UInt8},
            (Ptr{Cvoid}, Ptr{UInt8}, Cint, Ptr{UInt8}, Csize_t, Ptr{UInt8}, Ptr{Cuint}),
            EVP_SHA256[], JWT_KEY, length(JWT_KEY), pointer(data, first), dot2 - first, MAC, C_NULL)
    else
        ctx = HCTX[]                # Init_ex with a NULL key: same key, pads already hashed
        ok = ccall((:HMAC_Init_ex, LIBCRYPTO), Cint, (Ptr{Cvoid}, Ptr{Cvoid}, Cint, Ptr{Cvoid}, Ptr{Cvoid}),
                ctx, C_NULL, 0, C_NULL, C_NULL) == 1
        ok &= GC.@preserve data ccall((:HMAC_Update, LIBCRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Csize_t),
                ctx, pointer(data, first), dot2 - first) == 1
        ok &= ccall((:HMAC_Final, LIBCRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Ptr{Cuint}), ctx, MAC, C_NULL) == 1
        ok || return (AUTH_INVALID, 0)
    end
    diff = 0x00
    @inbounds for idx in 1:32
        diff |= MAC[idx] ⊻ JSIG.data[idx]
    end
    diff == 0x00 || return (AUTH_INVALID, 0)

    b64url_decode!(JPAY, data, dot1 + 1, dot2 - 1) || return (AUTH_INVALID, 0)
    scan_doc!(JF, JKEY, JPAY.data, 1, JPAY.len, ("exp", "sub", "username")) || return (AUTH_INVALID, 0)
    JF.isobject || return (AUTH_INVALID, 0)
    JF.typ[1] == JT_NUMBER || return (AUTH_INVALID, 0)
    number_value(JPAY.data, JF.vs[1], JF.ve[1]) > now || return (AUTH_INVALID, 0)

    JF.typ[2] == JT_STRING || return (AUTH_PAYLOAD, 0)
    decode_string!(JSUB, JPAY.data, JF.vs[2], JF.ve[2])
    uid = 0
    (1 <= JSUB.len <= 18) || return (AUTH_PAYLOAD, 0)
    @inbounds for idx in 1:JSUB.len
        digit = JSUB.data[idx]
        isdigitb(digit) || return (AUTH_PAYLOAD, 0)
        uid = uid * 10 + Int(digit - 0x30)
    end
    uid > 0 || return (AUTH_PAYLOAD, 0)
    JF.typ[3] == JT_STRING || return (AUTH_PAYLOAD, 0)
    decode_string!(USERNAME, JPAY.data, JF.vs[3], JF.ve[3])
    (AUTH_OK, uid)
end
