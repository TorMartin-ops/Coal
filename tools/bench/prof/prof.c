/* QEMU TCG plugin: instructions executed per translation block, dumped at exit (out=PATH). */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qemu-plugin.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
struct blk { uint64_t pc; uint64_t n; uint32_t insns; struct blk *next; };
static struct blk *all;
static const char *out = "prof.out";
static void tb_exec(unsigned int vcpu, void *u) { ((struct blk *)u)->n++; }
static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb) {
    struct blk *b = calloc(1, sizeof *b);
    b->pc = qemu_plugin_tb_vaddr(tb); b->insns = qemu_plugin_tb_n_insns(tb); b->next = all; all = b;
    qemu_plugin_register_vcpu_tb_exec_cb(tb, tb_exec, QEMU_PLUGIN_CB_NO_REGS, b);
}
static void at_exit(qemu_plugin_id_t id, void *p) {
    FILE *f = fopen(out, "w");
    for (struct blk *b = all; b; b = b->next) if (b->n) fprintf(f, "%" PRIx64 " %" PRIu64 " %u\n", b->pc, b->n, b->insns);
    fclose(f);
}
QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
    for (int i = 0; i < argc; i++) if (!strncmp(argv[i], "out=", 4)) out = strdup(argv[i] + 4);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
