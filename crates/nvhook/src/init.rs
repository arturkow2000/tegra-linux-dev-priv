// SPDX-License-Identifier: GPL-2.0-only
//! Installs the hooks: finds the NVIDIA libraries in the process and points
//! their GOT slots at our functions. Runs from the constructor: core and libc
//! only, no std.

use core::{
    ffi::{CStr, c_char, c_int, c_void},
    mem::size_of,
    ops::Range,
    slice,
};

use ctor::ctor;
use goblin::{
    elf::{
        dynamic::{DT_JMPREL, DT_PLTRELSZ, DT_REL, DT_RELSZ, DT_STRTAB, DT_SYMTAB},
        reloc::{R_ARM_GLOB_DAT, R_ARM_JUMP_SLOT},
    },
    elf32::{
        reloc::{Rel, r_sym, r_type},
        sym::Sym,
    },
};

use crate::{
    dl::{self, PhdrInfo},
    hooks, logger,
};

enum Library {
    /// libnvrm.so
    Nvrm,
    /// libnvrm_graphics.so
    NvrmGraphics,
    /// libnvos.so
    Nvos,
}

impl Library {
    fn recognize(name: &[u8]) -> Option<Self> {
        let name = name.rsplit(|&c| c == b'/').next().unwrap_or(name);
        if name.starts_with(b"libnvrm.so") {
            Some(Self::Nvrm)
        } else if name.starts_with(b"libnvrm_graphics.so") {
            Some(Self::NvrmGraphics)
        } else if name.starts_with(b"libnvos.so") {
            Some(Self::Nvos)
        } else {
            None
        }
    }
}

/// A library the blobs load themselves may bring in libnvrm.
unsafe extern "C" fn hooked_dlopen(path: *const c_char, flags: c_int) -> *mut c_void {
    let h = unsafe { libc::dlopen(path, flags) };
    install();
    h
}

/// Our replacement for an import of `library`. The fd calls of libnvrm and
/// libnvrm_graphics are emulated by [`hooks`], which only runs once they're
/// called, so taking their addresses here doesn't involve std.
fn hook_for(library: &Library, name: &[u8]) -> Option<usize> {
    let hook: *const () = match (library, name) {
        (Library::Nvos, b"dlopen") => hooked_dlopen as _,
        (Library::Nvos, _) => return None,
        (_, b"open") => hooks::open as _,
        (_, b"access") => hooks::access as _,
        (_, b"close") => hooks::close as _,
        (_, b"ioctl") => hooks::ioctl as _,
        (_, b"read") => hooks::read as _,
        (_, b"write") => hooks::write as _,
        (_, b"mmap") => hooks::mmap as _,
        _ => return None,
    };
    Some(hook as usize)
}

/// Points `slot` at `f`. A slot in the object's RELRO region is read-only, so
/// its page is made writable just for the store and then made read-only again.
/// Slots outside RELRO (lazy-binding .got.plt) are already writable and are
/// left alone.
unsafe fn patch_slot(slot: *mut usize, f: usize, relro: &Range<usize>) {
    unsafe {
        if *slot == f {
            return;
        }
        if !relro.contains(&(slot as usize)) {
            *slot = f;
            return;
        }
        // RELRO bounds are page aligned, so the whole page is RELRO
        let page = dl::page_size();
        let addr = (slot as usize & !(page - 1)) as *mut c_void;
        if libc::mprotect(addr, page, libc::PROT_READ | libc::PROT_WRITE) != 0 {
            return;
        }
        *slot = f;
        // the loader leaves RELRO as PROT_READ; failing to restore it would
        // leave the GOT writable
        if libc::mprotect(addr, page, libc::PROT_READ) != 0 {
            libc::abort();
        }
    }
}

unsafe fn patch_relocs(
    base: usize,
    relro: &Range<usize>,
    rels: &[Rel],
    syms: *const Sym,
    strs: *const c_char,
    library: &Library,
) {
    for r in rels {
        let ty = r_type(r.r_info);
        if ty != R_ARM_JUMP_SLOT && ty != R_ARM_GLOB_DAT {
            continue;
        }
        let sym = unsafe { &*syms.add(r_sym(r.r_info) as usize) };
        let name = unsafe { CStr::from_ptr(strs.add(sym.st_name as usize)) }.to_bytes();
        let slot = (base + r.r_offset as usize) as *mut usize;
        if let Some(hook) = hook_for(library, name) {
            unsafe { patch_slot(slot, hook, relro) };
        }
    }
}

fn patch_object(info: PhdrInfo) {
    let Some(library) = Library::recognize(info.name().to_bytes()) else {
        return;
    };

    // d_ptr is already relocated by glibc, but an offset if smaller than the base
    let base = info.base();
    let addr = |p: u32| {
        let p = p as usize;
        if p < base { base + p } else { p }
    };
    let (mut jmprel, mut jmprelsz, mut rel, mut relsz) = (0, 0, 0, 0);
    let (mut syms, mut strs) = (0, 0);
    for d in info.dynamic() {
        match u64::from(d.d_tag) {
            DT_JMPREL => jmprel = addr(d.d_val),
            DT_PLTRELSZ => jmprelsz = d.d_val as usize,
            DT_REL => rel = addr(d.d_val),
            DT_RELSZ => relsz = d.d_val as usize,
            DT_SYMTAB => syms = addr(d.d_val),
            DT_STRTAB => strs = addr(d.d_val),
            _ => {}
        }
    }
    if syms == 0 || strs == 0 {
        return;
    }
    let (syms, strs) = (syms as *const Sym, strs as *const c_char);
    let relro = info.relro();
    for (table, size) in [(jmprel, jmprelsz), (rel, relsz)] {
        if table != 0 {
            let rels =
                unsafe { slice::from_raw_parts(table as *const Rel, size / size_of::<Rel>()) };
            unsafe { patch_relocs(base, &relro, rels, syms, strs, &library) };
        }
    }
}

fn install() {
    dl::iterate_phdrs(patch_object);
}

#[unsafe(no_mangle)]
pub extern "C" fn nvhook_install() {
    install();
}

#[ctor(unsafe)]
fn init() {
    logger::init();
    install();
}
