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

const DIGIT_PAIRS = let pairs = Vector{UInt8}(undef, 200)
    for number in 0:99
        pairs[2number + 1] = UInt8('0') + UInt8(number ÷ 10)
        pairs[2number + 2] = UInt8('0') + UInt8(number % 10)
    end
    pairs
end

# Pointer-level writers for the hot responses: the caller reserves room first (reserve!) and each returns the
# pointer past what it wrote, so a whole row needs one capacity check and no memcpy call per piece.
# (julia-iouring_btree-amanica's row writer.)
@inline function wlit(dst::Ptr{UInt8}, str::String)
    GC.@preserve str unsafe_copyto!(dst, pointer(str), sizeof(str))
    dst + sizeof(str)
end

# Integer: room for 21 bytes. Two digits a step from DIGIT_PAIRS (one UInt16 store), written backwards into the 20
# bytes from dst and then moved down: no ndigits pass. Unsigned so ÷ needs no sign fix-up.
function wint(dst::Ptr{UInt8}, value::Int)
    if value < 0
        unsafe_store!(dst, UInt8('-'))
        dst += 1
        rest = UInt(0) - (value % UInt)          # also right for typemin(Int)
    else
        rest = value % UInt
    end
    pos = dst + 20                               # one past the last digit
    pairs = DIGIT_PAIRS
    GC.@preserve pairs begin
        while rest >= 100
            quotient = rest ÷ 100
            pair = 2 * (rest - 100 * quotient)
            pos -= 2
            unsafe_store!(Ptr{UInt16}(pos), unsafe_load(Ptr{UInt16}(pointer(pairs, pair + 1))))
            rest = quotient
        end
        if rest >= 10
            pos -= 2
            unsafe_store!(Ptr{UInt16}(pos), unsafe_load(Ptr{UInt16}(pointer(pairs, 2 * rest + 1))))
        else
            pos -= 1
            unsafe_store!(pos, UInt8('0') + rest % UInt8)
        end
    end
    width = Int(dst + 20 - pos)
    unsafe_copyto!(dst, pos, width)
    dst + width
end

function putint!(buf::Buf, value::Int)
    reserve!(buf, 21)
    data = buf.data
    GC.@preserve data begin
        start = pointer(data, buf.len + 1)
        buf.len += Int(wint(start, value) - start)
    end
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

# One byte of a JSON string, escaped as JSON.stringify does (", \, control chars); non-ASCII passes through raw.
@inline function wesc(dst::Ptr{UInt8}, byte::UInt8)
    if byte >= 0x20 && byte != 0x22 && byte != 0x5c
        unsafe_store!(dst, byte)
        return dst + 1
    end
    wesc_slow(dst, byte)
end
@noinline function wesc_slow(dst::Ptr{UInt8}, byte::UInt8)
    unsafe_store!(dst, UInt8('\\'))
    second = byte == 0x22 ? UInt8('"') : byte == 0x5c ? UInt8('\\') : byte == 0x0a ? UInt8('n') :
             byte == 0x0d ? UInt8('r') : byte == 0x09 ? UInt8('t') : byte == 0x08 ? UInt8('b') :
             byte == 0x0c ? UInt8('f') : UInt8('u')
    unsafe_store!(dst + 1, second)
    second != UInt8('u') && return dst + 2
    unsafe_store!(dst + 2, UInt8('0'))
    unsafe_store!(dst + 3, UInt8('0'))
    @inbounds unsafe_store!(dst + 4, HEXDIGITS[(byte >> 4) + 1])
    @inbounds unsafe_store!(dst + 5, HEXDIGITS[(byte & 0x0f) + 1])
    dst + 6
end

# JSON string: room for 6 * count + 2. Copies 8 bytes at a time while none needs escaping (stored before the
# check: the room is there), byte by byte through a word that does. The last 1-7 bytes: when the string has 8 or
# more, the word ending at its end is checked; if plain, it is stored ending at the output's end: its first bytes
# were plain too, so they were copied 1:1 and are overwritten with themselves. Reads stay inside the string.
function wjson(dst::Ptr{UInt8}, src::Ptr{UInt8}, count::Int)
    unsafe_store!(dst, UInt8('"'))
    dst += 1
    offset = 0
    while offset + 8 <= count
        word = unsafe_load(Ptr{UInt64}(src + offset))
        unsafe_store!(Ptr{UInt64}(dst), word)
        if !needs_escape(word)
            dst += 8
            offset += 8
            continue
        end
        stop = offset + 8
        while offset < stop
            dst = wesc(dst, unsafe_load(src + offset))
            offset += 1
        end
    end
    left = count - offset
    if left > 0 && count >= 8
        word = unsafe_load(Ptr{UInt64}(src + count - 8))
        if !needs_escape(word)
            unsafe_store!(Ptr{UInt64}(dst + left - 8), word)
            dst += left
            offset = count
        end
    end
    while offset < count
        dst = wesc(dst, unsafe_load(src + offset))
        offset += 1
    end
    unsafe_store!(dst, UInt8('"'))
    dst + 1
end

function putjsonstr!(buf::Buf, src::Ptr{UInt8}, count::Int)
    reserve!(buf, 6 * count + 2)
    data = buf.data
    GC.@preserve data begin
        start = pointer(data, buf.len + 1)
        buf.len += Int(wjson(start, src, count) - start)
    end
    nothing
end
putjsonstr!(buf::Buf, other::Buf) = GC.@preserve other putjsonstr!(buf, pointer(other.data), other.len)
