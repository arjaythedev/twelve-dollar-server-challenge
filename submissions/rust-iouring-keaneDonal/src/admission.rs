//! Ownership of preselected fixed-file slots for single-shot accepts.
//! The transport owns all SQEs and buffers. It publishes both halves of a
//! soft link together and requests a completion for each, even on success.
use std::io;

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Accepted {
    Linked,   // Installed and receive already submitted.
    Plain,    // Installed. The caller must arm a receive or readiness poll.
    Rejected, // No installed socket. Do not initialize a stream.
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Read {
    Deliver, // Run normal receive processing, including EOF and ENOBUFS.
    Discard, // Recycle any buffer. There is no live stream for this CQE.
    Rearm,   // Recycle any buffer and arm a separate receive on the live slot.
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
enum State {
    Free,
    PendingLinked,
    PendingPlain,
    WaitRead,   // Failed accept, waiting for cancelled receive.
    WaitAccept, // Failed receive prep/cancellation observed first.
    LinkedNew,  // Successful accept, no receive completion yet.
    New,        // First complete request has not been decoded yet.
    Open,
}

pub(crate) struct Admission {
    states: Vec<State>,
    // Allocate sequentially during growth. Only touch this stack on churn.
    returned: Vec<u16>,
    next: usize,
    linked: bool,
}

fn unsupported(result: i32) -> bool {
    result == -libc::EINVAL || result == -libc::EOPNOTSUPP || result == -libc::ENOSYS
}

impl Admission {
    pub(crate) fn new(slots: usize, linked: bool) -> Self {
        assert!(slots <= u16::MAX as usize + 1);
        Self {
            states: vec![State::Free; slots],
            returned: Vec::with_capacity(slots),
            next: 0,
            linked: linked && slots != 0,
        }
    }

    pub(crate) fn linked(&self) -> bool { self.linked }

    // Preserve the mode of every outstanding reservation. Even in fallback
    // all subsequent accepts use an explicit slot from the same allocator.
    pub(crate) fn disable_links(&mut self) { self.linked = false; }

    pub(crate) fn available(&self) -> usize {
        self.states.len() - self.next + self.returned.len()
    }

    pub(crate) fn reserve(&mut self) -> Option<u32> {
        let i = if let Some(slot) = self.returned.pop() {
            slot as usize
        } else {
            if self.next == self.states.len() { return None; }
            self.next += 1;
            self.next - 1
        };
        assert!(self.states[i] == State::Free);
        self.states[i] = if self.linked { State::PendingLinked } else { State::PendingPlain };
        Some(i as u32)
    }

    fn release(&mut self, slot: u32) {
        let state = &mut self.states[slot as usize];
        assert!(*state != State::Free);
        *state = State::Free;
        self.returned.push(slot as u16);
    }

    pub(crate) fn accepted(&mut self, slot: u32, result: i32) -> io::Result<Accepted> {
        let i = slot as usize;
        let state = match self.states.get(i).copied() {
            Some(s @ (State::PendingLinked | State::PendingPlain | State::WaitAccept)) => s,
            _ => return Err(io::Error::other("unexpected direct accept completion")),
        };
        // An explicitly selected destination reports zero, never a new fd.
        if result > 0 { return Err(io::Error::other("unexpected direct accept result")); }
        if result == 0 {
            return Ok(if state == State::PendingLinked {
                self.states[i] = State::LinkedNew;
                Accepted::Linked
            } else {
                if state == State::WaitAccept { self.disable_links(); }
                self.states[i] = State::New;
                Accepted::Plain
            });
        }
        if state != State::PendingPlain && unsupported(result) {
            self.disable_links();
        } else if !matches!(-result, libc::ECONNABORTED | libc::EINTR | libc::ECANCELED |
                                    libc::EAGAIN | libc::EPROTO) {
            return Err(io::Error::from_raw_os_error(-result));
        }
        if state == State::PendingLinked {
            self.states[i] = State::WaitRead;
        } else {
            self.release(slot);
        }
        Ok(Accepted::Rejected)
    }

    #[inline]
    pub(crate) fn read(&mut self, slot: u32, result: i32, more: bool) -> io::Result<Read> {
        let Some(state) = self.states.get_mut(slot as usize) else {
            return Err(io::Error::other("invalid fixed receive slot"));
        };
        match *state {
            State::Open | State::New => Ok(Read::Deliver),
            State::LinkedNew => {
                *state = State::New;
                if !more && (unsupported(result) || result == -libc::ECANCELED ||
                             result == -libc::EBADF) {
                    // This receive was rejected. The accepted file is still
                    // live. Do not recycle its slot or lose first-read status.
                    self.disable_links();
                    return Ok(Read::Rearm);
                }
                Ok(Read::Deliver)
            }
            State::PendingLinked | State::WaitRead if result < 0 && !more => {
                if *state == State::PendingLinked {
                    *state = State::WaitAccept;
                } else {
                    self.release(slot);
                }
                if unsupported(result) || result == -libc::EBADF { self.disable_links(); }
                Ok(Read::Discard)
            }
            _ => Err(io::Error::other("unexpected linked receive completion")),
        }
    }

    // Consume on a fully decoded frame only. Fragments, starvation and
    // rearming the receive must not clear a connection's first-request mark.
    #[inline]
    pub(crate) fn take_first(&mut self, slot: u32) -> bool {
        let Some(state) = self.states.get_mut(slot as usize) else { return false; };
        if *state != State::New { return false; }
        *state = State::Open;
        true
    }

    // The transport first waits for terminal receive, pending shutdown or
    // cancel, and all send completions. Call only upon successful direct close.
    pub(crate) fn closed(&mut self, slot: u32) -> io::Result<()> {
        if !matches!(self.states.get(slot as usize), Some(State::New | State::Open)) {
            return Err(io::Error::other("unexpected direct close completion"));
        }
        self.release(slot);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reservations_do_not_alias_at_the_fixed_table_limit() {
        let mut a = Admission::new(65_535, true);
        for i in 0..65_535 { assert_eq!(a.reserve(), Some(i)); }
        assert_eq!(a.available(), 0);
        assert_eq!(a.reserve(), None);
        assert!(a.closed(65_534).is_err());
        assert!(a.accepted(65_535, 0).is_err());
        assert_eq!(a.accepted(65_534, 0).unwrap(), Accepted::Linked);
        assert!(a.closed(65_534).is_err());
        assert_eq!(a.read(65_534, 0, false).unwrap(), Read::Deliver);
        a.closed(65_534).unwrap();
        assert!(a.closed(65_534).is_err());
        assert_eq!(a.reserve(), Some(65_534));
        assert_eq!(a.reserve(), None);
    }

    #[test]
    fn failed_accept_and_terminal_receive_can_complete_in_either_order() {
        let mut a = Admission::new(1, true);
        for first_accept in [true, false] {
            let slot = a.reserve().unwrap();
            if first_accept {
                assert_eq!(a.accepted(slot, -libc::ECONNABORTED).unwrap(), Accepted::Rejected);
                assert!(a.read(slot, -libc::ECANCELED, true).is_err());
                assert_eq!(a.reserve(), None);
                assert_eq!(a.read(slot, -libc::ECANCELED, false).unwrap(), Read::Discard);
            } else {
                assert_eq!(a.read(slot, -libc::ECANCELED, false).unwrap(), Read::Discard);
                assert_eq!(a.reserve(), None);
                assert_eq!(a.accepted(slot, -libc::EINTR).unwrap(), Accepted::Rejected);
            }
            assert!(a.linked());
            assert_eq!(a.available(), 1);
        }
    }

    #[test]
    fn disabling_links_keeps_inflight_reservations_and_rearms_live_files() {
        let mut a = Admission::new(3, true);
        let x = a.reserve().unwrap();
        let y = a.reserve().unwrap();
        assert_eq!(a.accepted(x, 0).unwrap(), Accepted::Linked);
        assert_eq!(a.read(x, -libc::EINVAL, false).unwrap(), Read::Rearm);
        assert!(!a.linked());
        let z = a.reserve().unwrap();
        assert_eq!(a.reserve(), None);
        assert_eq!(a.accepted(y, 0).unwrap(), Accepted::Linked);
        assert_eq!(a.accepted(z, 0).unwrap(), Accepted::Plain);
        assert_eq!(a.read(x, 23, true).unwrap(), Read::Deliver);
        assert!(a.take_first(x));
        assert!(!a.take_first(x));
    }

    #[test]
    fn unsupported_linked_prep_does_not_create_a_phantom_socket() {
        let mut a = Admission::new(1, true);
        assert_eq!(a.reserve(), Some(0));
        assert_eq!(a.read(0, -libc::EOPNOTSUPP, false).unwrap(), Read::Discard);
        assert!(!a.linked());
        assert_eq!(a.available(), 0);
        assert_eq!(a.accepted(0, -libc::ECANCELED).unwrap(), Accepted::Rejected);
        assert_eq!(a.reserve(), Some(0));
        assert_eq!(a.accepted(0, -libc::ECONNABORTED).unwrap(), Accepted::Rejected);
        assert_eq!(a.available(), 1);
    }

    #[test]
    fn rejected_read_before_successful_accept_needs_a_new_receive() {
        let mut a = Admission::new(1, true);
        assert_eq!(a.reserve(), Some(0));
        assert_eq!(a.read(0, -libc::ECANCELED, false).unwrap(), Read::Discard);
        assert_eq!(a.accepted(0, 0).unwrap(), Accepted::Plain);
        assert!(!a.linked());
        assert_eq!(a.available(), 0);
        assert_eq!(a.read(0, 3, true).unwrap(), Read::Deliver);
        assert!(a.take_first(0));
    }

    #[test]
    fn partial_input_and_starvation_preserve_first_until_full_decode() {
        let mut a = Admission::new(1, true);
        let slot = a.reserve().unwrap();
        assert_eq!(a.accepted(slot, 0).unwrap(), Accepted::Linked);
        assert_eq!(a.read(slot, 4, true).unwrap(), Read::Deliver);
        assert_eq!(a.read(slot, -libc::ENOBUFS, false).unwrap(), Read::Deliver);
        assert_eq!(a.read(slot, 90, true).unwrap(), Read::Deliver);
        assert!(a.take_first(slot));
        assert!(!a.take_first(slot));
        assert_eq!(a.read(slot, 0, false).unwrap(), Read::Deliver);
        a.closed(slot).unwrap();
        assert_eq!(a.reserve(), Some(slot));
        assert_eq!(a.accepted(slot, 0).unwrap(), Accepted::Linked);
        assert_eq!(a.read(slot, 20, true).unwrap(), Read::Deliver);
        assert!(a.take_first(slot));
    }

    #[test]
    fn plain_readiness_uses_the_same_ownership_and_first_frame_rules() {
        let mut a = Admission::new(1, false);
        assert!(!a.linked());
        assert_eq!(a.reserve(), Some(0));
        assert_eq!(a.accepted(0, 0).unwrap(), Accepted::Plain);
        assert!(a.take_first(0));
        assert!(!a.take_first(0));
        a.closed(0).unwrap();
        assert_eq!(a.reserve(), Some(0));
        assert!(!Admission::new(0, false).take_first(0));
    }
}
