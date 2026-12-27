//! Linux receive times are scheduling hints, never protocol or expiry clocks.
//! Each recvmsg completion describes one TCP chunk. A split or coalesced HTTP
//! frame need not have the same age as the last packet in that chunk.
use io_uring::{opcode, squeue, types::Fixed};
use socket2::Socket;
use std::io;
use std::os::fd::AsRawFd;
use std::time::{SystemTime, UNIX_EPOCH};

// Multishot recvmsg writes io_uring_recvmsg_out, the *reserved* name and
// control regions, then payload. The name reservation is zero. On 64-bit
// Linux a single SCM_TIMESTAMPNS fills the entire 32-byte control region.
const CONTROL: usize = 32;
const OFFSET: usize = 16 + CONTROL;
const _: () = assert!(std::mem::size_of::<libc::cmsghdr>() == 16 &&
                     std::mem::size_of::<libc::timespec>() == 16);

#[derive(Debug)]
pub struct Packet {
    pub offset: usize,
    pub len: usize,
    pub seen: Option<u64>,
    pub bad_control: bool,
}

#[derive(Default)]
struct Clock {
    mono_us: u64,
    wall_ns: u64,
    floor_ns: u64,
}

impl Clock {
    fn update(&mut self, mono_us: u64, wall_ns: u64) {
        if self.wall_ns != 0 {
            let elapsed = mono_us.saturating_sub(self.mono_us).saturating_mul(1000);
            let predicted = self.wall_ns.saturating_add(elapsed);
            if mono_us < self.mono_us || predicted.abs_diff(wall_ns) > 2_000_000 {
                // Disregard records spanning a wall-clock step or long pause
                // between samples. Newer records can use the new anchor.
                self.floor_ns = wall_ns.saturating_add(1);
            }
        }
        self.mono_us = mono_us;
        self.wall_ns = wall_ns;
    }

    fn convert(&self, stamp_ns: u64) -> Option<u64> {
        if stamp_ns < self.floor_ns || stamp_ns == 0 { return None; }
        let age_ns = self.wall_ns.checked_sub(stamp_ns)?;
        if age_ns > 60_000_000_000 { return None; }
        self.mono_us.checked_sub(age_ns / 1000)
    }
}

// Avoid unaligned loads through libc pointers. A shorter control reservation
// cannot fit the only ancillary record requested by this listener.
fn timestamp(control: &[u8]) -> Option<u64> {
    let c = control.get(..CONTROL)?;
    if u64::from_ne_bytes(c[..8].try_into().ok()?) != CONTROL as u64 ||
        i32::from_ne_bytes(c[8..12].try_into().ok()?) != libc::SOL_SOCKET ||
        i32::from_ne_bytes(c[12..16].try_into().ok()?) != libc::SO_TIMESTAMPNS {
        return None;
    }
    let seconds = u64::from_ne_bytes(c[16..24].try_into().ok()?);
    let nanos = u64::from_ne_bytes(c[24..32].try_into().ok()?);
    if nanos >= 1_000_000_000 { return None; }
    seconds.checked_mul(1_000_000_000)?.checked_add(nanos)
}

pub struct Receiver {
    // The address passed in an SQE stays valid across moves and fallback.
    // Lane must drop its ring before dropping this field.
    header: Box<libc::msghdr>,
    enabled: bool,
    clock: Clock,
    valid: u64,
    missing: u64,
    invalid: u64,
}

impl Receiver {
    fn template(enabled: bool) -> Self {
        // SAFETY: Linux msghdr is a C structure of raw pointers and lengths.
        // Multishot buffer selection supplies all output storage.
        let mut header: Box<libc::msghdr> = Box::new(unsafe { std::mem::zeroed() });
        header.msg_controllen = CONTROL;
        Self { header, enabled, clock: Clock::default(), valid: 0, missing: 0, invalid: 0 }
    }

    pub fn new(listener: &Socket, requested: bool) -> Self {
        let one: libc::c_int = 1;
        // SAFETY: setsockopt synchronously copies the integer. Children
        // inherit the option when the kernel creates the connected socket.
        let enabled = requested && unsafe {
            libc::setsockopt(listener.as_raw_fd(), libc::SOL_SOCKET, libc::SO_TIMESTAMPNS,
                std::ptr::from_ref(&one).cast(), std::mem::size_of_val(&one) as _)
        } == 0;
        if requested && !enabled {
            eprintln!("receive timestamp option unavailable: {}", io::Error::last_os_error());
        }
        Self::template(enabled)
    }

    pub fn op(&self, slot: u32, read: u64, stamped: u64) -> squeue::Entry {
        if self.enabled {
            opcode::RecvMsgMulti::new(Fixed(slot), self.header.as_ref(), 1)
                .build().user_data(stamped | slot as u64)
        } else {
            opcode::RecvMulti::new(Fixed(slot), 1).build().user_data(read | slot as u64)
        }
    }

    // Only call for a tagged recvmsg. Earlier in-flight stamped requests
    // must still be decoded, even after plain receives have been enabled.
    pub fn unsupported(&mut self, result: i32, more: bool) -> bool {
        if more || !(result == -libc::EINVAL || result == -libc::EOPNOTSUPP ||
                     result == -libc::ENOSYS) { return false; }
        if self.enabled {
            eprintln!("multishot recvmsg unavailable: {}", io::Error::from_raw_os_error(-result));
        }
        self.enabled = false;
        true
    }

