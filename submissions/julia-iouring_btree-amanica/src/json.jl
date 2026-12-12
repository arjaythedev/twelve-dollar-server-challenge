# Minimal JSON reader: validates a whole document and picks out a few top-level object fields.
# Positions are 1-based indices into a byte vector; `to` is the last valid index.

const JT_MISSING = 0
const JT_STRING = 1
const JT_NUMBER = 2
const JT_OTHER = 3

const MAXFIELDS = 3

# Result of scanning a top-level object for up to MAXFIELDS wanted keys (last duplicate wins).
mutable struct Fields
    isobject::Bool
    typ::Vector{Int}
    vs::Vector{Int}       # value span (raw, strings include their quotes)
    ve::Vector{Int}
end
Fields() = Fields(false, zeros(Int, MAXFIELDS), zeros(Int, MAXFIELDS), zeros(Int, MAXFIELDS))

@inline isws(byte::UInt8) = byte == 0x20 || byte == 0x09 || byte == 0x0a || byte == 0x0d
@inline function skipws(data::Vector{UInt8}, pos::Int, to::Int)
    @inbounds while pos <= to && isws(data[pos])
        pos += 1
    end
    pos
end
@inline isdigitb(byte::UInt8) = 0x30 <= byte <= 0x39
@inline function ishex(byte::UInt8)
    isdigitb(byte) || (0x61 <= byte <= 0x66) || (0x41 <= byte <= 0x46)
end

# Each scan_* returns the index just past the value, or 0 on a syntax error.
function scan_string(data::Vector{UInt8}, pos::Int, to::Int)
    @inbounds begin
        (pos <= to && data[pos] == UInt8('"')) || return 0
        pos += 1
        while pos <= to
            byte = data[pos]
            if byte == UInt8('"')
                return pos + 1
            elseif byte == UInt8('\\')
                pos + 1 <= to || return 0
                escaped = data[pos+1]
                if escaped == UInt8('u')
                    pos + 5 <= to || return 0
                    for k in 2:5
                        ishex(data[pos+k]) || return 0
                    end
                    pos += 6
                elseif escaped in (UInt8('"'), UInt8('\\'), UInt8('/'), UInt8('b'), UInt8('f'), UInt8('n'), UInt8('r'), UInt8('t'))
                    pos += 2
                else
                    return 0
                end
            elseif byte < 0x20
                return 0
            else
                pos += 1
            end
        end
    end
    0
end

function scan_number(data::Vector{UInt8}, pos::Int, to::Int)
    @inbounds begin
        pos <= to && data[pos] == UInt8('-') && (pos += 1)
        pos <= to || return 0
        if data[pos] == UInt8('0')
            pos += 1
        elseif isdigitb(data[pos])
            while pos <= to && isdigitb(data[pos]); pos += 1; end
        else
            return 0
        end
        if pos <= to && data[pos] == UInt8('.')
            pos += 1
            (pos <= to && isdigitb(data[pos])) || return 0
            while pos <= to && isdigitb(data[pos]); pos += 1; end
        end
        if pos <= to && (data[pos] == UInt8('e') || data[pos] == UInt8('E'))
            pos += 1
            pos <= to && (data[pos] == UInt8('+') || data[pos] == UInt8('-')) && (pos += 1)
            (pos <= to && isdigitb(data[pos])) || return 0
            while pos <= to && isdigitb(data[pos]); pos += 1; end
        end
    end
    pos
end

@inline function scan_lit(data::Vector{UInt8}, pos::Int, to::Int, lit::String)
    nbytes = sizeof(lit)
    pos + nbytes - 1 <= to || return 0
    @inbounds for k in 1:nbytes
        data[pos+k-1] == codeunit(lit, k) || return 0
    end
    pos + nbytes
end

function scan_value(data::Vector{UInt8}, pos::Int, to::Int, depth::Int)
    depth > 64 && return 0
    pos > to && return 0
    @inbounds byte = data[pos]
    if byte == UInt8('"')
        return scan_string(data, pos, to)
    elseif byte == UInt8('{')
        pos = skipws(data, pos + 1, to)
        pos <= to || return 0
        @inbounds data[pos] == UInt8('}') && return pos + 1
        while true
            pos = scan_string(data, pos, to); pos == 0 && return 0
            pos = skipws(data, pos, to)
            (pos <= to && @inbounds(data[pos]) == UInt8(':')) || return 0
            pos = skipws(data, pos + 1, to)
            pos = scan_value(data, pos, to, depth + 1); pos == 0 && return 0
            pos = skipws(data, pos, to)
            pos <= to || return 0
            @inbounds sep = data[pos]
            sep == UInt8('}') && return pos + 1
            sep == UInt8(',') || return 0
            pos = skipws(data, pos + 1, to)
        end
    elseif byte == UInt8('[')
        pos = skipws(data, pos + 1, to)
        pos <= to || return 0
        @inbounds data[pos] == UInt8(']') && return pos + 1
        while true
            pos = scan_value(data, pos, to, depth + 1); pos == 0 && return 0
            pos = skipws(data, pos, to)
            pos <= to || return 0
            @inbounds sep = data[pos]
            sep == UInt8(']') && return pos + 1
            sep == UInt8(',') || return 0
            pos = skipws(data, pos + 1, to)
        end
    elseif byte == UInt8('-') || isdigitb(byte)
        return scan_number(data, pos, to)
    elseif byte == UInt8('t')
        return scan_lit(data, pos, to, "true")
    elseif byte == UInt8('f')
        return scan_lit(data, pos, to, "false")
    elseif byte == UInt8('n')
        return scan_lit(data, pos, to, "null")
    end
    0
