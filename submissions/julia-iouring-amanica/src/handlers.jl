# Routing and the five endpoints. Each handler fills the response body buffer and returns the status.

const START = Ref(0.0)
const TXT = Buf(2048)       # decoded body of POST /posts
const BKEY = Buf(64)
const BF = Fields()

@inline function err!(body::Buf, status::Int, msg::String)
    reset!(body)
    putstr!(body, "{\"error\":\"")
    putstr!(body, msg)
    putstr!(body, "\"}")
    status
end

# Positive decimal integer in data[first:last], or -1.
function parse_id(data::Vector{UInt8}, first::Int, last::Int)
    (1 <= last - first + 1 <= 18) || return -1
    value = 0
    @inbounds for idx in first:last
        digit = data[idx]
        isdigitb(digit) || return -1
        value = value * 10 + Int(digit - 0x30)
    end
    value > 0 ? value : -1
end

function has_slash(data::Vector{UInt8}, first::Int, last::Int)
    @inbounds for idx in first:last
        data[idx] == UInt8('/') && return true
    end
    false
end

# (status, user_id) from the Authorization header.
function authenticate(data::Vector{UInt8}, req::Req)
    req.as == 0 && return (AUTH_MISSING, 0)
    bytes_startswith(data, req.as, req.ae, "Bearer ") || return (AUTH_MISSING, 0)
    token_start = req.as + 7
    @inbounds while token_start <= req.ae && data[token_start] == UInt8(' ')
        token_start += 1
    end
    token_start <= req.ae || return (AUTH_INVALID, 0)
    verify_jwt(data, token_start, req.ae, time())
end

function auth_error!(body::Buf, auth::Int)
    auth == AUTH_MISSING && return err!(body, 401, "missing bearer token")
    auth == AUTH_PAYLOAD && return err!(body, 401, "invalid token payload")
    err!(body, 401, "invalid or expired token")
end

function h_health!(body::Buf)
    if health_ok()
        putstr!(body, "{\"status\":\"ok\",\"db\":\"ok\",\"uptime_s\":")
        putint!(body, floor(Int, time() - START[]))
        pushb!(body, UInt8('}'))
        return 200
    end
    msg = db_errmsg()
    putstr!(body, "{\"status\":\"degraded\",\"db\":\"unreachable\",\"error\":")
    GC.@preserve msg putjsonstr!(body, pointer(msg), sizeof(msg))
    pushb!(body, UInt8('}'))
    503
end

h_feed!(body::Buf) = feed!(READ, body) ? 200 : err!(body, 500, "internal server error")

function h_post!(body::Buf, id::Int)
    found = post!(READ, body, id)
    found == 1 ? 200 : found == 0 ? err!(body, 404, "post not found") : err!(body, 500, "internal server error")
end

# One code point at text[pos]: (codepoint, nbytes); invalid UTF-8 gives (-1, 1).
@inline function utf8_at(text::Vector{UInt8}, pos::Int, last::Int)
    @inbounds lead = text[pos]
    lead < 0x80 && return (Int(lead), 1)
    nbytes = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc0 ? 2 : 0
    (nbytes == 0 || pos + nbytes - 1 > last) && return (-1, 1)
    codepoint = Int(lead & (0x7f >> nbytes))
    @inbounds for offset in 1:nbytes-1
        codepoint = (codepoint << 6) | Int(text[pos+offset] & 0x3f)
    end
    (codepoint, nbytes)
end

# String.prototype.trim whitespace and line terminators.
@inline isjsspace(codepoint::Int) =
    (0x09 <= codepoint <= 0x0d) || codepoint == 0x20 || codepoint == 0xa0 || codepoint == 0x1680 ||
    (0x2000 <= codepoint <= 0x200a) || codepoint == 0x2028 || codepoint == 0x2029 || codepoint == 0x202f ||
    codepoint == 0x205f || codepoint == 0x3000 || codepoint == 0xfeff

