module db;

import outbuf;
import core.stdc.stdlib : malloc, realloc;
import core.stdc.string : memcpy;

nothrow @nogc:

enum size_t FEED_LEN = 20;
enum long RANGE_SPAN = 512;

extern (C)
{
    int td_open(const(char)* path, char* err, int n);
    int td_begin();
    int td_commit();
    void td_tick();
    int td_writes_held();
    void* td_cursor(int i);
    int td_seek(void* c, long id);
    int td_seek_ge(void* c, long k);
    int td_count_likes(void* c, long lo, long hi, uint* n);
    int td_first(void* c);
    int td_next(void* c);
    const(ubyte)* td_payload(void* c, uint* len);
    int td_insert_post(long uid, const(char)* body, int len,
        long* id, char* created, int* createdLen);
    int td_insert_like(long uid, long pid);
    int td_health(char* err, int n);
    int td_feed_sql_step(long* id, const(ubyte)** body, int* blen,
        const(ubyte)** ca, int* clen, const(ubyte)** author, int* alen, long* likes);
}

enum PostLookup
{
    found,
    missing,
}

private struct Row
{
    long id;
    long userId;
    uint bodyOff;
    uint bodyLen;
    uint createdOff;
    uint createdLen;
    uint authorOff;
    uint authorLen;
    long likes;
}

private struct Col
{
    ulong t;
    const(ubyte)[] b;
}

struct Db
{
    nothrow @nogc:
    bool inTx;
    void*[4] cursors;
    Row[FEED_LEN] rows;
    size_t rowCount;
    ubyte[FEED_LEN] order;
    ubyte* text;
    size_t textLen;
    size_t textCap;
    char[256] healthErr;

    bool open(const(char)* path, char* err, int errLen)
    {
        if (td_open(path, err, errLen) != 0)
            return false;
        foreach (i; 0 .. 4)
            cursors[i] = td_cursor(cast(int) i);
        textCap = 32768;
        text = cast(ubyte*) malloc(textCap);
        if (text is null)
            return false;
        textLen = 0;
        return true;
    }

    bool begin()
    {
        inTx = true;
        return td_begin() == 0;
    }

    bool commit()
    {
        if (!inTx)
            return true;
        inTx = false;
        return td_commit() == 0;
    }

    void tick()
    {
        td_tick();
    }

    bool writesHeld()
    {
        return td_writes_held() != 0;
    }

    bool health()
    {
        healthErr[0] = 0;
        if (!begin())
        {
            static immutable fallback = "cannot begin transaction";
            healthErr[0 .. fallback.length] = fallback[];
            return false;
        }
        if (td_health(healthErr.ptr, cast(int) healthErr.length) == 0)
            return true;
        if (healthErr[0] == 0)
        {
            static immutable fallback = "database error";
            healthErr[0 .. fallback.length] = fallback[];
        }
        return false;
    }

    const(char)[] healthError() const
    {
        size_t n;
        while (n < healthErr.length && healthErr[n] != 0)
            ++n;
        return healthErr[0 .. n];
    }

    private bool payload(void* c, out const(ubyte)[] rec)
    {
        uint n;
        auto p = td_payload(c, &n);
        if (p is null)
            return false;
        rec = p[0 .. n];
        return true;
    }

    private bool copyText(const(ubyte)[] s, out uint off, out uint len)
    {
        size_t need = textLen + s.length;
        if (need > textCap)
        {
            size_t cap = textCap ? textCap : 32768;
            while (cap < need)
                cap *= 2;
            auto p = cast(ubyte*) realloc(text, cap);
            if (p is null)
                return false;
            text = p;
            textCap = cap;
        }
        off = cast(uint) textLen;
        len = cast(uint) s.length;
        if (s.length)
            memcpy(text + textLen, s.ptr, s.length);
        textLen = need;
        return true;
    }

