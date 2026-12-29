/**
 * Program images: builds an address space from an ELF file plus the initial
 * user stack laid out like Linux x86_64 (argc, argv, envp, auxv, strings), and
 * implements execve on top of it.
 */
#include <kernel/process/exec.h>
#include <kernel/cpu/ipi.h>
#include <kernel/process/oom.h>
#include <kernel/process/elf_loader.h>
#include <kernel/process/elf.h>
#include <kernel/process/fpu.h>
#include <kernel/process/vdso.h>
#include <kernel/process/rlimit.h>
#include <kernel/process/futex.h>
#include <kernel/cpu/vdso_abi.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/read_file.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/lib/string.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/msr.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/shm.h>
#include <kernel/memory/paging_process.h>
#include <kernel/lib/random.h>
#include <kernel/core/cmdline.h>

/* Linux auxiliary vector types */
#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_FLAGS 8
#define AT_ENTRY 9
#define AT_UID 11
#define AT_EUID 12
#define AT_GID 13
#define AT_EGID 14
#define AT_PLATFORM 15
#define AT_HWCAP 16
#define AT_CLKTCK 17
#define AT_SECURE 23
#define AT_RANDOM 25
#define AT_HWCAP2 26
#define AT_EXECFN 31
#define AT_SYSINFO_EHDR 33
#define AT_MINSIGSTKSZ 51

#define NAUX        21          /* pairs, including AT_NULL */

#define MINSIGSTKSZ 2048

static int new_address_space(mm_struct_t **out) {
    uintptr_t pd = paging_new_directory();
    mm_struct_t *mm;

    if (!pd) return -ENOMEM;
    mm = create_mm((void *)pd);
    if (!mm) { put_frame(pd); return -ENOMEM; }
    *out = mm;
    return 0;
}

static void free_mm(mm_struct_t *mm) {
    void *pd = mm->pgd_phys;

    destroy_mm(mm);                      /* releases the user pages and page tables */
    put_frame((uintptr_t)pd);
}

void exec_free_mm(mm_struct_t *mm) {
    oom_teardown_begin();
    free_mm(mm);
    oom_teardown_end();
}

void mm_get(mm_struct_t *mm) {
    __atomic_fetch_add(&mm->users, 1, __ATOMIC_ACQ_REL);
}

/* A reference for a user of the global list of mappings: never on an address space whose last user has already left
 * (it is being freed; taking it back would free it a second time when the new reference is dropped). */