    pub fn begin_batch(&mut self, now: u64) {
        let wall = SystemTime::now().duration_since(UNIX_EPOCH)
            .map(|v| v.as_nanos() as u64).unwrap_or_default();
        self.clock.update(now, wall);
    }

    pub fn decode(&mut self, bytes: &[u8]) -> io::Result<Packet> {
        // The fixed layout follows linux/io_uring.h. The lengths inside the
        // prefix are the true lengths, NOT offsets into the selected buffer.
        if bytes.len() < OFFSET { return Err(io::Error::other("short recvmsg output")); }
        let control = u32::from_ne_bytes(bytes[4..8].try_into().unwrap()) as usize;
        let len = u32::from_ne_bytes(bytes[8..12].try_into().unwrap()) as usize;
        let flags = i32::from_ne_bytes(bytes[12..16].try_into().unwrap());
        if flags & libc::MSG_TRUNC != 0 || len != bytes.len() - OFFSET {
            return Err(io::Error::other("truncated recvmsg payload"));
        }
        let mut packet = Packet { offset: OFFSET, len, seen: None, bad_control: false };
        // TCP EOF may have a positive CQE length containing only the prefix.
        if len == 0 { return Ok(packet); }
        if control == 0 && flags & libc::MSG_CTRUNC == 0 {
            self.missing += 1;
            return Ok(packet);
        }
        let stamp = if control == CONTROL && flags & libc::MSG_CTRUNC == 0 {
            timestamp(&bytes[16..OFFSET])
        } else { None };
        packet.bad_control = stamp.is_none();
        packet.seen = stamp.and_then(|ns| self.clock.convert(ns));
        if packet.seen.is_some() { self.valid += 1; } else { self.invalid += 1; }
        Ok(packet)
    }

    pub fn stats(&self) -> (bool, u64, u64, u64) {
        (self.enabled, self.valid, self.missing, self.invalid)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn record() -> Vec<u8> {
        let mut raw = Vec::new();
        for n in [0u32, 32, 4, 0] { raw.extend(n.to_ne_bytes()); }
        raw.extend(32u64.to_ne_bytes());
        raw.extend(libc::SOL_SOCKET.to_ne_bytes());
        raw.extend(libc::SO_TIMESTAMPNS.to_ne_bytes());
        raw.extend(101u64.to_ne_bytes());
        raw.extend(800_000_000u64.to_ne_bytes());
        raw.extend(b"GET ");
        raw
    }

    #[test]
    fn control_errors_preserve_payload_and_eof_is_not_http() {
        let mut rx = Receiver::template(true);
        rx.clock.update(1_000_000, 101_825_000_000);
        let raw = record();
        let packet = rx.decode(&raw).unwrap();
        assert_eq!(packet.seen, Some(975_000));
        assert_eq!(&raw[packet.offset..packet.offset + packet.len], b"GET ");
        assert!(rx.decode(&raw[..OFFSET-1]).is_err());
        assert!(rx.decode(&raw[..OFFSET+2]).is_err());
        let mut damaged = raw.clone();
        damaged[12..16].copy_from_slice(&libc::MSG_TRUNC.to_ne_bytes());
        assert!(rx.decode(&damaged).is_err());
        for (off, value) in [(12, libc::MSG_CTRUNC), (4, 33), (4, 24), (16, 8),
                            (24, 0), (28, 0), (40, 1_000_000_000)] {
            let mut damaged = raw.clone();
            damaged[off..off+4].copy_from_slice(&value.to_ne_bytes());
            let packet = rx.decode(&damaged).unwrap();
            assert!(packet.bad_control && packet.seen.is_none());
            assert_eq!(&damaged[packet.offset..], b"GET ");
        }
        let mut missing = raw;
        missing[4..8].fill(0);
        let packet = rx.decode(&missing).unwrap();
        assert!(!packet.bad_control && packet.seen.is_none() && packet.len == 4);
        assert_eq!(rx.decode(&[0; OFFSET]).unwrap().len, 0);
        assert_eq!(rx.stats(), (true, 1, 1, 7));
    }

    #[test]
    fn clock_rejects_future_stale_and_stepped_times() {
        let mut c = Clock::default();
        c.update(90_000_000, 100_000_000_000);
        assert_eq!(c.convert(100_000_000_001), None);
        assert_eq!(c.convert(39_999_999_999), None);
        c.update(90_010_000, 110_000_000_000);
        assert_eq!(c.convert(109_999_999_999), None);
        c.update(90_020_000, 110_010_000_000);
        assert_eq!(c.convert(110_002_000_000), Some(90_012_000));
        c.update(90_030_000, 109_000_000_000);
        assert_eq!(c.convert(109_000_000_000), None);
    }

    #[test]
    fn fallback_does_not_invalidate_pending_stamped_reads() {
        let mut rx = Receiver::template(true);
        assert!(!rx.unsupported(-libc::EAGAIN, false));
        assert!(!rx.unsupported(-libc::EINVAL, true));
        assert!(rx.unsupported(-libc::EINVAL, false));
        assert!(rx.unsupported(-libc::EOPNOTSUPP, false));
        rx.clock.update(1_000_000, 101_825_000_000);
        assert_eq!(rx.decode(&record()).unwrap().seen, Some(975_000));
        assert_eq!(rx.stats(), (false, 1, 0, 0));
    }
}
