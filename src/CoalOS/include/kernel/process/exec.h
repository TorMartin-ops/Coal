/**
 * @file exec.h
 * @brief Program image construction shared by create_user_process and execve
 *        (internal to kernel/process)
 */
#ifndef PROCESS_EXEC_H
#define PROCESS_EXEC_H

#include <kernel/process/process.h>
#include <kernel/memory/mm.h>

typedef struct {
    mm_struct_t *mm;     /* new address space, fully populated */
    uintptr_t entry;
    uintptr_t sp;        /* initial user stack pointer (points at argc) */
    char exe[256];       /* absolute path of the program, for /proc/<pid>/exe */
} exec_image_t;

/*
 * The argument list of a program that is about to start: the strings of argv, then those of envp, each with its NUL,
 * packed back to back into page-sized pieces. Nothing here needs a block larger than a page, however long the list is,
 * and the pointer vectors exist only on the new stack. A list is charged like Linux charges it: the bytes of the
 * strings plus one pointer for each, at most EXEC_ARG_LIMIT.
 */
#define EXEC_ARG_LIMIT  (MM_STACK_MAX / 4)      /* 2 MiB: a quarter of the stack, where the list ends up */
#define EXEC_ARG_STRLEN (32ul * PAGE_SIZE)      /* longest single string, NUL included (Linux MAX_ARG_STRLEN) */

struct arg_piece;
typedef struct exec_args {
    struct arg_piece *first, *last;
    size_t argc, envc;      /* strings of argv and of envp */
    size_t bytes;           /* of all strings, NULs included */
} exec_args_t;

static inline void exec_args_init(exec_args_t *a) { *a = (exec_args_t){0}; }
static inline size_t exec_args_charge(const exec_args_t *a) { return a->bytes + (a->argc + a->envc) * sizeof(uintptr_t); }

/** Where the next bytes of the list go and how many fit there (never 0); NULL when memory is short. */
char *exec_args_room(exec_args_t *a, size_t *room);
/** n bytes were written at exec_args_room(). The caller counts the string in argc or envc when its NUL is in. */
void exec_args_advance(exec_args_t *a, size_t n);
/** Appends a kernel string to argv, or to envp (after the last argv string). 0, -E2BIG or -ENOMEM. */
int exec_args_add(exec_args_t *a, const char *s, bool env);
void exec_args_free(exec_args_t *a);

/** Reads path, builds an address space with the segments, heap, and Linux x86_64 stack. */
int exec_build_image(const char *path, const exec_args_t *args, exec_image_t *img);

/** Frees every user page, the VMAs and the page directory of mm. mm must not be active. */
void exec_free_mm(mm_struct_t *mm);

/** Releases p's address space; switches to the kernel page directory first. */
void exec_release_mm(pcb_t *p);

/** Records the process name (basename of path) and the start of argv for /proc. */
void exec_set_name(pcb_t *p, const char *path, const exec_args_t *args);

/* process.c helpers */
void process_set_entry_frame(pcb_t *p);
void process_init_user_frame(isr_frame_t *f, uintptr_t entry, uintptr_t sp);

#endif
