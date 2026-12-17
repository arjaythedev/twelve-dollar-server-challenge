use std::{
    io,
    os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd},
};

use crate::sys::{cvt, eventfd};

pub struct EventFd(OwnedFd);

impl EventFd {
    pub fn new() -> io::Result<Self> {
        let res = unsafe { eventfd::eventfd(0, eventfd::EFD_NONBLOCK | eventfd::EFD_CLOEXEC) };
        let fd = cvt(res)?;
        Ok(Self(unsafe { OwnedFd::from_raw_fd(fd) }))
    }

    // zeroes the counter so the next poll only fires on a new signal; EAGAIN just means it was already 0
    pub fn reset(&self) {
        let mut value = 0;
        unsafe { eventfd::eventfd_read(self.0.as_raw_fd(), &mut value) };
    }
}

impl AsRawFd for EventFd {
    fn as_raw_fd(&self) -> RawFd {
        self.0.as_raw_fd()
    }
}
