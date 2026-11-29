/* A shared object for dyn_basic: a function, a global with a relocation, a thread-local counter and a constructor. */
#include <stdint.h>

int plugin_ctor_ran;
static void __attribute__((constructor)) init(void) { plugin_ctor_ran = 42; }

static int base_value = 1000;
int *plugin_value_ptr = &base_value;                    /* needs a relative relocation */
__thread int plugin_tls = 7;                            /* initial TLS image in the shared object */
__thread char plugin_tls_zero[300];                     /* and .tbss */

int plugin_add(int a, int b) { return a + b + *plugin_value_ptr; }
int plugin_bump(void) { return ++plugin_tls; }
int plugin_tls_zero_ok(void) { for (int i = 0; i < 300; i++) if (plugin_tls_zero[i]) return 0; plugin_tls_zero[299] = 1; return 1; }