bool mm_get_unless_zero(mm_struct_t *mm) {
    int n = __atomic_load_n(&mm->users, __ATOMIC_ACQUIRE);

    while (n)
        if (__atomic_compare_exchange_n(&mm->users, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    return false;
}

void mm_put(mm_struct_t *mm) {
    if (__atomic_fetch_sub(&mm->users, 1, __ATOMIC_ACQ_REL) == 1) {
        exec_free_mm(mm);
    }
}

void exec_release_mm(pcb_t *p) {
    mm_struct_t *mm = p->mm;

    if (!mm) return;
    oom_teardown_begin();                /* before p->mm goes: the OOM killer must not think the memory is back */
    uintptr_t flags = local_irq_save();  /* a switch in between would load the old directory again */
    p->mm = NULL;
    p->page_directory_phys = NULL;
    cpu_load_cr3(g_kernel_page_directory_phys);
    local_irq_restore(flags);
    mm_put(mm);                          /* the last user frees it, others keep running on it */
    oom_teardown_end();
}

/* ---- Address space layout randomisation -------------------------------------------------------------------------- */

#define PIE_BASE        0x0000555555554000ul
#define PIE_RANDOM_BITS 24                  /* pages: 64 GiB of placements */
#define MMAP_RANDOM_BITS 22                 /* pages: 16 GiB */
#define BRK_RANDOM_BITS 13                  /* pages: 32 MiB */
#define STACK_RANDOM_BITS 8                 /* pages: 1 MiB */

/* `bits` random bits, as a page count, or 0 when coal.aslr=0 is on the command line. coal.seed makes them repeatable. */
static uintptr_t aslr_pages(unsigned bits) {
    uint64_t r;
    char v[8];

    if (cmdline_get("coal.aslr", 0, v, sizeof v) && v[0] == '0') return 0;
    random_bytes(&r, sizeof(r));
    return (uintptr_t)(r & ((1ull << bits) - 1));
}

/* ---- Argument lists ---------------------------------------------------------------------------------------------- */

struct arg_piece {
    struct arg_piece *next;
    size_t used;
    char data[PAGE_SIZE - 2 * sizeof(size_t)];
};

char *exec_args_room(exec_args_t *a, size_t *room) {
    struct arg_piece *p = a->last;

    if (!p || p->used == sizeof p->data) {
        p = kmalloc(sizeof *p);
        if (!p) return NULL;
        p->next = NULL;
        p->used = 0;
        if (a->last) a->last->next = p;
        else a->first = p;
        a->last = p;
    }
    *room = sizeof p->data - p->used;
    return p->data + p->used;
}

void exec_args_advance(exec_args_t *a, size_t n) {
    a->last->used += n;
    a->bytes += n;
}

int exec_args_add(exec_args_t *a, const char *s, bool env) {
    size_t left = strlen(s) + 1;

    if (left > EXEC_ARG_STRLEN || exec_args_charge(a) + left + sizeof(uintptr_t) > EXEC_ARG_LIMIT) return -E2BIG;
    while (left) {
        size_t room;
        char *dst = exec_args_room(a, &room);

        if (!dst) return -ENOMEM;
        if (room > left) room = left;
        memcpy(dst, s, room);
        exec_args_advance(a, room);
        s += room;
        left -= room;
    }
    if (env) a->envc++;
    else a->argc++;
    return 0;
}

void exec_args_free(exec_args_t *a) {
    for (struct arg_piece *p = a->first, *next; p; p = next) {
        next = p->next;
        kfree(p);
    }
    exec_args_init(a);
}

/* A position in the packed strings. */
struct arg_cursor {
    const struct arg_piece *p;
    size_t off;
};

/* Up to n bytes at the cursor without crossing a piece; NULL at the end of the list. */
static const char *arg_span(struct arg_cursor *c, size_t *n) {
    while (c->p && c->off == c->p->used) { c->p = c->p->next; c->off = 0; }
    if (!c->p) return NULL;
    *n = c->p->used - c->off;
    return c->p->data + c->off;
}

/* Moves the cursor past one string and returns its size, NUL included (0 at the end of the list). */
static size_t arg_skip(struct arg_cursor *c) {
    size_t len = 0, n;
    const char *s;

    while ((s = arg_span(c, &n)) != NULL) {
        const char *nul = memchr(s, 0, n);

        if (nul) n = (size_t)(nul - s) + 1;
        c->off += n;
        len += n;
        if (nul) break;
    }
    return len;
}

/* What a "#!" line puts in front of the caller's list: the interpreter, its argument and the script, for each level of
 * nesting. `skip`: the first string of the caller's argv (the name the script was called by) is dropped. */
#define SHEBANG_DEPTH 4
struct arg_head {
    const char *s[1 + 2 * SHEBANG_DEPTH];
    unsigned n;
    bool skip;
};

/* ---- The initial stack ------------------------------------------------------------------------------------------- */

/* The stack image is written from its lowest address upwards, straight into the frames of the new address space. */
struct stack_out {
    mm_struct_t *mm;
    uintptr_t base;         /* user address of the first byte */
    size_t off;             /* bytes written */
    uint8_t *page;          /* the frame that holds `off`, through the direct map */
};

/* n more bytes: a copy of src, or zeros (the frames come zeroed) when src is NULL. */
static int out_bytes(struct stack_out *o, const void *src, size_t n) {
    while (n) {
        size_t in = o->off & (PAGE_SIZE - 1), take = PAGE_SIZE - in;

        if (!in) {
            uintptr_t phys = frame_alloc_user_zeroed();

            if (!phys) return -ENOMEM;
            if (paging_map_single_4k(o->mm->pgd_phys, o->base + o->off, phys, PTE_USER_DATA_FLAGS)) {
                put_frame(phys);
                return -ENOMEM;
            }
            o->page = phys_to_virt(phys);
        }
        if (take > n) take = n;
        if (src) {
            memcpy(o->page + in, src, take);
            src = (const char *)src + take;
        }
        o->off += take;
        n -= take;
    }
    return 0;
}

static int out_word(struct stack_out *o, uintptr_t v) {
    return out_bytes(o, &v, sizeof v);
}

/* The pointers to `count` strings that start at user address *at: one word each, then the NULL that ends the vector. */
static int out_pointers(struct stack_out *o, struct arg_cursor *c, size_t count, uintptr_t *at) {
    int ret = 0;

    for (size_t i = 0; i < count && !ret; i++) {
        ret = out_word(o, *at);
        *at += arg_skip(c);
    }
    return ret ? ret : out_word(o, 0);
}

/* The largest list plus the vector's fixed part, the program's name and the padding leave most of the stack to the program. */
_Static_assert(EXEC_ARG_LIMIT + 2 * PAGE_SIZE + VFS_PATH_MAX <= MM_STACK_MAX / 2, "the argument list must fit the stack");

/**
 * Builds the Linux x86_64 initial stack (low to high): argc, argv[], NULL,
 * envp[], NULL, auxv[], padding, AT_RANDOM/AT_PLATFORM data, the strings of
 * argv and envp, the program's name, and a zero word at the very top. The
 * layout is computed first (the sizes are known) and the image is then written
 * once, in address order, into newly mapped pages: no kernel copy of it exists.
 */
static int build_stack(mm_struct_t *mm, const char *path, const exec_args_t *args, const struct arg_head *head,
                       const elf_info_t *ei, uintptr_t *sp_out) {
    static const char platform[] = "x86_64";
    struct arg_cursor strings = { args->first, 0 }, c;
    size_t pathsz = strlen(path) + 1, skipped = head->skip ? arg_skip(&strings) : 0;
    size_t argc = head->n + args->argc - (skipped != 0), envc = args->envc, strsz = args->bytes - skipped;
    size_t vecsz, size, rnd_off, str_off, vo, n;
    uintptr_t at, execfn, plat, rnd;
    struct stack_out o = { .mm = mm };
    uint8_t seed[16];
    uint32_t hwcap;
    const char *s;
    int ret;

    for (unsigned i = 0; i < head->n; i++) strsz += strlen(head->s[i]) + 1;
    if (strsz + (argc + envc) * sizeof(uintptr_t) > EXEC_ARG_LIMIT) return -E2BIG;     /* a script's line counts as well */

    vecsz = (1 + argc + 1 + envc + 1 + 2 * NAUX) * sizeof(uintptr_t);
    size = PAGE_ALIGN_UP(vecsz + 32 + 16 + sizeof(platform) + strsz + pathsz + 8);
    o.base = mm->start_stack - size;
    str_off = size - 8 - pathsz - strsz;                  /* a zero word at the top, the name below it, then the strings */
    rnd_off = str_off - sizeof(platform) - 16;
    vo = ((rnd_off & ~(size_t)15) - vecsz) & ~(size_t)15; /* argc sits on a 16-byte boundary */
    rnd = o.base + rnd_off;
    plat = rnd + 16;
    execfn = o.base + str_off + strsz;

    ret = out_bytes(&o, NULL, vo);
    if (!ret) ret = out_word(&o, argc);
    at = o.base + str_off;
    for (unsigned i = 0; i < head->n && !ret; i++) {
        ret = out_word(&o, at);
        at += strlen(head->s[i]) + 1;
    }
    c = strings;
    if (!ret) ret = out_pointers(&o, &c, argc - head->n, &at);
    if (!ret) ret = out_pointers(&o, &c, envc, &at);
    if (ret) return ret;

    asm volatile("cpuid" : "=d"(hwcap) : "a"(1) : "ebx", "ecx");
    const uintptr_t aux[2 * NAUX] = {
        AT_PHDR, ei->phdr, AT_PHENT, ei->phent, AT_PHNUM, ei->phnum,
        AT_PAGESZ, PAGE_SIZE, AT_BASE, ei->interp_base, AT_FLAGS, 0, AT_ENTRY, ei->entry,
        AT_UID, 0, AT_EUID, 0, AT_GID, 0, AT_EGID, 0,
        AT_HWCAP, hwcap, AT_HWCAP2, 0, AT_CLKTCK, 100, AT_SECURE, 0,
        AT_RANDOM, rnd, AT_PLATFORM, plat, AT_EXECFN, execfn,
        AT_SYSINFO_EHDR, VDSO_BASE, AT_MINSIGSTKSZ, MINSIGSTKSZ, AT_NULL, 0,
    };
    ret = out_bytes(&o, aux, sizeof aux);

    random_bytes(seed, sizeof seed);
    if (!ret) ret = out_bytes(&o, NULL, rnd_off - o.off);
    if (!ret) ret = out_bytes(&o, seed, sizeof seed);
    if (!ret) ret = out_bytes(&o, platform, sizeof(platform));
    for (unsigned i = 0; i < head->n && !ret; i++) ret = out_bytes(&o, head->s[i], strlen(head->s[i]) + 1);
    while (!ret && (s = arg_span(&strings, &n)) != NULL) {
        ret = out_bytes(&o, s, n);
        strings.off += n;
    }
    if (!ret) ret = out_bytes(&o, path, pathsz);
    if (!ret) ret = out_bytes(&o, NULL, size - o.off);
    *sp_out = o.base + vo;
    return ret;
}

#define EXEC_HEAD     (8u * 1024)       /* what is read up front: the ELF and program headers, the interpreter name, a script's first line */
#define EXEC_HEAD_MAX (1024u * 1024)    /* ... or what they need when the program headers lie further in */

/* Reads the head of an executable. A file the page cache can serve stays open in *backing (the segments are mapped from it);
 * any other is read whole. */
static void *exec_read(const char *path, size_t *have, size_t *total, file_t **backing) {
    void *buf = read_file_head(path, EXEC_HEAD, have, total, backing);
    char v[4];

    if (!buf) return NULL;
    if (*have >= sizeof(Elf64_Ehdr) && *have < *total) {                    /* the headers (and PT_INTERP) must be inside what was read */
        const Elf64_Ehdr *eh = buf;
        uint64_t need = 0;

        if (eh->e_ident[EI_MAG0] == ELFMAG0 && eh->e_phentsize == sizeof(Elf64_Phdr) && eh->e_phoff <= EXEC_HEAD_MAX) {
            need = eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr);
            if (need <= *have) {
                const Elf64_Phdr *ph = (const Elf64_Phdr *)((const char *)buf + eh->e_phoff);

                for (unsigned i = 0; i < eh->e_phnum; i++)
                    if (ph[i].p_type == PT_INTERP && ph[i].p_offset + ph[i].p_filesz > need) need = ph[i].p_offset + ph[i].p_filesz;
            }
        }
        if (need > *have && need <= EXEC_HEAD_MAX) {
            file_t *f = *backing;
            size_t n = 0;

            kfree(buf);
            buf = kmalloc(need);
            if (!buf) { vfs_close(f); *backing = NULL; return NULL; }
            while (n < need) {
                ssize_t r = vfs_pread(f, (char *)buf + n, need - n, (off_t)n);
                if (r <= 0) break;
                n += (size_t)r;
            }
            if (n != need) { kfree(buf); vfs_close(f); *backing = NULL; return NULL; }
            *have = n;
        }
    }
    if (!cmdline_get("coal.execcopy", 0, v, sizeof v) && (*backing)->vnode && (*backing)->vnode->inode && (*backing)->path.dentry) return buf;
    vfs_close(*backing);
    *backing = NULL;
    kfree(buf);
    buf = read_file(path, total);
    *have = *total;
    return buf;
}

/* Maps the program and, when it names one, its interpreter (the dynamic loader). `*entry` is where the new image starts
 * running: the interpreter's entry, or the program's. The interpreter goes to the start of the mmap window, as the
 * loader maps the libraries after itself. */
static int load_program(mm_struct_t *mm, const char *path, const void *file, size_t have, size_t fsize, file_t *backing,
                        elf_info_t *ei, uintptr_t *entry) {
    uintptr_t pie = PIE_BASE + (aslr_pages(PIE_RANDOM_BITS) << 12);
    int ret = elf_load(mm, file, have, fsize, backing, pie, MM_MMAP_BASE, true, mm_intern_name(path), ei);

    if (ret) return ret;
    mm->mmap_base = MM_MMAP_BASE + (aslr_pages(MMAP_RANDOM_BITS) << 12);
    *entry = ei->entry;
    if (!ei->interp[0]) return 0;

    size_t ihave = 0, isize = 0;
    file_t *ibacking = NULL;
    void *ifile = exec_read(ei->interp, &ihave, &isize, &ibacking);
    elf_info_t ii;

    if (!ifile) return -ENOENT;
    ret = elf_load(mm, ifile, ihave, isize, ibacking, mm->mmap_base, MM_MMAP_LIMIT, false, mm_intern_name(ei->interp), &ii);
    kfree(ifile);
    if (ibacking) vfs_close(ibacking);
    if (ret) return ret;
    ei->interp_base = ii.bias;
    *entry = ii.entry;
    return 0;
}

#define SHEBANG_MAX   255       /* longest "#!" line, like Linux BINPRM_BUF_SIZE - 1 */

static int build_image(const char *path, const exec_args_t *args, const struct arg_head *head, exec_image_t *img, int depth);

/* "#!interp [arg]": runs interp with the optional single argument, the script path and the old arguments. */
static int exec_script(const char *path, const void *file, size_t fsize, const exec_args_t *args,
                       const struct arg_head *head, exec_image_t *img, int depth) {
    char line[SHEBANG_MAX + 1], *interp, *arg = NULL, *end;
    struct arg_head h = { .skip = head->skip };
    size_t n = fsize < SHEBANG_MAX ? fsize : SHEBANG_MAX;

    if (depth >= SHEBANG_DEPTH) return -ELOOP;
    memcpy(line, file, n);
    line[n] = 0;
    for (end = line; *end && *end != '\n'; end++) { }
    if (!*end && fsize > SHEBANG_MAX) return -ENOEXEC;       /* line too long */
    while (end > line && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
    *end = 0;
    for (interp = line + 2; *interp == ' ' || *interp == '\t'; interp++) { }
    if (!*interp) return -ENOEXEC;
    for (char *c = interp; *c; c++) {
        if (*c != ' ' && *c != '\t') continue;
        *c++ = 0;
        while (*c == ' ' || *c == '\t') c++;
        if (*c) arg = c;                                    /* the rest of the line is one argument */
        break;
    }
    h.s[h.n++] = interp;
    if (arg) h.s[h.n++] = arg;
    h.s[h.n++] = path;
    /* The old argv[0] goes: it is the first string in front, or else the first of the caller's list. */
    for (unsigned i = 1; i < head->n; i++) h.s[h.n++] = head->s[i];
    if (!head->n && args->argc) h.skip = true;
    return build_image(interp, args, &h, img, depth + 1);
}

/* The absolute, symlink-free name of path in out; the path as given if it cannot be resolved. */
static void absolute_path(const char *path, char *out, size_t size) {
    struct nameidata nd;

    strncpy(out, path, size - 1);
    out[size - 1] = 0;
    if (vfs_walk(NULL, path, LOOKUP_FOLLOW, &nd) == 0) {
        if (d_path(&nd.path, out, size) < 0) {
            strncpy(out, path, size - 1);
            out[size - 1] = 0;
        }
        path_put(&nd.path);
    }
}

static int build_image(const char *path, const exec_args_t *args, const struct arg_head *head, exec_image_t *img, int depth) {
    mm_struct_t *mm = NULL;
    elf_info_t ei;
    uintptr_t entry;
    size_t fsize = 0, have = 0;
    file_t *backing = NULL;
    void *file = exec_read(path, &have, &fsize, &backing);
    int ret;

    if (!file) return -ENOENT;
    if (have >= 2 && ((char *)file)[0] == '#' && ((char *)file)[1] == '!') {
        ret = exec_script(path, file, have, args, head, img, depth);
        kfree(file);
        if (backing) vfs_close(backing);
        return ret;
    }
    ret = new_address_space(&mm);
    if (ret) goto out;
    absolute_path(path, img->exe, sizeof img->exe);
    ret = load_program(mm, img->exe, file, have, fsize, backing, &ei, &entry);
    if (ret) goto fail;

    mm->start_brk = mm->end_brk = ei.brk + (aslr_pages(BRK_RANDOM_BITS) << 12);
    mm->start_stack = USER_STACK_TOP - (aslr_pages(STACK_RANDOM_BITS) << 12);      /* the pages above it stay unmapped */
    if (!insert_vma(mm, mm->start_stack - MM_STACK_MAX, mm->start_stack,
                    VM_READ | VM_WRITE | VM_USER | VM_GROWS_DOWN | VM_ANONYMOUS)) {
        ret = -ENOMEM;
        goto fail;
    }
    ret = build_stack(mm, path, args, head, &ei, &img->sp);
    if (!ret) ret = vdso_map(mm);
    if (!ret) {                                         /* the new image counts against RLIMIT_AS like any mapping */
        pcb_t *cur = get_current_process();                 /* none while init is being spawned */
        uint64_t limit = cur && cur->tg ? cur->tg->rlim[RL_AS].cur : RLIM_INFINITY;

        if (limit != RLIM_INFINITY && mm_total_vm(mm) > limit) ret = -ENOMEM;
    }
    if (ret) goto fail;
    img->mm = mm;
    img->entry = entry;
    goto out;
fail:
    exec_free_mm(mm);
out:
    kfree(file);
    if (backing) vfs_close(backing);
    return ret;
}

int exec_build_image(const char *path, const exec_args_t *args, exec_image_t *img) {
    struct arg_head none = {0};

    return build_image(path, args, &none, img, 0);
}

void exec_set_name(pcb_t *p, const char *path, const exec_args_t *args) {
    struct arg_cursor c = { args->first, 0 };
    char *cmdline = p->tg->cmdline;
    const char *base = path, *s;
    size_t have = 0, n = 0, room;

    for (const char *ch = path; *ch; ch++) if (*ch == '/') base = ch + 1;
    strncpy(p->name, base, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = 0;
    while (have < sizeof(p->tg->cmdline) && (s = arg_span(&c, &room)) != NULL) {       /* the start of the packed strings ... */
        if (room > sizeof(p->tg->cmdline) - have) room = sizeof(p->tg->cmdline) - have;
        memcpy(cmdline + have, s, room);
        c.off += room;
        have += room;
    }
    for (size_t i = 0; i < args->argc; i++) {                                            /* ... up to the last whole argument */
        const char *nul = memchr(cmdline + n, 0, have - n);

        if (!nul) break;
        n = (size_t)(nul - cmdline) + 1;
    }
    p->tg->cmdline_len = n;
}

int process_execve(const char *path, const exec_args_t *args, isr_frame_t *regs) {
    pcb_t *p = get_current_process();
    exec_image_t img;
    mm_struct_t *old;
    uintptr_t flags;
    int ret;

    if (!p) return -ESRCH;
    ret = exec_build_image(path, args, &img);
    if (ret) return ret;
    ret = process_de_thread(p);             /* from here on the old image is gone for good */
    if (ret) { exec_free_mm(img.mm); return ret; }

    flags = local_irq_save();
    old = p->mm;
    p->mm = img.mm;
    p->page_directory_phys = img.mm->pgd_phys;
    cpu_load_cr3((uint64_t)img.mm->pgd_phys);
    local_irq_restore(flags);

    futex_exit_mm(p, old);
    if (old) mm_put(old);                   /* a vfork parent keeps it */
    shm_reap();
    mc_close_unlinked();                    /* the old image was the last user of a deleted file */
    process_vfork_release(p);
    fpu_exec_reset(p);
    exec_set_name(p, path, args);
    memcpy(p->tg->exe, img.exe, sizeof(p->tg->exe));
    flags = local_irq_save();               /* no task switch between the process and the CPU copies (see sc_arch_prctl) */
    p->fs_base = p->gs_base = 0;
    cpu_set_user_bases(0, 0);
    local_irq_restore(flags);
    process_init_user_frame(regs, img.entry, img.sp);
    return 0;
}