function h_create!(body::Buf, data::Vector{UInt8}, req::Req)
    auth, uid = authenticate(data, req)
    auth == AUTH_OK || return auth_error!(body, auth)
    scan_doc!(BF, BKEY, data, req.bs, req.bs + req.bl - 1, ("body",)) || return err!(body, 400, "malformed JSON body")
    (BF.isobject && BF.typ[1] == JT_STRING) || return err!(body, 400, "body is required")
    decode_string!(TXT, data, BF.vs[1], BF.ve[1])
    text = TXT.data
    first = 1; last = TXT.len
    while first <= last
        codepoint, nbytes = utf8_at(text, first, last)
        isjsspace(codepoint) || break
        first += nbytes
    end
    while last >= first
        lead_at = last
        @inbounds while lead_at > first && (text[lead_at] & 0xc0) == 0x80
            lead_at -= 1
        end
        codepoint, nbytes = utf8_at(text, lead_at, last)
        (lead_at + nbytes - 1 == last && isjsspace(codepoint)) || break
        last = lead_at - 1
    end
    last >= first || return err!(body, 400, "body is required")
    units = 0                                     # UTF-16 length, like JavaScript's .length
    @inbounds for idx in first:last
        byte = text[idx]
        (byte & 0xc0) == 0x80 && continue
        units += byte >= 0xf0 ? 2 : 1
    end
    units <= 500 || return err!(body, 400, "body must be at most 500 characters")
    W_ON[] && return GC.@preserve text w_add_post!(uid, pointer(text, first), last - first + 1, USERNAME)
    ok = GC.@preserve text create_post!(body, uid, pointer(text, first), last - first + 1, USERNAME)
    ok ? 201 : err!(body, 500, "internal server error")
end

function h_like!(body::Buf, data::Vector{UInt8}, req::Req, first::Int, last::Int)
    auth, uid = authenticate(data, req)
    auth == AUTH_OK || return auth_error!(body, auth)
    id = parse_id(data, first, last)
    id > 0 || return err!(body, 400, "invalid post id")
    exists = post_exists(READ, id)
    exists == 0 && return err!(body, 404, "post not found")
    exists < 0 && return err!(body, 500, "internal server error")
    W_ON[] && return w_add_like!(uid, id)
    lk = insert_like(uid, id)
    lk < 0 && return err!(body, 500, "internal server error")
    put_like!(body, lk, id)
end

# Like reply for lk (1 new, 2 already liked); returns the status.
function put_like!(body::Buf, lk::Int, id::Int)
    putstr!(body, lk == 1 ? "{\"liked\":true,\"already_liked\":false,\"post_id\":" :
                            "{\"liked\":true,\"already_liked\":true,\"post_id\":")
    putint!(body, id)
    pushb!(body, UInt8('}'))
    lk == 1 ? 201 : 200
end

function route!(body::Buf, data::Vector{UInt8}, req::Req)
    ps = req.ps; pe = req.pe
    if req.method == M_GET
        bytes_eq(data, ps, pe, "/feed") && return h_feed!(body)
        bytes_eq(data, ps, pe, "/health") && return h_health!(body)
        if bytes_startswith(data, ps, pe, "/posts/") && !has_slash(data, ps + 7, pe)
            id = parse_id(data, ps + 7, pe)
            id > 0 || return err!(body, 400, "invalid post id")
            return h_post!(body, id)
        end
    elseif req.method == M_POST
        bytes_eq(data, ps, pe, "/posts") && return h_create!(body, data, req)
        if bytes_startswith(data, ps, pe, "/posts/") && pe - ps + 1 >= 12 &&
           bytes_eq(data, pe - 4, pe, "/like") && !has_slash(data, ps + 7, pe - 5)
            return h_like!(body, data, req, ps + 7, pe - 5)
        end
    end
    err!(body, 404, "not found")
end

const RESP = Buf(32768)

function handle!(out::Buf, data::Vector{UInt8}, req::Req)
    reset!(RESP)
    status = try
        route!(RESP, data, req)
    catch ex
        @error "handler failed" exception = (ex, catch_backtrace())
        err!(RESP, 500, "internal server error")
    end
    status == DEFER && return true          # the writer thread's batch answers it (uring.jl)
    write_response!(out, status, RESP, req.keepalive)
    false
end