    private bool author(long userId, ref Out resp)
    {
        auto c = cursors[1];
        int r = td_seek(c, userId);
        if (r == 0)
            return false;
        if (r < 0)
            return false;
        const(ubyte)[] rec;
        if (!payload(c, rec))
            return false;
        Col[4] cols;
        if (!parseCols(rec, cols, 2))
            return false;
        const(ubyte)[] name;
        if (!textCol(cols[1], name))
            return false;
        putJsonString(resp, name);
        return true;
    }

    private bool countLikes(long id, out long count)
    {
        auto c = cursors[3];
        uint n = 0;
        int rc = td_count_likes(c, id, id, &n);
        if (rc == 0)
        {
            count = cast(long) n;
            return true;
        }
        if (rc < 0)
            return false;
        int r = td_seek_ge(c, id);
        long total = 0;
        while (r == 1)
        {
            const(ubyte)[] rec;
            if (!payload(c, rec))
                return false;
            Col[4] cols;
            if (!parseCols(rec, cols, 1))
                return false;
            long k;
            if (!intOf(cols[0], k))
                return false;
            if (k != id)
                break;
            ++total;
            r = td_next(c);
        }
        if (r < 0)
            return false;
        count = total;
        return true;
    }

    bool post(long id, ref Out resp, out PostLookup result)
    {
        if (!begin())
            return false;
        auto c = cursors[0];
        int r = td_seek(c, id);
        if (r == 0)
        {
            result = PostLookup.missing;
            return true;
        }
        if (r < 0)
            return false;
        const(ubyte)[] rec;
        if (!payload(c, rec))
            return false;
        Col[4] cols;
        if (!parseCols(rec, cols, 4))
            return false;
        long userId;
        if (!intOf(cols[1], userId))
            return false;
        const(ubyte)[] body;
        const(ubyte)[] created;
        if (!textCol(cols[2], body) || !textCol(cols[3], created))
            return false;

        resp.put(`{"post":{"id":`);
        resp.putLong(id);
        resp.put(`,"body":`);
        putJsonString(resp, body);
        resp.put(`,"created_at":`);
        putJsonString(resp, created);
        resp.put(`,"author":`);
        auto users = cursors[1];
        int ur = td_seek(users, userId);
        if (ur == 0)
        {
            result = PostLookup.missing;
            return true;
        }
        if (ur < 0)
            return false;
        const(ubyte)[] urec;
        if (!payload(users, urec))
            return false;
        Col[4] ucols;
        if (!parseCols(urec, ucols, 2))
            return false;
        const(ubyte)[] name;
        if (!textCol(ucols[1], name))
            return false;
        putJsonString(resp, name);
        resp.put(`,"like_count":`);
        long likes;
        if (!countLikes(id, likes))
            return false;
        resp.putLong(likes);
        resp.put(`}}`);
        result = PostLookup.found;
        return true;
    }

    int postExists(long id)
    {
        if (!begin())
            return -1;
        int r = td_seek(cursors[0], id);
        if (r == 0)
            return 0;
        if (r < 0)
            return -1;
        return 1;
    }

    bool feed(ref Out resp)
    {
        if (!begin())
            return false;
        int fr = feedRows();
        if (fr < 0)
            return false;
        if (fr == 0)
            return feedSql(resp);
        feedJson(resp);
        return true;
    }

