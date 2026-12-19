# Growable byte buffer that is reused across requests (reset!, never reallocated once warm).

mutable struct Buf
    data::Vector{UInt8}
    len::Int
end
Buf(size::Int = 4096) = Buf(Vector{UInt8}(undef, size), 0)

@inline reset!(buf::Buf) = (buf.len = 0; nothing)

@inline function reserve!(buf::Buf, nbytes::Int)
    need = buf.len + nbytes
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

@inline function putraw!(buf::Buf, ptr::Ptr{UInt8}, nbytes::Int)
    nbytes <= 0 && return nothing
    reserve!(buf, nbytes)
    GC.@preserve buf unsafe_copyto!(pointer(buf.data, buf.len + 1), ptr, nbytes)
    buf.len += nbytes
    nothing
end
@inline putraw!(buf::Buf, src::Vector{UInt8}, start::Int, nbytes::Int) = GC.@preserve src putraw!(buf, pointer(src, start), nbytes)
@inline putstr!(buf::Buf, str::String) = GC.@preserve str putraw!(buf, pointer(str), sizeof(str))
@inline putbuf!(buf::Buf, src::Buf) = putraw!(buf, src.data, 1, src.len)

# "00" "01" ... "99": two digits per division in putint!.
const DIGIT_PAIRS = let pairs = Vector{UInt8}(undef, 200)
    for n in 0:99
        pairs[2n + 1] = UInt8('0') + UInt8(n ÷ 10)
        pairs[2n + 2] = UInt8('0') + UInt8(n % 10)
    end
    pairs
end

function putint!(buf::Buf, value::Int)
    if value < 0
        pushb!(buf, UInt8('-'))
        value = -value
    end
    # Digits written backwards into the 20 bytes past the end, two at a time (DIGIT_PAIRS), then moved down:
    # no ndigits (its loop was ~1% of the server's cycles at 280k, perf 2026-12-13). Unsigned: no sign fix-up
    # after each division. typemin(Int) can't occur (ids and counts).
    reserve!(buf, 20)
    data = buf.data
    stop = buf.len + 20
    pos = stop
    rest = UInt(value)
    @inbounds while rest >= 100
        quotient = rest ÷ 100
        pair = 2 * (rest - 100 * quotient)
        data[pos - 1] = DIGIT_PAIRS[pair + 1]
        data[pos] = DIGIT_PAIRS[pair + 2]
        pos -= 2
        rest = quotient
    end
    @inbounds if rest >= 10
        data[pos - 1] = DIGIT_PAIRS[2 * rest + 1]
        data[pos] = DIGIT_PAIRS[2 * rest + 2]
        pos -= 2
    else
        data[pos] = UInt8('0') + rest % UInt8
        pos -= 1
    end
    width = stop - pos
    GC.@preserve data unsafe_copyto!(pointer(data, buf.len + 1), pointer(data, pos + 1), width)
    buf.len += width
    nothing
end

const HEXDIGITS = b"0123456789abcdef"

# Does any of the 8 bytes of word need escaping: < 0x20, '"' or '\'? (SWAR: the high bit of a byte of the
# result is set for such a byte; a borrow can flag bytes after a real one, never without one.)
@inline function needs_escape(word::UInt64)
    lo = 0x0101010101010101
    hi = 0x8080808080808080
    ctl = (word - 0x20 * lo) & ~word                      # bytes < 0x20 (bytes >= 0x80 are excluded by ~word)
    quotes = word ⊻ (0x22 * lo); quotes = (quotes - lo) & ~quotes         # bytes == '"'
    backslashes = word ⊻ (0x5c * lo); backslashes = (backslashes - lo) & ~backslashes         # bytes == '\'
    (ctl | quotes | backslashes) & hi != 0
end

# JSON string with JSON.stringify escaping (", \, control chars); non-ASCII passes through raw.
# 8 bytes at a time while none needs escaping (PLAN 9.1: the byte loop was ~10% of user cycles).
function putjsonstr!(buf::Buf, ptr::Ptr{UInt8}, nbytes::Int)
    reserve!(buf, nbytes + 2)
    pushb!(buf, UInt8('"'))
    run = 0                       # start offset of the pending run of plain bytes
    i = 0
    while i < nbytes
        if i + 8 <= nbytes && !needs_escape(unsafe_load(Ptr{UInt64}(ptr + i)))
            i += 8
            continue
        end
        byte = unsafe_load(ptr + i)
        i += 1
        (byte >= 0x20 && byte != 0x22 && byte != 0x5c) && continue
        putraw!(buf, ptr + run, i - 1 - run)
        run = i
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
    putraw!(buf, ptr + run, nbytes - run)
    pushb!(buf, UInt8('"'))
    nothing
end
putjsonstr!(buf::Buf, src::Buf) = GC.@preserve src putjsonstr!(buf, pointer(src.data), src.len)
