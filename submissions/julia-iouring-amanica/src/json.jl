# Minimal JSON reader: validates a whole document and picks out a few top-level object fields.
# Positions are 1-based indices into a byte vector; `last` is the last valid index.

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
@inline function skipws(data::Vector{UInt8}, pos::Int, last::Int)
    @inbounds while pos <= last && isws(data[pos])
        pos += 1
    end
    pos
end
@inline isdigitb(byte::UInt8) = 0x30 <= byte <= 0x39
@inline function ishex(byte::UInt8)
    isdigitb(byte) || (0x61 <= byte <= 0x66) || (0x41 <= byte <= 0x46)
end

# Each scan_* returns the index just past the value, or 0 on a syntax error.
function scan_string(data::Vector{UInt8}, pos::Int, last::Int)
    @inbounds begin
        (pos <= last && data[pos] == UInt8('"')) || return 0
        pos += 1
        while pos <= last
            byte = data[pos]
            if byte == UInt8('"')
                return pos + 1
            elseif byte == UInt8('\\')
                pos + 1 <= last || return 0
                escape = data[pos+1]
                if escape == UInt8('u')
                    pos + 5 <= last || return 0
                    for hex_at in 2:5
                        ishex(data[pos+hex_at]) || return 0
                    end
                    pos += 6
                elseif escape in (UInt8('"'), UInt8('\\'), UInt8('/'), UInt8('b'), UInt8('f'), UInt8('n'), UInt8('r'), UInt8('t'))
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

function scan_number(data::Vector{UInt8}, pos::Int, last::Int)
    @inbounds begin
        pos <= last && data[pos] == UInt8('-') && (pos += 1)
        pos <= last || return 0
        if data[pos] == UInt8('0')
            pos += 1
        elseif isdigitb(data[pos])
            while pos <= last && isdigitb(data[pos]); pos += 1; end
        else
            return 0
        end
        if pos <= last && data[pos] == UInt8('.')
            pos += 1
            (pos <= last && isdigitb(data[pos])) || return 0
            while pos <= last && isdigitb(data[pos]); pos += 1; end
        end
        if pos <= last && (data[pos] == UInt8('e') || data[pos] == UInt8('E'))
            pos += 1
            pos <= last && (data[pos] == UInt8('+') || data[pos] == UInt8('-')) && (pos += 1)
            (pos <= last && isdigitb(data[pos])) || return 0
            while pos <= last && isdigitb(data[pos]); pos += 1; end
        end
    end
    pos
end

@inline function scan_lit(data::Vector{UInt8}, pos::Int, last::Int, lit::String)
    litlen = sizeof(lit)
    pos + litlen - 1 <= last || return 0
    @inbounds for offset in 1:litlen
        data[pos+offset-1] == codeunit(lit, offset) || return 0
    end
    pos + litlen
end

function scan_value(data::Vector{UInt8}, pos::Int, last::Int, depth::Int)
    depth > 64 && return 0
    pos > last && return 0
    @inbounds byte = data[pos]
    if byte == UInt8('"')
        return scan_string(data, pos, last)
    elseif byte == UInt8('{')
        pos = skipws(data, pos + 1, last)
        pos <= last || return 0
        @inbounds data[pos] == UInt8('}') && return pos + 1
        while true
            pos = scan_string(data, pos, last); pos == 0 && return 0
            pos = skipws(data, pos, last)
            (pos <= last && @inbounds(data[pos]) == UInt8(':')) || return 0
            pos = skipws(data, pos + 1, last)
            pos = scan_value(data, pos, last, depth + 1); pos == 0 && return 0
            pos = skipws(data, pos, last)
            pos <= last || return 0
            @inbounds sep = data[pos]
            sep == UInt8('}') && return pos + 1
            sep == UInt8(',') || return 0
            pos = skipws(data, pos + 1, last)
        end
    elseif byte == UInt8('[')
        pos = skipws(data, pos + 1, last)
        pos <= last || return 0
        @inbounds data[pos] == UInt8(']') && return pos + 1
        while true
            pos = scan_value(data, pos, last, depth + 1); pos == 0 && return 0
            pos = skipws(data, pos, last)
            pos <= last || return 0
            @inbounds sep = data[pos]
            sep == UInt8(']') && return pos + 1
            sep == UInt8(',') || return 0
            pos = skipws(data, pos + 1, last)
        end
    elseif byte == UInt8('-') || isdigitb(byte)
        return scan_number(data, pos, last)
    elseif byte == UInt8('t')
        return scan_lit(data, pos, last, "true")
    elseif byte == UInt8('f')
        return scan_lit(data, pos, last, "false")
    elseif byte == UInt8('n')
        return scan_lit(data, pos, last, "null")
    end
    0
end

@inline function hexval(byte::UInt8)
    byte <= 0x39 ? Int(byte - 0x30) : byte >= 0x61 ? Int(byte - 0x61 + 10) : Int(byte - 0x41 + 10)
end
@inline function hex4(data::Vector{UInt8}, pos::Int)
    @inbounds (hexval(data[pos]) << 12) | (hexval(data[pos+1]) << 8) | (hexval(data[pos+2]) << 4) | hexval(data[pos+3])
