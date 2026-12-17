# Growable byte buffer that is reused across requests (reset!, never reallocated once warm).

mutable struct Buf
    data::Vector{UInt8}
    len::Int
end
Buf(capacity::Int = 4096) = Buf(Vector{UInt8}(undef, capacity), 0)

@inline reset!(buf::Buf) = (buf.len = 0; nothing)

@inline function reserve!(buf::Buf, count::Int)
    need = buf.len + count
    if need > length(buf.data)
        resize!(buf.data, max(need, 2 * length(buf.data)))
    end
    nothing
end

@inline function pushb!(buf::Buf, byte::UInt8)
    reserve!(buf, 1)
    buf.len += 1
    @inbounds buf.data[buf.len] = byte
    nothing
end
@inline pushb!(buf::Buf, char::Char) = pushb!(buf, UInt8(char))

@inline function putraw!(buf::Buf, src::Ptr{UInt8}, count::Int)
    count <= 0 && return nothing
    reserve!(buf, count)
    GC.@preserve buf unsafe_copyto!(pointer(buf.data, buf.len + 1), src, count)
    buf.len += count
    nothing
end
@inline putraw!(buf::Buf, src::Vector{UInt8}, start::Int, count::Int) = GC.@preserve src putraw!(buf, pointer(src, start), count)
@inline putstr!(buf::Buf, str::String) = GC.@preserve str putraw!(buf, pointer(str), sizeof(str))
@inline putbuf!(buf::Buf, other::Buf) = putraw!(buf, other.data, 1, other.len)

function putint!(buf::Buf, value::Int)
    if value < 0
        pushb!(buf, UInt8('-'))
        value = -value
    end
    ndig = ndigits(value)
    reserve!(buf, ndig)
    pos = buf.len + ndig
    @inbounds while true
        buf.data[pos] = UInt8('0') + (value % 10) % UInt8
        value ÷= 10
        pos -= 1
        value == 0 && break
    end
    buf.len += ndig
    nothing
end

const HEXDIGITS = b"0123456789abcdef"

# Does any of the 8 bytes of word need escaping: < 0x20, '"' or '\'? (SWAR: the high bit of a byte of the
# result is set for such a byte; a borrow can flag bytes after a real one, never without one.)
@inline function needs_escape(word::UInt64)
    lo = 0x0101010101010101
    hi = 0x8080808080808080
    ctl = (word - 0x20 * lo) & ~word                         # bytes < 0x20 (bytes >= 0x80 are excluded by ~word)
    quote_hit = word ⊻ (0x22 * lo); quote_hit = (quote_hit - lo) & ~quote_hit   # bytes == '"'
    slash_hit = word ⊻ (0x5c * lo); slash_hit = (slash_hit - lo) & ~slash_hit   # bytes == '\'
    (ctl | quote_hit | slash_hit) & hi != 0
end

# JSON string with JSON.stringify escaping (", \, control chars); non-ASCII passes through raw.
# 8 bytes at a time while none needs escaping (PLAN 9.1: the byte loop was ~10% of user cycles).
function putjsonstr!(buf::Buf, src::Ptr{UInt8}, count::Int)
    reserve!(buf, count + 2)
    pushb!(buf, UInt8('"'))
    run = 0                       # start offset of the pending run of plain bytes
    offset = 0
    while offset < count
        if offset + 8 <= count && !needs_escape(unsafe_load(Ptr{UInt64}(src + offset)))
            offset += 8
            continue
        end
        byte = unsafe_load(src + offset)
        offset += 1
        (byte >= 0x20 && byte != 0x22 && byte != 0x5c) && continue
        putraw!(buf, src + run, offset - 1 - run)
        run = offset
        pushb!(buf, UInt8('\\'))
        if byte == 0x22
            pushb!(buf, UInt8('"'))
        elseif byte == 0x5c
            pushb!(buf, UInt8('\\'))
        elseif byte == 0x0a
            pushb!(buf, UInt8('n'))
        elseif byte == 0x0d
            pushb!(buf, UInt8('r'))
        elseif byte == 0x09
            pushb!(buf, UInt8('t'))
        elseif byte == 0x08
            pushb!(buf, UInt8('b'))
        elseif byte == 0x0c
            pushb!(buf, UInt8('f'))
        else
            pushb!(buf, UInt8('u')); pushb!(buf, UInt8('0')); pushb!(buf, UInt8('0'))
            @inbounds pushb!(buf, HEXDIGITS[(byte >> 4) + 1])
            @inbounds pushb!(buf, HEXDIGITS[(byte & 0x0f) + 1])
        end
    end
    putraw!(buf, src + run, count - run)
    pushb!(buf, UInt8('"'))
    nothing
end
putjsonstr!(buf::Buf, other::Buf) = GC.@preserve other putjsonstr!(buf, pointer(other.data), other.len)
