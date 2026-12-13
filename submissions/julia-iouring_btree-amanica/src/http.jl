# HTTP/1.1 request parsing in place over the connection's read buffer (no copies, no Strings).

const M_OTHER = 0
const M_GET = 1
const M_POST = 2

mutable struct Req
    method::Int
    ps::Int; pe::Int        # path, query string stripped
    as::Int; ae::Int        # Authorization value (as == 0: absent)
    bs::Int; bl::Int        # body start, length
    keepalive::Bool
    next::Int               # index just past this request
end
Req() = Req(0, 0, 0, 0, 0, 0, 0, true, 0)

const MAX_HEADER = 65536

@inline lower(byte::UInt8) = (0x41 <= byte <= 0x5a) ? byte + 0x20 : byte

# data[from:to] equals the lowercase literal, ignoring ASCII case.
function ieq(data::Vector{UInt8}, from::Int, to::Int, lit::String)
    to - from + 1 == sizeof(lit) || return false
    @inbounds for k in 0:to-from
        lower(data[from+k]) == codeunit(lit, k + 1) || return false
    end
    true
end

function icontains(data::Vector{UInt8}, from::Int, to::Int, lit::String)
    litlen = sizeof(lit)
    for i in from:to-litlen+1
        ieq(data, i, i + litlen - 1, lit) && return true
    end
    false
end

@inline function bytes_eq(data::Vector{UInt8}, from::Int, to::Int, lit::String)
    to - from + 1 == sizeof(lit) || return false
    @inbounds for k in 0:to-from
        data[from+k] == codeunit(lit, k + 1) || return false
    end
    true
end

@inline function bytes_startswith(data::Vector{UInt8}, from::Int, to::Int, lit::String)
    to - from + 1 >= sizeof(lit) && bytes_eq(data, from, from + sizeof(lit) - 1, lit)
end

# Parses one request starting at data[pos], with data up to data[len].
# Returns 1 (complete, fields in req), 0 (need more bytes) or -1 (malformed).
function parse_req!(req::Req, data::Vector{UInt8}, pos::Int, len::Int)
    hend = 0                 # index of the final '\n' of "\r\n\r\n"
    i = pos
    @inbounds while i + 3 <= len
        if data[i+3] == 0x0a && data[i+2] == 0x0d && data[i+1] == 0x0a && data[i] == 0x0d
            hend = i + 3
            break
        end
        i += 1
    end
    if hend == 0
        return len - pos + 1 > MAX_HEADER ? -1 : 0
    end

    # request line: METHOD SP target SP HTTP/1.x CRLF
    i = pos
    @inbounds while i <= hend && data[i] != UInt8(' ')
        i += 1
    end
    req.method = bytes_eq(data, pos, i - 1, "GET") ? M_GET : bytes_eq(data, pos, i - 1, "POST") ? M_POST : M_OTHER
    target_start = i + 1
    i = target_start
    @inbounds while i <= hend && data[i] != UInt8(' ') && data[i] != 0x0d
        i += 1
    end
    target_end = i - 1
    (i <= hend && @inbounds(data[i]) == UInt8(' ')) || return -1
    version_start = i + 1
    bytes_eq(data, version_start, version_start + 7, "HTTP/1.1") || bytes_eq(data, version_start, version_start + 7, "HTTP/1.0") || return -1
    http11 = @inbounds data[version_start+7] == UInt8('1')
    req.ps = target_start
    qmark = target_start
    @inbounds while qmark <= target_end && data[qmark] != UInt8('?')
        qmark += 1
    end
    req.pe = qmark - 1
    i = version_start + 8
    @inbounds (data[i] == 0x0d && data[i+1] == 0x0a) || return -1
    i += 2

    req.as = 0; req.ae = 0
    clen = 0
    conn_close = false
    conn_keep = false
    while i < hend - 1            # one header line per iteration; the last CRLF is the blank line
        line_start = i
        @inbounds while data[i] != 0x0d
            i += 1
        end
        line_end = i - 1
        i += 2
        colon = line_start
        @inbounds while colon <= line_end && data[colon] != UInt8(':')
            colon += 1
        end
        colon <= line_end || return -1
        value_start = colon + 1
        @inbounds while value_start <= line_end && (data[value_start] == UInt8(' ') || data[value_start] == 0x09)
            value_start += 1
        end
        value_end = line_end
        @inbounds while value_end >= value_start && (data[value_end] == UInt8(' ') || data[value_end] == 0x09)
            value_end -= 1
        end
        nlen = colon - line_start
        if nlen == 14 && ieq(data, line_start, colon - 1, "content-length")
            value_start <= value_end || return -1
            clen = 0
            @inbounds for k in value_start:value_end
                isdigitb(data[k]) || return -1
                clen = clen * 10 + Int(data[k] - 0x30)
                clen > (1 << 24) && return -1
            end
        elseif nlen == 13 && ieq(data, line_start, colon - 1, "authorization")
            req.as = value_start; req.ae = value_end
        elseif nlen == 10 && ieq(data, line_start, colon - 1, "connection")
            icontains(data, value_start, value_end, "close") && (conn_close = true)
            icontains(data, value_start, value_end, "keep-alive") && (conn_keep = true)
        elseif nlen == 17 && ieq(data, line_start, colon - 1, "transfer-encoding")
            return -1                 # chunked request bodies are not supported
        end
    end
    hend + clen <= len || return 0
    req.bs = hend + 1
    req.bl = clen
    req.keepalive = http11 ? !conn_close : conn_keep
    req.next = hend + clen + 1
    1
end

status_line(status::Int) =
    status == 200 ? "HTTP/1.1 200 OK\r\n" :
    status == 201 ? "HTTP/1.1 201 Created\r\n" :
    status == 400 ? "HTTP/1.1 400 Bad Request\r\n" :
    status == 401 ? "HTTP/1.1 401 Unauthorized\r\n" :
    status == 404 ? "HTTP/1.1 404 Not Found\r\n" :
    status == 503 ? "HTTP/1.1 503 Service Unavailable\r\n" :
    "HTTP/1.1 500 Internal Server Error\r\n"

function write_response!(out::Buf, status::Int, body::Buf, keepalive::Bool)
    putstr!(out, status_line(status))
    putstr!(out, "Content-Type: application/json\r\nContent-Length: ")
    putint!(out, body.len)
    keepalive || putstr!(out, "\r\nConnection: close")
    putstr!(out, "\r\n\r\n")
    putbuf!(out, body)
end