    private int feedRows()
    {
        auto cp = cursors[0];
        auto cu = cursors[1];
        auto ci = cursors[2];
        auto cl = cursors[3];
        rowCount = 0;
        textLen = 0;

        int r = td_first(ci);
        while (r == 1 && rowCount < FEED_LEN)
        {
            const(ubyte)[] rec;
            if (!payload(ci, rec))
                return -1;
            Col[4] cols;
            if (!parseCols(rec, cols, 3))
                return -1;
            const(ubyte)[] ca;
            if (!textCol(cols[0], ca))
                return -1;
            long id;
            if (!intOf(cols[1], id))
                return -1;
            Row row;
            row.id = id;
            if (!copyText(ca, row.createdOff, row.createdLen))
                return -1;
            rows[rowCount++] = row;
            r = td_next(ci);
        }
        if (r < 0)
            return -1;

        foreach (i; 0 .. rowCount)
            order[i] = cast(ubyte) (rowCount - 1 - i);
        bool sorted = true;
        foreach (i; 0 .. rowCount > 1 ? rowCount - 1 : 0)
        {
            if (rows[order[i]].id >= rows[order[i + 1]].id)
            {
                sorted = false;
                break;
            }
        }
        if (!sorted)
        {
            foreach (i; 1 .. rowCount)
            {
                ubyte v = order[i];
                long key = rows[v].id;
                size_t j = i;
                while (j > 0 && rows[order[j - 1]].id > key)
                {
                    order[j] = order[j - 1];
                    --j;
                }
                order[j] = v;
            }
        }

        foreach (k; 0 .. rowCount)
        {
            auto idx = order[k];
            if (td_seek(cp, rows[idx].id) != 1)
                return 0;
            const(ubyte)[] prec;
            if (!payload(cp, prec))
                return -1;
            Col[4] cols;
            if (!parseCols(prec, cols, 3))
                return -1;
            long uid;
            if (!intOf(cols[1], uid))
                return -1;
            const(ubyte)[] body;
            if (!textCol(cols[2], body))
                return -1;
            rows[idx].userId = uid;
            if (!copyText(body, rows[idx].bodyOff, rows[idx].bodyLen))
                return -1;
        }

        foreach (k; 0 .. rowCount)
        {
            auto idx = order[k];
            int ur = td_seek(cu, rows[idx].userId);
            if (ur == 0)
                return 0;
            if (ur < 0)
                return -1;
            const(ubyte)[] urec;
            if (!payload(cu, urec))
                return -1;
            Col[4] cols;
            if (!parseCols(urec, cols, 2))
                return -1;
            const(ubyte)[] name;
            if (!textCol(cols[1], name))
                return -1;
            if (!copyText(name, rows[idx].authorOff, rows[idx].authorLen))
                return -1;
        }

        if (rowCount > 0)
        {
            long lo = rows[order[0]].id;
            long hi = rows[order[rowCount - 1]].id;
            if (hi - lo <= RANGE_SPAN)
            {
                uint[513] counts;
                int rc = td_count_likes(cl, lo, hi, counts.ptr);
                if (rc == 0)
                {
                    foreach (k; 0 .. rowCount)
                    {
                        auto idx = order[k];
                        rows[idx].likes = counts[cast(size_t) (rows[idx].id - lo)];
                    }
                }
                else if (rc == 1)
                {
                    foreach (k; 0 .. rowCount)
                    {
                        auto idx = order[k];
                        if (!countLikes(rows[idx].id, rows[idx].likes))
                            return -1;
                    }
                }
                else
                    return -1;
            }
            else
            {
                foreach (k; 0 .. rowCount)
                {
                    auto idx = order[k];
                    if (!countLikes(rows[idx].id, rows[idx].likes))
                        return -1;
                }
            }
        }
        return 1;
    }

    private void feedJson(ref Out resp)
    {
        size_t bound = 16 + cast(size_t) rowCount * 128 + textLen * 6;
        if (!resp.ensure(bound))
            return;
        OutCur c;
        c.p = resp.data + resp.len;
        c.lit(`{"posts":[`);
        foreach (k; 0 .. rowCount)
        {
            if (k > 0)
                c.putByte(',');
            auto row = &rows[k];
            c.lit(`{"id":`);
            c.putLong(row.id);
            c.lit(`,"body":"`);
            c.putJson(text[row.bodyOff .. row.bodyOff + row.bodyLen]);
            c.lit(`","created_at":"`);
            c.putJson(text[row.createdOff .. row.createdOff + row.createdLen]);
            c.lit(`","author":"`);
            c.putJson(text[row.authorOff .. row.authorOff + row.authorLen]);
            c.lit(`","like_count":`);
            c.putLong(row.likes);
            c.putByte('}');
        }
        c.lit(`]}`);
        resp.len = cast(size_t) (c.p - resp.data);
    }

