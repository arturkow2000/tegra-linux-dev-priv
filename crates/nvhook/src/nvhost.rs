// SPDX-License-Identifier: GPL-2.0-only
//! /dev/nvhost-ctrl (syncpoints) and the /dev/nvhost-gr2d and gr3d channels
//! (command submission). The ABI is the downstream R16 kernel's, see
//! nvhost-compat/nvhost_abi.h.

use std::ffi::c_int;

use rustix::{
    io::Errno,
    ioctl::{Opcode, opcode},
};

use crate::device::{Device, stub, unknown_ioctl};

// filled in as the ioctls get implemented
#[allow(dead_code)]
mod abi {
    #[repr(C)]
    pub struct GetParam {
        pub value: u32,
    }

    /// SUBMIT_EXT; write() then takes the cmdbufs, relocs, waitchks and,
    /// from version 2, reloc shifts.
    #[repr(C)]
    pub struct SubmitHdrExt {
        pub syncpt_id: u32,
        pub syncpt_incrs: u32,
        pub num_cmdbufs: u32,
        pub num_relocs: u32,
        pub submit_version: u32,
        pub num_waitchks: u32,
        pub waitchk_mask: u32,
        pub pad: [u32; 5],
    }

    #[repr(C)]
    pub struct SetNvmapFd {
        pub fd: u32,
    }

    #[repr(C)]
    pub struct Read3dReg {
        pub offset: u32,
        pub value: u32,
    }

    #[repr(C)]
    pub struct ClkRate {
        pub rate: u64,
    }

    #[repr(C)]
    pub struct SetTimeout {
        pub timeout: u32,
    }

    #[repr(C)]
    pub struct SetPriority {
        pub priority: u32,
    }

    #[repr(C)]
    pub struct SyncptRead {
        pub id: u32,
        pub value: u32,
    }

    #[repr(C)]
    pub struct SyncptIncr {
        pub id: u32,
    }

    #[repr(C)]
    pub struct SyncptWait {
        pub id: u32,
        pub thresh: u32,
        pub timeout: i32,
    }

    #[repr(C)]
    pub struct SyncptWaitex {
        pub id: u32,
        pub thresh: u32,
        pub timeout: i32,
        pub value: u32,
    }

    #[repr(C)]
    pub struct ModuleMutex {
        pub id: u32,
        pub lock: u32,
    }

    #[repr(C)]
    pub struct ModuleRegrdwr {
        pub id: u32,
        pub num_offsets: u32,
        pub block_size: u32,
        pub offsets: u32,
        pub values: u32,
        pub write: u32,
    }
}

const MAGIC: u8 = b'H';

const CTRL_SYNCPT_READ: Opcode = opcode::read_write::<abi::SyncptRead>(MAGIC, 1);
const CTRL_SYNCPT_INCR: Opcode = opcode::write::<abi::SyncptIncr>(MAGIC, 2);
const CTRL_SYNCPT_WAIT: Opcode = opcode::write::<abi::SyncptWait>(MAGIC, 3);
const CTRL_MODULE_MUTEX: Opcode = opcode::read_write::<abi::ModuleMutex>(MAGIC, 4);
const CTRL_MODULE_REGRDWR: Opcode = opcode::read_write::<abi::ModuleRegrdwr>(MAGIC, 5);
const CTRL_SYNCPT_WAITEX: Opcode = opcode::read_write::<abi::SyncptWaitex>(MAGIC, 6);
const CTRL_GET_VERSION: Opcode = opcode::read::<abi::GetParam>(MAGIC, 7);

