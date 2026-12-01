// SPDX-License-Identifier: GPL-2.0-only
//! Implicit sync of dma-bufs: their fences as sync_files, in and out
//! (include/uapi/linux/dma-buf.h, sync_file.h). Tegra DRM jobs don't fence
//! the buffers they use, so scanout and other drivers wouldn't wait for
//! them; nvhook does it for the buffers it shares, see nvhost's flush.
//!
//! host1x fences each have a context of their own and are only marked
//! signalled once signalling is enabled, by a wait. A dma-buf's fences are
//! only replaced by later ones of the same context or once signalled, so
//! without [`enable_signaling`] they pile up, and a job waiting for them all
//! may not fit host1x's push buffer, which hangs the channel for good.

use std::os::fd::{AsRawFd, BorrowedFd, FromRawFd, OwnedFd};

use bytemuck::{Pod, Zeroable};
use rustix::{
    event::{PollFd, PollFlags, Timespec, poll},
    io::Errno,
    ioctl::{self, Opcode, Setter, Updater, opcode},
};

/// For a writer: every fence, readers' too.
pub const DMA_BUF_SYNC_WRITE: u32 = 2;

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable, Default)]
struct DmaBufSyncFile {
    flags: u32,
    fd: i32,
}

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable)]
struct SyncMergeData {
    name: [u8; 32],
    fd2: i32,
    fence: i32,
    flags: u32,
    pad: u32,
}

const DMA_BUF_IOCTL_EXPORT_SYNC_FILE: Opcode = opcode::read_write::<DmaBufSyncFile>(b'b', 2);
const DMA_BUF_IOCTL_IMPORT_SYNC_FILE: Opcode = opcode::write::<DmaBufSyncFile>(b'b', 3);
const SYNC_IOC_MERGE: Opcode = opcode::read_write::<SyncMergeData>(b'>', 3);
const SYNC_IOC_FILE_INFO: Opcode = opcode::read_write::<SyncFileInfo>(b'>', 4);

#[repr(C)]
#[derive(Clone, Copy, Pod, Zeroable)]
struct SyncFileInfo {
    name: [u8; 32],
    status: i32,
    flags: u32,
    num_fences: u32,
    pad: u32,
    sync_fence_info: u64,
}

/// Takes over an fd the kernel just returned.
fn owned(fd: i32) -> Result<OwnedFd, Errno> {
    if fd < 0 {
        return Err(Errno::IO);
    }
    // SAFETY: a new fd, which nothing else owns
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

/// The fences a user of the dma-buf, `flags` says how, must wait for.
pub fn export(dmabuf: BorrowedFd<'_>, flags: u32) -> Result<OwnedFd, Errno> {
    let mut args = DmaBufSyncFile { flags, fd: -1 };
    // SAFETY: the ioctl takes and fills in this struct
    unsafe {
        ioctl::ioctl(
            dmabuf,
            Updater::<DMA_BUF_IOCTL_EXPORT_SYNC_FILE, _>::new(&mut args),
        )
    }?;
    owned(args.fd)
}

/// Adds a fence to the dma-buf, for a user `flags` says how.
pub fn import(dmabuf: BorrowedFd<'_>, fence: BorrowedFd<'_>, flags: u32) -> Result<(), Errno> {
    let args = DmaBufSyncFile {
        flags,
        fd: fence.as_raw_fd(),
    };
    // SAFETY: the ioctl reads this struct
    unsafe {
        ioctl::ioctl(
            dmabuf,
            Setter::<DMA_BUF_IOCTL_IMPORT_SYNC_FILE, _>::new(args),
        )
    }
}

/// A sync_file signalled once both are.
pub fn merge(a: BorrowedFd<'_>, b: BorrowedFd<'_>) -> Result<OwnedFd, Errno> {
    let mut args = SyncMergeData {
        name: [0; 32],
        fd2: b.as_raw_fd(),
        fence: -1,
        flags: 0,
        pad: 0,
    };
    args.name[..6].copy_from_slice(b"nvhook");
    // SAFETY: the ioctl takes and fills in this struct
    unsafe { ioctl::ioctl(a, Updater::<SYNC_IOC_MERGE, _>::new(&mut args)) }?;
    owned(args.fence)
}

/// How many fences the sync_file is made of.
pub fn num_fences(fence: BorrowedFd<'_>) -> Result<u32, Errno> {
    // without an array to fill in, only the count
    let mut args = SyncFileInfo::zeroed();
    // SAFETY: the ioctl takes and fills in this struct
    unsafe { ioctl::ioctl(fence, Updater::<SYNC_IOC_FILE_INFO, _>::new(&mut args)) }?;
    Ok(args.num_fences)
}

/// Makes the fence get marked signalled once it is, see the module.
pub fn enable_signaling(fence: BorrowedFd<'_>) -> Result<(), Errno> {
    let timeout = Timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    poll(
        &mut [PollFd::from_borrowed_fd(fence, PollFlags::IN)],
        Some(&timeout),
    )?;
    Ok(())
}

/// Waits for the fence on the CPU.
pub fn wait(fence: BorrowedFd<'_>) -> Result<(), Errno> {
    loop {
        match poll(&mut [PollFd::from_borrowed_fd(fence, PollFlags::IN)], None) {
            Err(Errno::INTR) => continue,
            r => return r.map(|_| ()),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// From the C headers.
    #[test]
    fn opcodes() {
        assert_eq!(DMA_BUF_IOCTL_EXPORT_SYNC_FILE, 0xc0086202);
        assert_eq!(DMA_BUF_IOCTL_IMPORT_SYNC_FILE, 0x40086203);
        assert_eq!(SYNC_IOC_MERGE, 0xc0303e03);
        assert_eq!(SYNC_IOC_FILE_INFO, 0xc0383e04);
    }
}
