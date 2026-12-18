module outbuf;

import core.stdc.stdlib : free, malloc, realloc;
import core.stdc.string : memcpy;

nothrow @nogc:

enum size_t OUT_CAP = 8192;
enum size_t POOL_MAX = 2048;

struct Out
{
    nothrow @nogc:
    ubyte* data;
    size_t len;
    size_t cap;
    bool failed;

    void reset()
    {
        len = 0;
        failed = false;
    }

    void truncate(size_t n)
    {
        if (n < len)
            len = n;
    }

    bool ensure(size_t extra)
    {
        if (failed)
            return false;
        if (extra <= cap - len)
            return true;
        size_t need = len + extra;
        size_t newCap = cap ? cap : OUT_CAP;
        while (newCap < need)
            newCap *= 2;
        auto p = cast(ubyte*) realloc(data, newCap);
        if (p is null)
        {
            failed = true;
            return false;
        }
        data = p;
        cap = newCap;
        return true;
    }

    void putByte(char c)
    {
        if (!ensure(1))
            return;
        data[len++] = cast(ubyte) c;
    }

    void put(const(char)[] s)
    {
        if (!s.length || failed)
            return;
        if (!ensure(s.length))
            return;
        memcpy(data + len, s.ptr, s.length);
        len += s.length;
    }

    void putBytes(const(ubyte)[] s)
    {
        if (!s.length || failed)
            return;
        if (!ensure(s.length))
            return;
        memcpy(data + len, s.ptr, s.length);
        len += s.length;
    }

    void putLong(long value)
    {
        char[24] buffer;
        size_t pos = buffer.length;
        bool negative = value < 0;
        ulong remaining = negative ? (cast(ulong) 0 - cast(ulong) value) : cast(ulong) value;

        while (remaining >= 100)
        {
            size_t r = cast(size_t) (remaining % 100) * 2;
            remaining /= 100;
            pos -= 2;
            buffer[pos] = DIGITS2[r];
            buffer[pos + 1] = DIGITS2[r + 1];
        }
        if (remaining >= 10)
        {
            size_t r = cast(size_t) remaining * 2;
            pos -= 2;
            buffer[pos] = DIGITS2[r];
            buffer[pos + 1] = DIGITS2[r + 1];
        }
        else
        {
            buffer[--pos] = cast(char) ('0' + remaining);
        }

        if (negative)
            buffer[--pos] = '-';

        put(buffer[pos .. $]);
    }
}

private immutable string DIGITS2 =
    "0001020304050607080910111213141516171819202122232425262728293031323334353637383940" ~
    "4142434445464748495051525354555657585960616263646566676869707172737475767778798081" ~
    "828384858687888990919293949596979899";

private ulong loadWord(const(ubyte)* p)
{
    ulong w;
    memcpy(&w, p, 8);
    return w;
}

/// Nonzero if any byte of `w` is < 0x20, '"' or '\' (Rust's SWAR test).
private ulong wordNeedsEscape(ulong w)
{
    enum ulong ONES = 0x0101_0101_0101_0101UL;
    enum ulong HIGH = 0x8080_8080_8080_8080UL;
    ulong ctl = (w - ONES * 0x20) & ~w;
    ulong q = w ^ (ONES * 0x22);
    q = (q - ONES) & ~q;
    ulong b = w ^ (ONES * 0x5c);
    b = (b - ONES) & ~b;
    return (ctl | q | b) & HIGH;
}

private bool isEsc(ubyte c)
{
    return c < 0x20 || c == '\"' || c == '\\';
}

/// Writes into capacity already reserved by `Out.ensure`, with no per-piece checks.
struct OutCur
{
    nothrow @nogc:

    ubyte* p;

    void lit(const(char)[] s)
    {
        if (s.length)
        {
            memcpy(p, s.ptr, s.length);
            p += s.length;
        }
    }

    void putByte(char c)
    {
        *p++ = cast(ubyte) c;
    }

