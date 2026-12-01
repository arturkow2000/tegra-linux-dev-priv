// SPDX-License-Identifier: GPL-2.0-only
//! What libnvrm and libnvrm_graphics call instead of libc's open(), close(),
//! ioctl(), mmap(), read(), write() and access(). Emulated device files are
//! memfds, so their fds are real and unique; everything else goes to libc.

use std::{
    collections::BTreeMap,
    ffi::{CStr, c_char, c_int, c_uint, c_ulong, c_void},
    os::fd::{AsRawFd, OwnedFd, RawFd},
    slice,
    sync::{Arc, Mutex},
};

use rustix::{
    fs::{MemfdFlags, memfd_create},
    io::Errno,
};

use crate::{
    device::Device,
    nvhost::{Channel, Ctrl},
    nvmap::Nvmap,
};

/// The device nodes the blobs know of that we care about.
#[derive(Clone, Copy)]
enum Node {
    Nvmap,
    NvhostCtrl,
    NvhostChannel(&'static str),
    /// Must not reach the kernel: other nvhost devices, the nvmap variant and
    /// ION, which libnvrm would use instead.
    Hidden,
}

impl Node {
    fn lookup(path: &CStr) -> Option<Self> {
        Some(match path.to_bytes() {
            b"/dev/nvmap" => Self::Nvmap,
            b"/dev/nvhost-ctrl" => Self::NvhostCtrl,
            b"/dev/nvhost-gr2d" => Self::NvhostChannel("nvhost-gr2d"),
            b"/dev/nvhost-gr3d" => Self::NvhostChannel("nvhost-gr3d"),
            b"/dev/knvmap" | b"/dev/ion" => Self::Hidden,
            p if p.starts_with(b"/dev/nvhost-") => Self::Hidden,
            _ => return None,
        })
    }