end

@inline function hexval(byte::UInt8)
    byte <= 0x39 ? Int(byte - 0x30) : byte >= 0x61 ? Int(byte - 0x61 + 10) : Int(byte - 0x41 + 10)
end
@inline function hex4(data::Vector{UInt8}, pos::Int)
    @inbounds (hexval(data[pos]) << 12) | (hexval(data[pos+1]) << 8) | (hexval(data[pos+2]) << 4) | hexval(data[pos+3])
end

function pututf8!(buf::Buf, cp::Int)
    if cp < 0x80
        pushb!(buf, cp % UInt8)
    elseif cp < 0x800
        pushb!(buf, (0xc0 | (cp >> 6)) % UInt8)
        pushb!(buf, (0x80 | (cp & 0x3f)) % UInt8)
    elseif cp < 0x10000
        pushb!(buf, (0xe0 | (cp >> 12)) % UInt8)
        pushb!(buf, (0x80 | ((cp >> 6) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | (cp & 0x3f)) % UInt8)
    else
        pushb!(buf, (0xf0 | (cp >> 18)) % UInt8)
        pushb!(buf, (0x80 | ((cp >> 12) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | ((cp >> 6) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | (cp & 0x3f)) % UInt8)
    end
end

# Decodes an already-validated JSON string data[from:to] (quotes included) into buf as UTF-8.
# A lone surrogate becomes U+FFFD.
function decode_string!(buf::Buf, data::Vector{UInt8}, from::Int, to::Int)
    reset!(buf)
    pos = from + 1
    last = to - 1
    @inbounds while pos <= last
        byte = data[pos]
        if byte != UInt8('\\')
            pushb!(buf, byte); pos += 1
            continue
        end
        escaped = data[pos+1]
        if escaped == UInt8('u')
            cp = hex4(data, pos + 2); pos += 6
            if 0xd800 <= cp <= 0xdbff && pos + 5 <= last && data[pos] == UInt8('\\') && data[pos+1] == UInt8('u')
                lo = hex4(data, pos + 2)
                if 0xdc00 <= lo <= 0xdfff
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00); pos += 6
                end
            end
            (0xd800 <= cp <= 0xdfff) && (cp = 0xfffd)
            pututf8!(buf, cp)
        else
            pushb!(buf, escaped == UInt8('n') ? 0x0a : escaped == UInt8('t') ? 0x09 : escaped == UInt8('r') ? 0x0d :
                      escaped == UInt8('b') ? 0x08 : escaped == UInt8('f') ? 0x0c : escaped)
            pos += 2
        end
    end
    nothing
end

# Validates data[from:to] as one JSON document. If it is an object, records the top-level fields named in
# `keys` into fields. Returns false on a syntax error. `key` is scratch for decoding key names.
function scan_doc!(fields::Fields, key::Buf, data::Vector{UInt8}, from::Int, to::Int, keys::NTuple{N,String}) where {N}
    fields.isobject = false
    fill!(fields.typ, JT_MISSING)
    pos = skipws(data, from, to)
    pos <= to || return false
    @inbounds if data[pos] != UInt8('{')
        after = scan_value(data, pos, to, 0)
        return after != 0 && skipws(data, after, to) > to
    end
    fields.isobject = true
    pos = skipws(data, pos + 1, to)
    pos <= to || return false
    @inbounds if data[pos] == UInt8('}')
        return skipws(data, pos + 1, to) > to
    end
    while true
        key_start = pos
        pos = scan_string(data, pos, to); pos == 0 && return false
        key_end = pos - 1
        pos = skipws(data, pos, to)
        (pos <= to && @inbounds(data[pos]) == UInt8(':')) || return false
        pos = skipws(data, pos + 1, to)
        value_start = pos
        pos = scan_value(data, pos, to, 1); pos == 0 && return false
        value_end = pos - 1
        decode_string!(key, data, key_start, key_end)
        for k in 1:N
            if bufeq(key, keys[k])
                @inbounds byte = data[value_start]
                fields.typ[k] = byte == UInt8('"') ? JT_STRING : (byte == UInt8('-') || isdigitb(byte)) ? JT_NUMBER : JT_OTHER
                fields.vs[k] = value_start
                fields.ve[k] = value_end
            end
        end
        pos = skipws(data, pos, to)
        pos <= to || return false
        @inbounds sep = data[pos]
        sep == UInt8('}') && return skipws(data, pos + 1, to) > to
        sep == UInt8(',') || return false
        pos = skipws(data, pos + 1, to)
    end
end

function bufeq(buf::Buf, str::String)
    buf.len == sizeof(str) || return false
    @inbounds for k in 1:buf.len
        buf.data[k] == codeunit(str, k) || return false
    end
    true
end

# Parses a validated JSON number span as Float64 (integers fast; others via Base.parse).
function number_value(data::Vector{UInt8}, from::Int, to::Int)
    neg = data[from] == UInt8('-')
    pos = neg ? from + 1 : from
    value = 0
    @inbounds while pos <= to && isdigitb(data[pos]) && value < 1_000_000_000_000_000
        value = value * 10 + Int(data[pos] - 0x30)
        pos += 1
    end
    if pos > to
        return Float64(neg ? -value : value)
    end
    parse(Float64, String(data[from:to]))
end