const CHANNEL_FLUSH: Opcode = opcode::read::<abi::GetParam>(MAGIC, 1);
const CHANNEL_GET_SYNCPOINTS: Opcode = opcode::read::<abi::GetParam>(MAGIC, 2);
const CHANNEL_GET_WAITBASES: Opcode = opcode::read::<abi::GetParam>(MAGIC, 3);
const CHANNEL_GET_MODMUTEXES: Opcode = opcode::read::<abi::GetParam>(MAGIC, 4);
const CHANNEL_SET_NVMAP_FD: Opcode = opcode::write::<abi::SetNvmapFd>(MAGIC, 5);
const CHANNEL_NULL_KICKOFF: Opcode = opcode::read::<abi::GetParam>(MAGIC, 6);
const CHANNEL_SUBMIT_EXT: Opcode = opcode::write::<abi::SubmitHdrExt>(MAGIC, 7);
const CHANNEL_READ_3D_REG: Opcode = opcode::read_write::<abi::Read3dReg>(MAGIC, 8);
const CHANNEL_GET_CLK_RATE: Opcode = opcode::read::<abi::ClkRate>(MAGIC, 9);
const CHANNEL_SET_CLK_RATE: Opcode = opcode::write::<abi::ClkRate>(MAGIC, 10);
const CHANNEL_SET_TIMEOUT: Opcode = opcode::write::<abi::SetTimeout>(MAGIC, 11);
const CHANNEL_GET_TIMEDOUT: Opcode = opcode::read::<abi::GetParam>(MAGIC, 12);
const CHANNEL_SET_PRIORITY: Opcode = opcode::write::<abi::SetPriority>(MAGIC, 13);

/// /dev/nvhost-ctrl
pub struct Ctrl;

impl Device for Ctrl {
    fn name(&self) -> &str {
        "nvhost-ctrl"
    }

    fn ioctl(&self, request: Opcode, _arg: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CTRL_SYNCPT_READ => stub(name, "SYNCPT_READ"),
            CTRL_SYNCPT_INCR => stub(name, "SYNCPT_INCR"),
            CTRL_SYNCPT_WAIT => stub(name, "SYNCPT_WAIT"),
            CTRL_MODULE_MUTEX => stub(name, "MODULE_MUTEX"),
            CTRL_MODULE_REGRDWR => stub(name, "MODULE_REGRDWR"),
            CTRL_SYNCPT_WAITEX => stub(name, "SYNCPT_WAITEX"),
            CTRL_GET_VERSION => stub(name, "GET_VERSION"),
            _ => unknown_ioctl(name, request),
        }
    }
}

/// A channel of an engine, /dev/nvhost-gr2d or /dev/nvhost-gr3d. Submits are
/// a SUBMIT_EXT ioctl, write() of its payload and FLUSH.
pub struct Channel {
    name: &'static str,
}

impl Channel {
    pub fn new(name: &'static str) -> Self {
        Self { name }
    }
}

impl Device for Channel {
    fn name(&self) -> &str {
        self.name
    }

    fn ioctl(&self, request: Opcode, _arg: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CHANNEL_FLUSH => stub(name, "FLUSH"),
            CHANNEL_GET_SYNCPOINTS => stub(name, "GET_SYNCPOINTS"),
            CHANNEL_GET_WAITBASES => stub(name, "GET_WAITBASES"),
            CHANNEL_GET_MODMUTEXES => stub(name, "GET_MODMUTEXES"),
            CHANNEL_SET_NVMAP_FD => stub(name, "SET_NVMAP_FD"),
            CHANNEL_NULL_KICKOFF => stub(name, "NULL_KICKOFF"),
            CHANNEL_SUBMIT_EXT => stub(name, "SUBMIT_EXT"),
            CHANNEL_READ_3D_REG => stub(name, "READ_3D_REG"),
            CHANNEL_GET_CLK_RATE => stub(name, "GET_CLK_RATE"),
            CHANNEL_SET_CLK_RATE => stub(name, "SET_CLK_RATE"),
            CHANNEL_SET_TIMEOUT => stub(name, "SET_TIMEOUT"),
            CHANNEL_GET_TIMEDOUT => stub(name, "GET_TIMEDOUT"),
            CHANNEL_SET_PRIORITY => stub(name, "SET_PRIORITY"),
            _ => unknown_ioctl(name, request),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The values the blobs use, from the C header.
    #[test]
    fn opcodes() {
        assert_eq!(CTRL_SYNCPT_WAITEX, 0xc0104806);
        assert_eq!(CHANNEL_SUBMIT_EXT, 0x40304807);
        assert_eq!(CHANNEL_GET_CLK_RATE, 0x80084809);
    }
}