    fn open(self) -> Option<Arc<dyn Device>> {
        Some(match self {
            Self::Nvmap => Arc::new(Nvmap),
            Self::NvhostCtrl => Arc::new(Ctrl),
            Self::NvhostChannel(name) => Arc::new(Channel::new(name)),
            Self::Hidden => return None,
        })
    }
}

struct File {
    /// Closed with the file; only reserves the fd number.
    _fd: OwnedFd,
    device: Arc<dyn Device>,
}

// shortcut: an fd closed or dup'ed by code we don't hook stays in the table
// under its number, hook that code too if the blobs ever do it
static FILES: Mutex<BTreeMap<RawFd, File>> = Mutex::new(BTreeMap::new());

fn device(fd: c_int) -> Option<Arc<dyn Device>> {
    FILES.lock().unwrap().get(&fd).map(|f| f.device.clone())
}

/// Sets errno and returns `ret`, the call's failure value.
fn fail<T>(err: Errno, ret: T) -> T {
    errno::set_errno(errno::Errno(err.raw_os_error()));
    ret
}

fn path<'a>(path: *const c_char) -> Option<&'a CStr> {
    // SAFETY: the caller passes a C string, or NULL which libc would fail
    (!path.is_null()).then(|| unsafe { CStr::from_ptr(path) })
}

fn open_device(path: &CStr, flags: c_int, node: Node) -> Result<c_int, Errno> {
    let Some(device) = node.open() else {
        log::info!("open({path:?}, 0x{flags:x}) -> ENOENT");
        return Err(Errno::NOENT);
    };
    let memfd_flags = if flags & libc::O_CLOEXEC != 0 {
        MemfdFlags::CLOEXEC
    } else {
        MemfdFlags::empty()
    };
    let fd = memfd_create(format!("nvhook:{}", device.name()), memfd_flags)?;
    let raw = fd.as_raw_fd();
    log::debug!("open({path:?}, 0x{flags:x}) -> {raw}");
    FILES.lock().unwrap().insert(raw, File { _fd: fd, device });
    Ok(raw)
}

pub unsafe extern "C" fn open(path_ptr: *const c_char, flags: c_int, mut args: ...) -> c_int {
    let mode: c_uint = if flags & libc::O_CREAT != 0 || flags & libc::O_TMPFILE == libc::O_TMPFILE {
        // SAFETY: open() takes the mode with these flags
        unsafe { args.next_arg() }
    } else {
        0
    };
    if let Some(p) = path(path_ptr)
        && let Some(node) = Node::lookup(p)
    {
        return open_device(p, flags, node).unwrap_or_else(|e| fail(e, -1));
    }
    // SAFETY: the caller's arguments
    unsafe { libc::open(path_ptr, flags, mode) }
}

pub unsafe extern "C" fn access(path_ptr: *const c_char, mode: c_int) -> c_int {
    match path(path_ptr).and_then(Node::lookup) {
        Some(Node::Hidden) => fail(Errno::NOENT, -1),
        Some(_) => 0,
        // SAFETY: the caller's arguments
        None => unsafe { libc::access(path_ptr, mode) },
    }
}

pub unsafe extern "C" fn close(fd: c_int) -> c_int {
    // dropping the file closes the memfd
    if FILES.lock().unwrap().remove(&fd).is_some() {
        return 0;
    }
    // SAFETY: the caller's fd, not one of ours
    unsafe { libc::close(fd) }
}

pub unsafe extern "C" fn ioctl(fd: c_int, request: c_ulong, mut args: ...) -> c_int {
    // SAFETY: the blobs' ioctls all take one pointer or integer argument; one
    // that doesn't just leaves a register we read and don't use
    let arg: usize = unsafe { args.next_arg() };
    match device(fd) {
        Some(device) => device
            .ioctl(request as _, arg)
            .unwrap_or_else(|e| fail(e, -1)),
        // SAFETY: the caller's arguments
        None => unsafe { libc::ioctl(fd, request, arg) },
    }
}

pub unsafe extern "C" fn read(fd: c_int, buf: *mut c_void, count: usize) -> isize {
    let Some(device) = device(fd) else {
        // SAFETY: the caller's arguments
        return unsafe { libc::read(fd, buf, count) };
    };
    if buf.is_null() && count != 0 {
        return fail(Errno::FAULT, -1);
    }
    // SAFETY: read() writes up to count bytes to buf
    let buf = unsafe { slice::from_raw_parts_mut(buf.cast(), count) };
    device
        .read(buf)
        .map_or_else(|e| fail(e, -1), |n| n as isize)
}

pub unsafe extern "C" fn write(fd: c_int, buf: *const c_void, count: usize) -> isize {
    let Some(device) = device(fd) else {
        // SAFETY: the caller's arguments
        return unsafe { libc::write(fd, buf, count) };
    };
    if buf.is_null() && count != 0 {
        return fail(Errno::FAULT, -1);
    }
    // SAFETY: write() reads count bytes from buf
    let buf = unsafe { slice::from_raw_parts(buf.cast(), count) };
    device
        .write(buf)
        .map_or_else(|e| fail(e, -1), |n| n as isize)
}

// off_t is i32 on the device, i64 only on the host running the tests
#[allow(clippy::useless_conversion)]
pub unsafe extern "C" fn mmap(
    addr: *mut c_void,
    len: usize,
    prot: c_int,
    flags: c_int,
    fd: c_int,
    offset: libc::off_t,
) -> *mut c_void {
    match device(fd) {
        Some(device) => device
            .mmap(addr as usize, len, prot, flags, offset.into())
            .map_or_else(|e| fail(e, libc::MAP_FAILED), |a| a as *mut c_void),
        // SAFETY: the caller's arguments
        None => unsafe { libc::mmap(addr, len, prot, flags, fd, offset) },
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn errno() -> i32 {
        errno::errno().0
    }

    /// An emulated file from open() to close(), and the nodes we hide.
    #[test]
    fn emulated_file() {
        unsafe {
            let fd = open(c"/dev/nvmap".as_ptr(), libc::O_RDWR | libc::O_CLOEXEC);
            assert!(fd >= 0);
            assert_eq!(access(c"/dev/nvmap".as_ptr(), libc::R_OK), 0);

            // NVMAP_IOC_CREATE, a stub
            assert_eq!(ioctl(fd, 0xc0084e00, 0usize), -1);
            assert_eq!(errno(), libc::EOPNOTSUPP);
            assert_eq!(ioctl(fd, 0x1234, 0usize), -1);
            assert_eq!(errno(), libc::ENOTTY);
            assert_eq!(write(fd, b"x".as_ptr().cast(), 1), -1);
            assert_eq!(errno(), libc::EOPNOTSUPP);
            assert_eq!(
                mmap(
                    core::ptr::null_mut(),
                    4096,
                    libc::PROT_READ,
                    libc::MAP_SHARED,
                    fd,
                    0
                ),
                libc::MAP_FAILED
            );

            assert_eq!(close(fd), 0);
            // gone, and the memfd with it
            assert_eq!(close(fd), -1);
            assert_eq!(errno(), libc::EBADF);

            assert_eq!(open(c"/dev/nvhost-vi".as_ptr(), libc::O_RDWR), -1);
            assert_eq!(errno(), libc::ENOENT);
            assert_eq!(access(c"/dev/ion".as_ptr(), libc::F_OK), -1);
            assert_eq!(errno(), libc::ENOENT);
        }
    }
}
