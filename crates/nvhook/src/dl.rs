use core::{
    ffi::{CStr, c_int, c_void},
    mem::size_of,
    ops::Range,
    slice,
};

use goblin::{
    elf::{
        dynamic::DT_NULL,
        program_header::{PT_DYNAMIC, PT_GNU_RELRO},
    },
    elf32::{dynamic::Dyn, program_header::ProgramHeader},
};

/// One loaded object, as reported by [`libc::dl_iterate_phdr`].
#[repr(transparent)]
pub struct PhdrInfo<'a>(&'a libc::dl_phdr_info);

impl PhdrInfo<'_> {
    /// Load bias: what to add to a program header's `p_vaddr`.
    pub fn base(&self) -> usize {
        self.0.dlpi_addr as usize
    }

    /// Object name; empty for the main program.
    pub fn name(&self) -> &CStr {
        if self.0.dlpi_name.is_null() {
            return c"";
        }
        unsafe { CStr::from_ptr(self.0.dlpi_name) }
    }

    pub fn phdrs(&self) -> &[ProgramHeader] {
        if self.0.dlpi_phdr.is_null() {
            return &[];
        }
        // layout equality is asserted above
        unsafe {
            slice::from_raw_parts(
                self.0.dlpi_phdr.cast::<ProgramHeader>(),
                self.0.dlpi_phnum as usize,
            )
        }
    }

    /// The dynamic section up to, not including, `DT_NULL`; empty if the
    /// object has none. Pointer values (`d_val`) may or may not have been
    /// relocated by the loader.
    pub fn dynamic(&self) -> &[Dyn] {
        let Some(ph) = self.phdrs().iter().find(|p| p.p_type == PT_DYNAMIC) else {
            return &[];
        };
        let all = unsafe {
            slice::from_raw_parts(
                (self.base() + ph.p_vaddr as usize) as *const Dyn,
                ph.p_memsz as usize / size_of::<Dyn>(),
            )
        };
        let end = all
            .iter()
            .position(|d| u64::from(d.d_tag) == DT_NULL)
            .unwrap_or(all.len());
        &all[..end]
    }

    /// The page range the loader made read-only after relocation
    /// (`PT_GNU_RELRO`), empty if there is none. Like glibc, the start is
    /// rounded down and the end is rounded down.
    pub fn relro(&self) -> Range<usize> {
        let Some(ph) = self.phdrs().iter().find(|p| p.p_type == PT_GNU_RELRO) else {
            return 0..0;
        };
        let mask = !(page_size() - 1);
        let start = self.base() + ph.p_vaddr as usize;
        (start & mask)..((start + ph.p_memsz as usize) & mask)
    }
}

pub fn page_size() -> usize {
    unsafe { libc::sysconf(libc::_SC_PAGESIZE) as usize }
}

pub fn iterate_phdrs<F: FnMut(PhdrInfo)>(mut f: F) {
    unsafe extern "C" fn callback<F: FnMut(PhdrInfo)>(
        info: *mut libc::dl_phdr_info,
        _size: usize,
        data: *mut c_void,
    ) -> c_int {
        let f = unsafe { &mut *data.cast::<F>() };
        f(PhdrInfo(unsafe { &*info }));
        0
    }

    unsafe { libc::dl_iterate_phdr(Some(callback::<F>), (&raw mut f).cast()) };
}
