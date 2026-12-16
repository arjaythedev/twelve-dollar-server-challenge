// The response bodies, written straight into a caller's byte array: compact
// JSON with SPEC.md's key order, strings escaped where JSON requires it and
// copied sixteen bytes at a time between escapes (`jsonPutString`). A writer never grows its array; `failed` says it ran out.
import { copyBytes } from "nish/bytes"
import { jsonPutString } from "nish/json"
import { HEAD_ROOM } from "./http"

/** The ASCII `s` as bytes. */
export const bytesOf = (s: string): u8[] => {
  const b: u8[] = new Array<u8>(s.length)
  for (let k: i32 = 0; k < toI32(s.length); k++) {
    b[k] = toU8(s.charCodeAt(k))
  }
  return b
}

/** "00" to "99", two bytes each, for `Out.int`. */
const PAIRS: readonly u8[] = [
  48, 48, 48, 49, 48, 50, 48, 51, 48, 52, 48, 53, 48, 54, 48, 55, 48, 56, 48, 57, 49, 48, 49, 49, 49, 50, 49, 51, 49, 52, 49, 53, 49, 54, 49, 55, 49, 56, 49, 57, 50, 48, 50, 49, 50, 50, 50, 51, 50, 52, 50, 53, 50, 54, 50, 55, 50, 56, 50, 57, 51, 48, 51, 49, 51, 50, 51, 51, 51, 52, 51, 53, 51, 54, 51, 55, 51, 56, 51, 57, 52, 48, 52, 49, 52, 50, 52, 51, 52, 52, 52, 53, 52, 54, 52, 55, 52, 56, 52, 57, 53, 48, 53, 49, 53, 50, 53, 51, 53, 52, 53, 53, 53, 54, 53, 55, 53, 56, 53, 57, 54, 48, 54, 49, 54, 50, 54, 51, 54, 52, 54, 53, 54, 54, 54, 55, 54, 56, 54, 57, 55, 48, 55, 49, 55, 50, 55, 51, 55, 52, 55, 53, 55, 54, 55, 55, 55, 56, 55, 57, 56, 48, 56, 49, 56, 50, 56, 51, 56, 52, 56, 53, 56, 54, 56, 55, 56, 56, 56, 57, 57, 48, 57, 49, 57, 50, 57, 51, 57, 52, 57, 53, 57, 54, 57, 55, 57, 56, 57, 57,
]

/** Appends to `buf` from 0; `end` is where the next byte goes. */
export class Out {
  buf: u8[]
  /** Where the body starts: 0, or `HEAD_ROOM` after `open`. */
  start: i32 = 0
  end: i32 = 0
  failed: boolean = false

  constructor(size: i32) {
    this.buf = new Array<u8>(size)
  }

  reset(): void {
    this.start = 0
    this.end = 0
    this.failed = false
  }

  /** Empties the writer for a response body, keeping `HEAD_ROOM` bytes in front of it for the head. */
  open(): void {
    this.start = HEAD_ROOM
    this.end = HEAD_ROOM
    this.failed = false
  }

  /** Whether `buf` holds `n` more bytes, growing it if not; the check alone is small enough to inline. */
  room(n: i32): boolean {
    return this.end + n <= toI32(this.buf.length) || this.grow(n)
  }

  /** Grows `buf` to hold `n` more bytes, keeping what is written. */
  grow(n: i32): boolean {
    let size: i32 = toI32(this.buf.length) * 2
    while (size < this.end + n) {
      size = size * 2
    }
    if (size > 16777216) {
      this.failed = true
      return false
    }
    const next: u8[] = new Array<u8>(size)
    copyBytes(next, 0, this.buf, 0, this.end)
    this.buf = next
    return true
  }

  bytes(src: readonly u8[], off: i32, len: i32): void {
    if (len > 0 && this.room(len)) {
      copyBytes(this.buf, this.end, src, off, len)
      this.end += len
    }
  }

  byte(c: i32): void {
    if (this.room(1)) {
      this.buf[this.end] = toU8(c)
      this.end += 1
    }
  }

