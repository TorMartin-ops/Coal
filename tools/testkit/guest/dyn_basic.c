/* A dynamically linked program: auxv from the kernel, the interpreter's mappings, relocations, TLS (in the program and in a
 * shared object that dlopen loads), threads using that TLS, dlsym/dlclose, and a fork+exec of itself through the loader. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

static const char *self_path;
static __thread int tls_main = 5;
static __thread char tls_bss[100];
int exported_global = 11;
int exported_function(void) { return exported_global * 2; }

static void auxv_checks(void) {
    unsigned long base = getauxval(AT_BASE), phdr = getauxval(AT_PHDR), entry = getauxval(AT_ENTRY);
    const char *execfn = (const char *)getauxval(AT_EXECFN);

    CHECK(base != 0 && (base & 4095) == 0);                 /* the interpreter was mapped by the kernel */
    CHECK(phdr != 0 && entry != 0);
    CHECK(getauxval(AT_PHNUM) > 0 && getauxval(AT_PHENT) == sizeof(Elf64_Phdr));
    CHECK(getauxval(AT_PAGESZ) == 4096);
    CHECK(execfn && strstr(execfn, "dyn_basic"));
    CHECK(getauxval(AT_RANDOM) != 0);
    CHECK(getauxval(AT_SYSINFO_EHDR) != 0);                 /* the vDSO is still there */
    CHECK(getauxval(AT_SECURE) == 0);
    const Elf64_Phdr *ph = (const Elf64_Phdr *)phdr;        /* the program headers are readable where AT_PHDR says */
    int loads = 0, interp = 0;
    for (unsigned i = 0; i < getauxval(AT_PHNUM); i++) { loads += ph[i].p_type == PT_LOAD; interp += ph[i].p_type == PT_INTERP; }
    CHECK(loads >= 2 && interp == 1);
}

static void maps_checks(void) {
    char buf[8192];
    int fd = open("/proc/self/maps", O_RDONLY);
    CHECK(fd >= 0);
    long n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
    CHECK(n > 0);
    buf[n > 0 ? n : 0] = 0;
    CHECK(strstr(buf, "ld-") != NULL || strstr(buf, "libc") != NULL);   /* the interpreter or the libc it loaded */
    CHECK(strstr(buf, "[stack]") != NULL);
    CHECK(strstr(buf, "dyn_basic") != NULL);
    char exe[256];
    long k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    CHECK(k > 0);
    if (k > 0) { exe[k] = 0; CHECK(strstr(exe, "dyn_basic") != NULL); }
    if (fd >= 0) close(fd);
}

static void reloc_checks(void) {
    CHECK(exported_function() == 22);
    void *self = dlopen(NULL, RTLD_NOW);
    CHECK(self != NULL);
    int (*f)(void) = self ? (int (*)(void))dlsym(self, "exported_function") : NULL;
    CHECK(f && f() == 22);
    CHECK(self && dlsym(self, "no_such_symbol") == NULL);
    qsort(&exported_global, 1, sizeof(int), (int (*)(const void *, const void *))strcmp);   /* a call through the PLT into libc */
}

static void *tls_thread(void *arg) {
    int (*bump)(void) = arg;

    tls_main += 10;
    tls_bss[99] = 1;
    return (void *)(long)(tls_main * 1000 + bump());
}

static void tls_checks(void) {
    char path[300];
    char dir[256];
    strncpy(dir, self_path, sizeof dir - 1);
    dir[sizeof dir - 1] = 0;
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0; else strcpy(dir, ".");
    snprintf(path, sizeof path, "%s/dyn_plugin.so", dir);
    CHECK(tls_main == 5 && tls_bss[99] == 0);
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    CHECK(h != NULL);
    if (!h) { printf("dlopen: %s\n", dlerror()); return; }
    int (*add)(int, int) = dlsym(h, "plugin_add");
    int (*bump)(void) = dlsym(h, "plugin_bump");
    int (*zero)(void) = dlsym(h, "plugin_tls_zero_ok");
    int *ctor = dlsym(h, "plugin_ctor_ran");
    CHECK(add && bump && zero && ctor);
    CHECK(*ctor == 42);                                     /* the constructor ran */
    CHECK(add(1, 2) == 1003);                               /* relocated pointer to a static */
    CHECK(bump() == 8 && bump() == 9);                      /* .tdata of the shared object */
    CHECK(zero());
    pthread_t t[3];
    for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, tls_thread, bump);
    for (int i = 0; i < 3; i++) {
        void *r;
        pthread_join(t[i], &r);
        CHECK((long)r == 15 * 1000 + 8);                    /* each thread has its own copies, from the initial image */
    }
    CHECK(tls_main == 5);                                   /* untouched by the threads */
    CHECK(bump() == 10);
    CHECK(dlsym(h, "missing_symbol") == NULL);
    CHECK(dlclose(h) == 0);
    CHECK(dlopen("/dyn/does_not_exist.so", RTLD_NOW) == NULL);
}

static void exec_checks(void) {
    pid_t c = fork();
    if (c == 0) {
        execl(self_path, self_path, "--child", (char *)NULL);          /* another run through the loader */
        _exit(127);
    }
    int st = 0;
    waitpid(c, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void mmap_file_checks(void) {                                    /* what a loader does with a library file */
    int fd = open(self_path, O_RDONLY);
    CHECK(fd >= 0);
    void *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(p != MAP_FAILED && memcmp(p, "\177ELF", 4) == 0);
    void *w = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(w != MAP_FAILED);
    if (w != MAP_FAILED) { ((char *)w)[0] = 'X'; CHECK(((char *)p)[0] == 0x7f); munmap(w, 8192); }
    munmap(p, 4096);
    close(fd);
}

int main(int argc, char **argv) {
    self_path = argv[0];
    if (argc > 1 && !strcmp(argv[1], "--child")) { printf("child ok\n"); return getauxval(AT_BASE) ? 0 : 1; }
    RUN(auxv_checks);
    RUN(maps_checks);
    RUN(reloc_checks);
    RUN(tls_checks);
    RUN(exec_checks);
    RUN(mmap_file_checks);
    REPORT("dyn_basic");
}