end

function pututf8!(buf::Buf, codepoint::Int)
    if codepoint < 0x80
        pushb!(buf, codepoint % UInt8)
    elseif codepoint < 0x800
        pushb!(buf, (0xc0 | (codepoint >> 6)) % UInt8)
        pushb!(buf, (0x80 | (codepoint & 0x3f)) % UInt8)
    elseif codepoint < 0x10000
        pushb!(buf, (0xe0 | (codepoint >> 12)) % UInt8)
        pushb!(buf, (0x80 | ((codepoint >> 6) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | (codepoint & 0x3f)) % UInt8)
    else
        pushb!(buf, (0xf0 | (codepoint >> 18)) % UInt8)
        pushb!(buf, (0x80 | ((codepoint >> 12) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | ((codepoint >> 6) & 0x3f)) % UInt8)
        pushb!(buf, (0x80 | (codepoint & 0x3f)) % UInt8)
    end
end

# Decodes an already-validated JSON string data[first:last] (quotes included) into buf as UTF-8.
# A lone surrogate becomes U+FFFD.
function decode_string!(buf::Buf, data::Vector{UInt8}, first::Int, last::Int)
    reset!(buf)
    pos = first + 1
    content_end = last - 1
    @inbounds while pos <= content_end
        byte = data[pos]
        if byte != UInt8('\\')
            pushb!(buf, byte); pos += 1
            continue
        end
        escape = data[pos+1]
        if escape == UInt8('u')
            codepoint = hex4(data, pos + 2); pos += 6
            if 0xd800 <= codepoint <= 0xdbff && pos + 5 <= content_end && data[pos] == UInt8('\\') && data[pos+1] == UInt8('u')
                low = hex4(data, pos + 2)
                if 0xdc00 <= low <= 0xdfff
                    codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (low - 0xdc00); pos += 6
                end
            end
            (0xd800 <= codepoint <= 0xdfff) && (codepoint = 0xfffd)
            pututf8!(buf, codepoint)
        else
            pushb!(buf, escape == UInt8('n') ? 0x0a : escape == UInt8('t') ? 0x09 : escape == UInt8('r') ? 0x0d :
                        escape == UInt8('b') ? 0x08 : escape == UInt8('f') ? 0x0c : escape)
            pos += 2
        end
    end
    nothing
end

# Validates data[first:last] as one JSON document. If it is an object, records the top-level fields named in
# `keys` into fields. Returns false on a syntax error. `key` is scratch for decoding key names.
function scan_doc!(fields::Fields, key::Buf, data::Vector{UInt8}, first::Int, last::Int, keys::NTuple{NKeys,String}) where {NKeys}
    fields.isobject = false
    fill!(fields.typ, JT_MISSING)
    pos = skipws(data, first, last)
    pos <= last || return false
    @inbounds if data[pos] != UInt8('{')
        after = scan_value(data, pos, last, 0)
        return after != 0 && skipws(data, after, last) > last
    end
    fields.isobject = true
    pos = skipws(data, pos + 1, last)
    pos <= last || return false
    @inbounds if data[pos] == UInt8('}')
        return skipws(data, pos + 1, last) > last
    end
    while true
        key_start = pos
        pos = scan_string(data, pos, last); pos == 0 && return false
        key_end = pos - 1
        pos = skipws(data, pos, last)
        (pos <= last && @inbounds(data[pos]) == UInt8(':')) || return false
        pos = skipws(data, pos + 1, last)
        value_start = pos
        pos = scan_value(data, pos, last, 1); pos == 0 && return false
        value_end = pos - 1
        decode_string!(key, data, key_start, key_end)
        for field in 1:NKeys
            if bufeq(key, keys[field])
                @inbounds first_byte = data[value_start]
                fields.typ[field] = first_byte == UInt8('"') ? JT_STRING :
                    (first_byte == UInt8('-') || isdigitb(first_byte)) ? JT_NUMBER : JT_OTHER
                fields.vs[field] = value_start
                fields.ve[field] = value_end
            end
        end
        pos = skipws(data, pos, last)
        pos <= last || return false
        @inbounds sep = data[pos]
        sep == UInt8('}') && return skipws(data, pos + 1, last) > last
        sep == UInt8(',') || return false
        pos = skipws(data, pos + 1, last)
    end
end

function bufeq(buf::Buf, str::String)
    buf.len == sizeof(str) || return false
    @inbounds for idx in 1:buf.len
        buf.data[idx] == codeunit(str, idx) || return false
    end
    true
end

# Parses a validated JSON number span as Float64 (integers fast; others via Base.parse).
function number_value(data::Vector{UInt8}, first::Int, last::Int)
    neg = data[first] == UInt8('-')
    pos = neg ? first + 1 : first
    value = 0
    @inbounds while pos <= last && isdigitb(data[pos]) && value < 1_000_000_000_000_000
        value = value * 10 + Int(data[pos] - 0x30)
        pos += 1
    end
    if pos > last
        return Float64(neg ? -value : value)
    end
    parse(Float64, String(data[first:last]))
end
