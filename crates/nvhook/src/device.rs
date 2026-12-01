// SPDX-License-Identifier: GPL-2.0-only
//! An emulated device file, one per open().

use std::ffi::c_int;

use bytemuck::Pod;
use rustix::{io::Errno, ioctl::Opcode};

use crate::events;

pub trait Device: Send + Sync {
    /// The device node, for messages.
    fn name(&self) -> &str;

    /// Whether it's /dev/nvmap, which channels take with SET_NVMAP_FD.
    fn is_nvmap(&self) -> bool {
        false
    }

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
    events::unimplemented(device.as_bytes(), what.as_bytes());
    Err(Errno::OPNOTSUPP)
}

pub fn unknown_ioctl<T>(device: &str, request: Opcode) -> Result<T, Errno> {
    events::unknown_ioctl(request, device.as_bytes());
    Err(Errno::NOTTY)
}

/// The structure an ioctl's argument points to.
pub fn arg<'a, T: Pod>(arg: usize) -> Result<&'a mut T, Errno> {
    let ptr = arg as *mut T;
    if ptr.is_null() || !ptr.is_aligned() {
        return Err(Errno::FAULT);
    }
    // SAFETY: the blobs pass a valid T for the request, and any bits are one
    Ok(unsafe { &mut *ptr })
}
