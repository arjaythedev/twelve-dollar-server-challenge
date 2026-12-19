import { fileOpen, fileReadAt } from "nish:fs"

/** The fd of the file at `path` opened read-only, or -1 when it cannot be opened (Nish 0.67 answers a Result). */
export const openFd = (path: string): i32 => {
  const r = fileOpen(path)
  return r.isOk() ? r.value : -1
}

/** Bytes read into `buf[off..]` from `fd` at `pos`, at most `len`, or -1 on a failed read. */
export const readAt = (fd: i32, buf: u8[], off: i32, len: i32, pos: i64): i32 => {
  const r = fileReadAt(fd, buf, off, len, pos)
  return r.isOk() ? r.value : -1
}
