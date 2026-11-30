/**
 * @file elf_loader.h
 * @brief Strict ELF64 (x86-64) loader: ET_EXEC, ET_DYN (PIE, static-PIE, the dynamic loader) and the PT_INTERP path of a program
 */
#ifndef ELF_LOADER_H
#define ELF_LOADER_H

#include <kernel/core/types.h>
#include <kernel/memory/mm.h>

struct file;

typedef struct {
    uintptr_t entry;
    uintptr_t brk;      /* first page above the highest segment */
    uintptr_t phdr;     /* user address of the program headers (AT_PHDR), 0 if unknown */
    uintptr_t phent;
    uintptr_t phnum;
    uintptr_t bias;     /* load address of an ET_DYN image minus its first vaddr, 0 for ET_EXEC */
    uintptr_t interp_base;  /* where the interpreter was loaded (AT_BASE), 0 without one */
    char interp[256];   /* PT_INTERP path, empty for a program that needs none */
} elf_info_t;

/**
 * Validates the image whose first `have` bytes (headers) are in file; `size` is the whole file. With `backing` (the open
 * file) the segments are mapped from the page cache, private; without it have == size and they are copied. Validates
 * the image in file[0..size) and maps its PT_LOAD segments into mm
 * (frames, page tables and VMAs). An ET_DYN image is placed at `bias` (the caller picks it, randomised or not); nothing
 * outside [USER_SPACE_MIN, limit) is ever mapped. With allow_interp a PT_INTERP path is returned in info->interp, otherwise
 * it makes the file invalid (the interpreter itself cannot have one). `name` (interned, may be NULL) is what
 * /proc/self/maps shows for the segments.
 * On failure the partly built mm is left for the caller to destroy.
 * @return 0, -ENOEXEC for a malformed or unsupported file, -ENOMEM
 */
int elf_load(mm_struct_t *mm, const void *file, size_t have, size_t size, struct file *backing, uintptr_t bias, uintptr_t limit, bool allow_interp, const char *name, elf_info_t *info);

#endif
