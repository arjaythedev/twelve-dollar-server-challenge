// A row's `created_at` as the schema's default writes it,
// `strftime('%Y-%m-%dT%H:%M:%fZ', 'now')`: `2025-12-31T23:59:19.409Z`, UTC to
// the millisecond. Bound into an INSERT, it spares SQLite evaluating the
// default (strftime and its string builder) for every row.

/** The 24 bytes of a UTC instant in the schema's `created_at` format. */
export class Stamp {
  /** `YYYY-MM-DDTHH:MM:SS.mmmZ`, valid once `at` has run. */
  bytes: u8[]
  /** The second the date and time in `bytes` are for; -1 before the first `at`. */
  private second: i64 = -1

  constructor() {
    this.bytes = new Array<u8>(24)
    const b: u8[] = this.bytes
    b[4] = 45
    b[7] = 45
    b[10] = 84
    b[13] = 58
    b[16] = 58
    b[19] = 46
    b[23] = 90
  }

  /** Writes `ms` (milliseconds since 1970, UTC) into `bytes`. */
  at(ms: i64): void {
    const b: u8[] = this.bytes
    let sec: i64 = ms / toI64(1000)
    let milli: i64 = ms - sec * toI64(1000)
    if (milli < 0) {
      milli += toI64(1000)
      sec -= toI64(1)
    }
    if (sec !== this.second) {
      this.second = sec
      let days: i64 = sec / toI64(86400)
      let rest: i64 = sec - days * toI64(86400)
      if (rest < 0) {
        rest += toI64(86400)
        days -= toI64(1)
      }
      // Howard Hinnant's civil_from_days: the proleptic Gregorian date of a
      // day count from 1970-01-01, over 400-year eras.
      const z: i64 = days + toI64(719468)
      const era: i64 = (z >= 0 ? z : z - toI64(146096)) / toI64(146097)
      const doe: i64 = z - era * toI64(146097)
      const yoe: i64 = (doe - doe / toI64(1460) + doe / toI64(36524) - doe / toI64(146096)) / toI64(365)
      const doy: i64 = doe - (toI64(365) * yoe + yoe / toI64(4) - yoe / toI64(100))
      const mp: i64 = (toI64(5) * doy + toI64(2)) / toI64(153)
      const day: i64 = doy - (toI64(153) * mp + toI64(2)) / toI64(5) + toI64(1)
      const month: i64 = mp < 10 ? mp + toI64(3) : mp - toI64(9)
      const year: i64 = yoe + era * toI64(400) + (month <= 2 ? toI64(1) : toI64(0))
      digits(b, 0, year, 4)
      digits(b, 5, month, 2)
      digits(b, 8, day, 2)
      digits(b, 11, rest / toI64(3600), 2)
      digits(b, 14, (rest / toI64(60)) % toI64(60), 2)
      digits(b, 17, rest % toI64(60), 2)
    }
    digits(b, 20, milli, 3)
  }
}

/** `v`'s last `n` decimal digits, zero-padded, at `b[at, at + n)`. */
const digits = (b: u8[], at: i32, v: i64, n: i32): void => {
  let x: i64 = v
  for (let i: i32 = at + n - 1; i >= at; i--) {
    b[i] = toU8(toI32(x % toI64(10)) + 48)
    x = x / toI64(10)
  }
}