    private bool feedSql(ref Out resp)
    {
        resp.put(`{"posts":[`);
        bool first = true;
        while (true)
        {
            long id = 0;
            long likes = 0;
            const(ubyte)* body;
            const(ubyte)* ca;
            const(ubyte)* auth;
            int blen = 0;
            int clen = 0;
            int alen = 0;
            int r = td_feed_sql_step(&id, &body, &blen, &ca, &clen, &auth, &alen, &likes);
            if (r == 0)
                break;
            if (r < 0)
                return false;
            const(ubyte)[] bs = body is null ? null : body[0 .. blen];
            const(ubyte)[] cs = ca is null ? null : ca[0 .. clen];
            const(ubyte)[] as = auth is null ? null : auth[0 .. alen];
            if (!first)
                resp.putByte(',');
            first = false;
            resp.put(`{"id":`);
            resp.putLong(id);
            resp.put(`,"body":`);
            putJsonString(resp, bs);
            resp.put(`,"created_at":`);
            putJsonString(resp, cs);
            resp.put(`,"author":`);
            putJsonString(resp, as);
            resp.put(`,"like_count":`);
            resp.putLong(likes);
            resp.putByte('}');
        }
        resp.put(`]}`);
        return true;
    }

    bool insertPost(long userId, const(ubyte)[] body, out long id, ubyte* created, out int createdLen)
    {
        if (!begin())
            return false;
        return td_insert_post(userId, cast(const(char)*) body.ptr, cast(int) body.length,
            &id, cast(char*) created, &createdLen) == 0;
    }

    int insertLike(long userId, long postId)
    {
        if (!begin())
            return -1;
        return td_insert_like(userId, postId);
    }
}

private ulong serialLen(ulong t)
{
    switch (t)
    {
    case 0:
    case 8:
    case 9:
    case 10:
    case 11:
        return 0;
    case 1:
        return 1;
    case 2:
        return 2;
    case 3:
        return 3;
    case 4:
        return 4;
    case 5:
        return 6;
    case 6:
    case 7:
        return 8;
    default:
        return (t - 12) / 2;
    }
}

private bool readVarint(const(ubyte)[] p, ref size_t i, out ulong v)
{
    if (i >= p.length)
        return false;
    ubyte b = p[i];
    if (b < 0x80)
    {
        ++i;
        v = b;
        return true;
    }
    ulong acc = 0;
    foreach (k; 0 .. 9)
    {
        if (i >= p.length)
            return false;
        b = p[i++];
        if (k == 8)
        {
            v = (acc << 8) | b;
            return true;
        }
        acc = (acc << 7) | (b & 0x7F);
        if ((b & 0x80) == 0)
        {
            v = acc;
            return true;
        }
    }
    v = acc;
    return true;
}

private bool parseCols(const(ubyte)[] rec, ref Col[4] cols, size_t n)
{
    size_t i = 0;
    ulong hsizeU;
    if (!readVarint(rec, i, hsizeU))
        return false;
    if (hsizeU > rec.length)
        return false;
    size_t hsize = cast(size_t) hsizeU;
    size_t body = hsize;
    foreach (c; 0 .. n)
    {
        if (i >= hsize)
            return false;
        ulong t;
        if (!readVarint(rec[0 .. hsize], i, t))
            return false;
        ulong lenU = serialLen(t);
        if (lenU > rec.length || body > rec.length - lenU)
            return false;
        size_t len = cast(size_t) lenU;
        cols[c].t = t;
        cols[c].b = rec[body .. body + len];
        body += len;
    }
    return true;
}

private bool textCol(Col c, out const(ubyte)[] outText)
{
    if (c.t < 13 || (c.t & 1) == 0)
        return false;
    outText = c.b;
    return true;
}

private bool intOf(Col c, out long v)
{
    switch (c.t)
    {
    case 8:
        v = 0;
        return true;
    case 9:
        v = 1;
        return true;
    case 1:
    case 2:
    case 3:
    case 4:
    case 5:
    case 6:
        size_t n = cast(size_t) serialLen(c.t);
        if (c.b.length < n)
            return false;
        long x = cast(byte) c.b[0];
        foreach (j; 1 .. n)
            x = (x << 8) | c.b[j];
        v = x;
        return true;
    default:
        return false;
    }
}
