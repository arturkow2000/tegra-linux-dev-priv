// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hooks open() in the NVIDIA libnvrm and libnvrm_graphics only, by pointing
 * their GOT slots at ours, so nothing else in the process is affected. Opening
 * /dev/nvmap or /dev/nvhost-* logs to stderr and fails with ENOENT; any other
 * path goes to libc.
 *
 * Libraries loaded later are covered too: libnvos's dlopen() is hooked to
 * reinstall afterwards, and the EGL proxy calls nvhook_install() after loading
 * the NVIDIA libEGL (which pulls in libnvrm). No application involvement.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int hooked_open(const char *path, int flags, ...)
{
	mode_t mode = 0;

	if (path && (!strncmp(path, "/dev/nvmap", 10) ||
		     !strncmp(path, "/dev/nvhost-", 12))) {
		fprintf(stderr, "nvhook: open(\"%s\", 0x%x) -> ENOENT\n", path, flags);
		errno = ENOENT;
		return -1;
	}
	if (flags & (O_CREAT | O_TMPFILE)) {
		va_list ap;

		va_start(ap, flags);
		mode = va_arg(ap, mode_t);
		va_end(ap);
	}
	return open(path, flags, mode);
}

void nvhook_install(void);

/* a library the blobs load themselves may bring in libnvrm */
static void *hooked_dlopen(const char *path, int flags)
{
	void *h = dlopen(path, flags);

	nvhook_install();
	return h;
}

static void patch_slot(void **slot, void *fn)
{
	long page = sysconf(_SC_PAGESIZE);
	void *start = (void *)((uintptr_t)slot & ~(page - 1));

	/* the GOT is writable unless the library is linked with full RELRO */
	if (*slot == fn)
		return;
	mprotect(start, page, PROT_READ | PROT_WRITE);
	*slot = fn;
}

static void patch_relocs(ElfW(Addr) base, const ElfW(Rel) *rel, size_t size,
			 const ElfW(Sym) *syms, const char *strs, int is_nvos)
{
	size_t i;

	for (i = 0; i < size / sizeof(*rel); i++) {
		unsigned int type = ELF32_R_TYPE(rel[i].r_info);

		if (type != R_ARM_JUMP_SLOT && type != R_ARM_GLOB_DAT)
			continue;
		const char *sym = strs + syms[ELF32_R_SYM(rel[i].r_info)].st_name;
		void **slot = (void **)(base + rel[i].r_offset);

		if (!is_nvos && !strcmp(sym, "open"))
			patch_slot(slot, (void *)hooked_open);
		else if (is_nvos && !strcmp(sym, "dlopen"))
			patch_slot(slot, (void *)hooked_dlopen);
	}
}

/* d_ptr is already relocated by glibc, but a file offset if smaller than base */
static uintptr_t dyn_addr(ElfW(Addr) base, ElfW(Addr) ptr)
{
	return ptr < base ? base + ptr : ptr;
}

static int patch_object(struct dl_phdr_info *info, size_t size, void *data)
{
	const char *name = strrchr(info->dlpi_name, '/');
	const ElfW(Dyn) *dyn = NULL;
	const ElfW(Rel) *jmprel = NULL, *rel = NULL;
	size_t jmprelsz = 0, relsz = 0;
	const ElfW(Sym) *syms = NULL;
	const char *strs = NULL;
	int i, is_nvos;

	(void)size, (void)data;
	name = name ? name + 1 : info->dlpi_name;
	is_nvos = !strncmp(name, "libnvos.so", 10);
	if (!is_nvos && strncmp(name, "libnvrm.so", 10) &&
	    strncmp(name, "libnvrm_graphics.so", 19))
		return 0;

	for (i = 0; i < info->dlpi_phnum; i++)
		if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
			dyn = (void *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
	for (; dyn && dyn->d_tag != DT_NULL; dyn++) {
		switch (dyn->d_tag) {
		case DT_JMPREL: jmprel = (void *)dyn_addr(info->dlpi_addr, dyn->d_un.d_ptr); break;
		case DT_PLTRELSZ: jmprelsz = dyn->d_un.d_val; break;
		case DT_REL: rel = (void *)dyn_addr(info->dlpi_addr, dyn->d_un.d_ptr); break;
		case DT_RELSZ: relsz = dyn->d_un.d_val; break;
		case DT_SYMTAB: syms = (void *)dyn_addr(info->dlpi_addr, dyn->d_un.d_ptr); break;
		case DT_STRTAB: strs = (void *)dyn_addr(info->dlpi_addr, dyn->d_un.d_ptr); break;
		}
	}
	if (!syms || !strs)
		return 0;
	if (jmprel)
		patch_relocs(info->dlpi_addr, jmprel, jmprelsz, syms, strs, is_nvos);
	if (rel)
		patch_relocs(info->dlpi_addr, rel, relsz, syms, strs, is_nvos);
	return 0;
}

__attribute__((visibility("default"))) void nvhook_install(void)
{
	dl_iterate_phdr(patch_object, NULL);
}

__attribute__((constructor)) static void nvhook_init(void)
{
	nvhook_install();
}