    void putLong(long value)
    {
        char[24] buffer;
        size_t pos = buffer.length;
        bool negative = value < 0;
        ulong remaining = negative ? (cast(ulong) 0 - cast(ulong) value) : cast(ulong) value;
        while (remaining >= 100)
        {
            size_t r = cast(size_t) (remaining % 100) * 2;
            remaining /= 100;
            pos -= 2;
            buffer[pos] = DIGITS2[r];
            buffer[pos + 1] = DIGITS2[r + 1];
        }
        if (remaining >= 10)
        {
            size_t r = cast(size_t) remaining * 2;
            pos -= 2;
            buffer[pos] = DIGITS2[r];
            buffer[pos + 1] = DIGITS2[r + 1];
        }
        else
        {
            buffer[--pos] = cast(char) ('0' + remaining);
        }
        if (negative)
            buffer[--pos] = '-';
        uint n = cast(uint) (buffer.length - pos);
        memcpy(p, buffer.ptr + pos, n);
        p += n;
    }

    void putJson(const(ubyte)[] s)
    {
        static immutable char[16] hex = "0123456789abcdef";
        size_t i = 0;
        while (i + 8 <= s.length)
        {
            if (wordNeedsEscape(loadWord(s.ptr + i)) != 0)
                break;
            i += 8;
        }
        if (i == s.length)
        {
            if (s.length)
            {
                memcpy(p, s.ptr, s.length);
                p += s.length;
            }
            return;
        }
        bool any = false;
        foreach (j; i .. s.length)
        {
            if (isEsc(s[j]))
            {
                any = true;
                break;
            }
        }
        if (!any)
        {
            if (s.length)
            {
                memcpy(p, s.ptr, s.length);
                p += s.length;
            }
            return;
        }
        size_t start = 0;
        foreach (j, c; s)
        {
            if (!isEsc(c))
                continue;
            if (j > start)
            {
                size_t n = j - start;
                memcpy(p, s.ptr + start, n);
                p += n;
            }
            switch (c)
            {
            case '"':
                *p++ = '\\';
                *p++ = '"';
                break;
            case '\\':
                *p++ = '\\';
                *p++ = '\\';
                break;
            case 8:
                *p++ = '\\';
                *p++ = 'b';
                break;
            case 12:
                *p++ = '\\';
                *p++ = 'f';
                break;
            case 10:
                *p++ = '\\';
                *p++ = 'n';
                break;
            case 13:
                *p++ = '\\';
                *p++ = 'r';
                break;
            case 9:
                *p++ = '\\';
                *p++ = 't';
                break;
            default:
                *p++ = '\\';
                *p++ = 'u';
                *p++ = '0';
                *p++ = '0';
                *p++ = cast(ubyte) hex[(c >> 4) & 0xF];
                *p++ = cast(ubyte) hex[c & 0xF];
                break;
            }
            start = j + 1;
        }
        if (start < s.length)
        {
            size_t n = s.length - start;
            memcpy(p, s.ptr + start, n);
            p += n;
        }
    }
}


void putJsonString(ref Out o, const(ubyte)[] s)
{
    if (o.failed)
        return;

    size_t i = 0;
    while (i + 8 <= s.length && wordNeedsEscape(loadWord(s.ptr + i)) == 0)
        i += 8;
    bool plain = i == s.length;
    if (!plain)
    {
        plain = true;
        foreach (j; i .. s.length)
        {
            if (isEsc(s[j]))
            {
                plain = false;
                break;
            }
        }
    }
    if (plain)
    {
        if (!o.ensure(s.length + 2))
            return;
        OutCur c;
        c.p = o.data + o.len;
        c.putByte('"');
        c.lit(cast(const(char)[]) s);
        c.putByte('"');
        o.len = cast(size_t) (c.p - o.data);
        return;
    }

    static immutable hex = "0123456789abcdef";
    o.putByte('"');
    size_t runStart;
    i = 0;
    while (i < s.length)
    {
        while (i < s.length)
        {
            auto c = s[i];
            if (c == '"' || c == '\\' || c < 0x20)
                break;
            ++i;
        }
        if (i > runStart)
            o.put(cast(const(char)[]) s[runStart .. i]);
        if (i == s.length)
            break;
        auto c = s[i];
        switch (c)
        {
        case '"':
            o.put(`\"`);
            break;
        case '\\':
            o.put(`\\`);
            break;
        case '\b':
            o.put(`\b`);
            break;
        case '\f':
            o.put(`\f`);
            break;
        case '\n':
            o.put(`\n`);
            break;
        case '\r':
            o.put(`\r`);
            break;
        case '\t':
            o.put(`\t`);
            break;
        default:
            o.put(`\u00`);
            o.putByte(hex[(c >> 4) & 0xF]);
            o.putByte(hex[c & 0xF]);
            break;
        }
        ++i;
        runStart = i;
    }
    o.putByte('"');
}
