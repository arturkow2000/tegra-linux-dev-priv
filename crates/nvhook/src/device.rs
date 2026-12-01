// SPDX-License-Identifier: GPL-2.0-only
//! An emulated device file, one per open().

use std::ffi::c_int;

use rustix::{io::Errno, ioctl::Opcode};

pub trait Device: Send + Sync {
    /// The device node, for messages.
    fn name(&self) -> &str;

    /// Returns the ioctl's result, or the errno to fail it with.
    fn ioctl(&self, request: Opcode, _arg: usize) -> Result<c_int, Errno> {
        unknown_ioctl(self.name(), request)
    }

    fn read(&self, _buf: &mut [u8]) -> Result<usize, Errno> {
        stub(self.name(), "read")
    }

    fn write(&self, _buf: &[u8]) -> Result<usize, Errno> {
        stub(self.name(), "write")
    }

    /// mmap() of the file, returning the mapping's address.
    fn mmap(
        &self,
        _addr: usize,
        _len: usize,
        _prot: c_int,
        _flags: c_int,
        _offset: i64,
    ) -> Result<usize, Errno> {
        stub(self.name(), "mmap")
    }
}

/// An operation the device has but we don't emulate yet.
pub fn stub<T>(device: &str, what: &str) -> Result<T, Errno> {
    log::warn!("{device}: {what} not implemented");
    Err(Errno::OPNOTSUPP)
}

pub fn unknown_ioctl<T>(device: &str, request: Opcode) -> Result<T, Errno> {
    log::warn!("{device}: unknown ioctl 0x{request:08x}");
    Err(Errno::NOTTY)
}