  /** `v` in decimal. */
  int(v: i64): void {
    if (!this.room(21)) {
      return
    }
    const buf: u8[] = this.buf
    let o: i32 = this.end
    if (o < 0 || o + 21 > toI32(buf.length)) {
      return
    }
    if (v >= 0 && v < 10) {
      buf[o] = toU8(48 + toI32(v))
      this.end = o + 1
      return
    }
    if (v >= 10 && v < 100) {
      const n32: i32 = toI32(v)
      const q: i32 = n32 / 10
      buf[o] = toU8(48 + q)
      buf[o + 1] = toU8(48 + n32 - q * 10)
      this.end = o + 2
      return
    }
    if (v >= 100 && v <= 2147483647) {
      let n32: i32 = toI32(v)
      const digits: i32 =
        n32 < 1000 ? 3 : n32 < 10000 ? 4 : n32 < 100000 ? 5 : n32 < 1000000 ? 6 : n32 < 10000000 ? 7 : n32 < 100000000 ? 8 : n32 < 1000000000 ? 9 : 10
      // Two digits a step, from the last: `PAIRS` holds "00" to "99".
      let k: i32 = o + digits
      if (k > toI32(buf.length)) {
        return
      }
      const pairs: readonly u8[] = PAIRS
      while (n32 >= 100) {
        const q: i32 = n32 / 100
        const r: i32 = (n32 - q * 100) * 2
        k -= 2
        if (k >= 0 && r >= 0 && r + 1 < 200) {
          buf[k] = pairs[r]
          buf[k + 1] = pairs[r + 1]
        }
        n32 = q
      }
      if (n32 >= 10) {
        const r: i32 = n32 * 2
        k -= 2
        if (k >= 0 && r + 1 < 200) {
          buf[k] = pairs[r]
          buf[k + 1] = pairs[r + 1]
        }
      } else if (k - 1 >= 0) {
        buf[k - 1] = toU8(48 + n32)
      }
      this.end = o + digits
      return
    }
    let n: i64 = v
    if (n < 0) {
      buf[o] = toU8(45)
      o++
      n = -n
    }
    let digits: i32 = 1
    let bound: i64 = 10
    while (digits < 19 && n >= bound) {
      digits++
      if (digits < 19) {
        bound = bound * 10
      }
    }
    let k: i32 = o + digits - 1
    while (n >= 10) {
      const q: i64 = n / 10
      if (k >= 0 && k < toI32(buf.length)) {
        buf[k] = toU8(48 + toI32(n - q * 10))
      }
      n = q
      k--
    }
    if (k >= 0 && k < toI32(buf.length)) {
      buf[k] = toU8(48 + toI32(n))
    }
    this.end = o + digits
  }

  /** Appends the literal `{"id":` directly without a runtime memcpy call. */
  putIdOpen(): void {
    const buf: u8[] = this.buf
    const o: i32 = this.end
    if (o >= 0 && o + 6 <= toI32(buf.length)) {
      buf[o] = 123
      buf[o + 1] = 34
      buf[o + 2] = 105
      buf[o + 3] = 100
      buf[o + 4] = 34
      buf[o + 5] = 58
      this.end = o + 6
    }
  }

  /** Appends `,"body":` directly. */
  putBodyKey(): void {
    const buf: u8[] = this.buf
    const o: i32 = this.end
    if (o >= 0 && o + 8 <= toI32(buf.length)) {
      buf[o] = 44
      buf[o + 1] = 34
      buf[o + 2] = 98
      buf[o + 3] = 111
      buf[o + 4] = 100
      buf[o + 5] = 121
      buf[o + 6] = 34
      buf[o + 7] = 58
      this.end = o + 8
    }
  }

  /** Appends `,"created_at":` directly. */
  putCreatedKey(): void {
    const buf: u8[] = this.buf
    const o: i32 = this.end
    if (o >= 0 && o + 14 <= toI32(buf.length)) {
      buf[o] = 44
      buf[o + 1] = 34
      buf[o + 2] = 99
      buf[o + 3] = 114
      buf[o + 4] = 101
      buf[o + 5] = 97
      buf[o + 6] = 116
      buf[o + 7] = 101
      buf[o + 8] = 100
      buf[o + 9] = 95
      buf[o + 10] = 97
      buf[o + 11] = 116
      buf[o + 12] = 34
      buf[o + 13] = 58
      this.end = o + 14
    }
  }

  /** Appends `,"author":` directly. */
  putAuthorKey(): void {
    const buf: u8[] = this.buf
    const o: i32 = this.end
    if (o >= 0 && o + 10 <= toI32(buf.length)) {
      buf[o] = 44
      buf[o + 1] = 34
      buf[o + 2] = 97
      buf[o + 3] = 117
      buf[o + 4] = 116
      buf[o + 5] = 104
      buf[o + 6] = 111
      buf[o + 7] = 114
      buf[o + 8] = 34
      buf[o + 9] = 58
      this.end = o + 10
    }
  }

  /** Appends `,"like_count":` directly. */
  putLikeKey(): void {
    const buf: u8[] = this.buf
    const o: i32 = this.end
    if (o >= 0 && o + 14 <= toI32(buf.length)) {
      buf[o] = 44
      buf[o + 1] = 34
      buf[o + 2] = 108
      buf[o + 3] = 105
      buf[o + 4] = 107
      buf[o + 5] = 101
      buf[o + 6] = 95
      buf[o + 7] = 99
      buf[o + 8] = 111
      buf[o + 9] = 117
      buf[o + 10] = 110
      buf[o + 11] = 116
      buf[o + 12] = 34
      buf[o + 13] = 58
      this.end = o + 14
    }
  }

  /**
   * Room for a post object's head (`writePostHead`): its keys, an id, and
   * three strings of these lengths at their longest escaped, so its writers
   * need no check of their own. The fixed-key writers make none; a key that
   * still found no room writes nothing, and `failed` is already set.
   */
  roomForHead(body: i32, created: i32, name: i32): boolean {
    return this.room(6 + 21 + 8 + 14 + 10 + 14 + 6 * (body + created + name) + 6)
  }

  /** `src[off, off + len)`, UTF-8, as a JSON string with its quotes. */
  string(src: u8[], off: i32, len: i32): void {
    let e: i32 = jsonPutString(this.buf, this.end, src, off, len)
    if (e < 0) {
      // Each byte becomes at most six (\u00XX), and two quotes.
      if (!this.room(len * 6 + 2)) {
        return
      }
      e = jsonPutString(this.buf, this.end, src, off, len)
      if (e < 0) {
        this.failed = true
        return
      }
    }
    this.end = e
  }
}
