// A row of `posts` or `users` as SQLite stores it, copied whole by
// `Cursor.record` and decoded here for the few fields the answers use.
//
// Every record these tables hold has a one-byte header length and serial
// types of one or two bytes (a text of up to 8,185 bytes), so that is the
// only shape decoded here, into plain fields rather than arrays. Anything
// else (a longer varint, a field running past the record) is handed to
// `nish/sqlite`'s `RowRecord`, which reads it as `sqlite3VdbeRecordUnpack`
// would, and its answers are copied in: the two decode every record alike.
import { Cursor, RowRecord, SQLITE_BLOB, SQLITE_FLOAT, SQLITE_INTEGER, SQLITE_NULL, SQLITE_TEXT } from "nish/sqlite"

export class Rec {
  /** The record's bytes, from 0 to `length`. */
  buf: u8[]
  length: i32 = 0
  /** How many fields were read: at most `maxFields`, fewer when the record has fewer. */
  fields: i32 = 0
  private maxFields: i32
  private t0: i32 = 0
  private t1: i32 = 0
  private t2: i32 = 0
  private t3: i32 = 0
  private o0: i32 = 0
  private o1: i32 = 0
  private o2: i32 = 0
  private o3: i32 = 0
  private slow: RowRecord

  /** A decoder of at most `maxFields` (1 to 4) fields, with a buffer of `capacity` bytes. */
  constructor(capacity: i32, maxFields: i32) {
    this.buf = new Array<u8>(capacity)
    this.maxFields = maxFields < 1 ? 1 : maxFields > 4 ? 4 : maxFields
    this.slow = new RowRecord(capacity, this.maxFields)
  }

  /** Copies `cur`'s current row and reads its header; false when SQLite failed or the record is not one it writes. */
  read(cur: Cursor): boolean {
    let r = cur.record(this.buf)
    if (r.isOk() && r.value > toI32(this.buf.length)) {
      this.buf = new Array<u8>(r.value)
      r = cur.record(this.buf)
    }
    if (r.isErr()) {
      return false
    }
    if (r.value <= toI32(this.buf.length)) {
      this.length = r.value
      if (this.header()) {
        return true
      }
    }
    return this.readSlow(cur)
  }

  /** The record through `RowRecord`, its fields copied in. */
  private readSlow(cur: Cursor): boolean {
    const s: RowRecord = this.slow
    if (s.read(cur).isErr()) {
      return false
    }
    this.buf = s.buf
    this.length = s.length
    this.fields = 0
    this.t0 = 0
    this.t1 = 0
    this.t2 = 0
    this.t3 = 0
    for (let k: i32 = 0; k < s.fields && k < this.maxFields; k++) {
      // RowRecord answers the serial type only through these; rebuilt so
      // `type`, `size` and `int` answer as its own do.
      const ty: i32 = s.type(k)
      let t: i32 = 0
      if (ty === SQLITE_TEXT) {
        t = 13 + 2 * s.size(k)
      } else if (ty === SQLITE_BLOB) {
        t = 12 + 2 * s.size(k)
      } else if (ty === SQLITE_INTEGER) {
        // Stored as an 8-byte integer at `start(k)`: `int` reads it back
        // from RowRecord's own decode below instead.
        t = -1
      } else if (ty === SQLITE_FLOAT) {
        t = 7
      }
      this.set(k, t, s.start(k))
      this.fields = k + 1
    }
    return true
  }

  private set(k: i32, t: i32, at: i32): void {
    if (k === 0) {
      this.t0 = t
      this.o0 = at
    } else if (k === 1) {
      this.t1 = t
      this.o1 = at
    } else if (k === 2) {
      this.t2 = t
      this.o2 = at
    } else {
      this.t3 = t
      this.o3 = at
    }
  }

  /** The record's header, when it has the one shape decoded here; false otherwise. */
  private header(): boolean {
    const b: u8[] = this.buf
    const n: i32 = this.length
    if (n < 1 || n > toI32(b.length)) {
      return false
    }
    const h: i32 = toI32(b[0])
    if (h >= 128 || h > n) {
      return false
    }
    let i: i32 = 1
    let d: i32 = h
    let k: i32 = 0
    this.t0 = 0
    this.t1 = 0
    this.t2 = 0
    this.t3 = 0
    while (k < this.maxFields && i < h) {
      let t: i32 = toI32(b[i])
      if (t < 128) {
        i += 1
      } else {
        if (i + 1 >= h) {
          return false
        }
        const c: i32 = toI32(b[i + 1])
        if (c >= 128) {
          return false
        }
        t = ((t & 127) << 7) | c
        i += 2
      }
      const sz: i32 = t >= 12 ? (t - 12) >> 1 : t < 5 ? t : t === 5 ? 6 : t < 8 ? 8 : 0
      this.set(k, t, d)
      d += sz
      // A field past the record's end: RowRecord's rule for it is the one kept.
      if (d > n) {
        return false
      }
      k += 1
    }
    this.fields = k
    return true
  }

  private serial(k: i32): i32 {
    return k === 0 ? this.t0 : k === 1 ? this.t1 : k === 2 ? this.t2 : k === 3 ? this.t3 : 0
  }

  /** Field `k`'s type, as `RowRecord.type` answers it. */
  type(k: i32): i32 {
    if (k < 0 || k >= this.fields) {
      return SQLITE_NULL
    }
    const t: i32 = this.serial(k)
    if (t === -1) {
      return SQLITE_INTEGER
    }
    if (t >= 12) {
      return (t & 1) === 1 ? SQLITE_TEXT : SQLITE_BLOB
    }
    if (t === 7) {
      return SQLITE_FLOAT
    }
    return t === 0 || t === 10 || t === 11 ? SQLITE_NULL : SQLITE_INTEGER
  }

  /** Where field `k`'s bytes start in `buf`. */
  start(k: i32): i32 {
    if (k < 0 || k >= this.fields) {
      return 0
    }
    return k === 0 ? this.o0 : k === 1 ? this.o1 : k === 2 ? this.o2 : this.o3
  }

  /** Field `k`'s length when it is TEXT or BLOB, else 0. */
  size(k: i32): i32 {
    if (k < 0 || k >= this.fields) {
      return 0
    }
    const t: i32 = this.serial(k)
    return t >= 12 ? (t - 12) >> 1 : 0
  }

  /** Field `k`'s integer, as `RowRecord.int` answers it. */
  int(k: i32): i64 {
    if (k < 0 || k >= this.fields) {
      return toI64(0)
    }
    const t: i32 = this.serial(k)
    if (t === -1) {
      return this.slow.int(k)
    }
    if (t === 8) {
      return toI64(0)
    }
    if (t === 9) {
      return toI64(1)
    }
    if (t < 1 || t > 6) {
      return toI64(0)
    }
    const n: i32 = t < 5 ? t : t === 5 ? 6 : 8
    const at: i32 = this.start(k)
    const b: u8[] = this.buf
    if (at < 0 || at + n > this.length || at + n > toI32(b.length)) {
      return toI64(0)
    }
    const first: i32 = toI32(b[at])
    let v: i64 = first >= 128 ? toI64(first - 256) : toI64(first)
    for (let i: i32 = at + 1; i < at + n; i++) {
      v = (v << toI64(8)) | toI64(b[i])
    }
    return v
  }
}
