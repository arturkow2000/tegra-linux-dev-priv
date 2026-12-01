// SPDX-License-Identifier: GPL-2.0-only
//! /dev/nvmap: memory handles. The ABI is the downstream R16 kernel's, see
//! nvhost-compat/nvmap_abi.h; "unsigned long" fields are u32, the blobs being
//! 32-bit.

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
    pub struct CreateHandle {
        /// key (CLAIM), id (FROM_ID) or size (CREATE)
        pub value: u32,
        pub handle: u32,
    }

    #[repr(C)]
    pub struct AllocHandle {
        pub handle: u32,
        pub heap_mask: u32,
        pub flags: u32,
        pub align: u32,
    }

    #[repr(C)]
    pub struct MapCaller {
        pub handle: u32,
        pub offset: u32,
        pub length: u32,
        pub flags: u32,
        pub addr: u32,
    }

    #[repr(C)]
    pub struct RwHandle {
        pub addr: u32,
        pub handle: u32,
        pub offset: u32,
        pub elem_size: u32,
        pub hmem_stride: u32,
        pub user_stride: u32,
        pub count: u32,
    }

    /// With count == 1, handles is the handle itself and the address is
    /// returned in addr; otherwise both point to arrays.
    #[repr(C)]
    pub struct PinHandle {
        pub handles: u32,
        pub addr: u32,
        pub count: u32,
    }

    #[repr(C)]
    pub struct HandleParam {
        pub handle: u32,
        pub param: u32,
        pub result: u32,
    }

    #[repr(C)]
    pub struct CacheOp {
        pub addr: u32,
        pub handle: u32,
        pub len: u32,
        pub op: i32,
    }
}

const MAGIC: u8 = b'N';
const CREATE: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 0);
const CLAIM: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 1);
const FROM_ID: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 2);
const ALLOC: Opcode = opcode::write::<abi::AllocHandle>(MAGIC, 3);
const FREE: Opcode = opcode::none(MAGIC, 4);
const MMAP: Opcode = opcode::read_write::<abi::MapCaller>(MAGIC, 5);
const WRITE: Opcode = opcode::write::<abi::RwHandle>(MAGIC, 6);
const READ: Opcode = opcode::write::<abi::RwHandle>(MAGIC, 7);
const PARAM: Opcode = opcode::read_write::<abi::HandleParam>(MAGIC, 8);
const PIN_MULT: Opcode = opcode::read_write::<abi::PinHandle>(MAGIC, 10);
const UNPIN_MULT: Opcode = opcode::write::<abi::PinHandle>(MAGIC, 11);
const CACHE: Opcode = opcode::write::<abi::CacheOp>(MAGIC, 12);
const GET_ID: Opcode = opcode::read_write::<abi::CreateHandle>(MAGIC, 13);

pub struct Nvmap;

impl Device for Nvmap {
    fn name(&self) -> &str {
        "nvmap"
    }

    fn ioctl(&self, request: Opcode, _arg: usize) -> Result<c_int, Errno> {
        let name = self.name();
        match request {
            CREATE => stub(name, "CREATE"),
            CLAIM => stub(name, "CLAIM"),
            FROM_ID => stub(name, "FROM_ID"),
            ALLOC => stub(name, "ALLOC"),
            FREE => stub(name, "FREE"),
            MMAP => stub(name, "MMAP"),
            WRITE => stub(name, "WRITE"),
            READ => stub(name, "READ"),
            PARAM => stub(name, "PARAM"),
            PIN_MULT => stub(name, "PIN_MULT"),
            UNPIN_MULT => stub(name, "UNPIN_MULT"),
            CACHE => stub(name, "CACHE"),
            GET_ID => stub(name, "GET_ID"),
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
        assert_eq!(CREATE, 0xc0084e00);
        assert_eq!(ALLOC, 0x40104e03);
        assert_eq!(FREE, 0x4e04);
        assert_eq!(MMAP, 0xc0144e05);
        assert_eq!(GET_ID, 0xc0084e0d);
    }
}
