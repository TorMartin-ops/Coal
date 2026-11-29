/* Counting checks for the guest test programs; the same sources run on a Linux host. */
#ifndef GUEST_CHECK_H
#define GUEST_CHECK_H
#include <stdio.h>

static int g_checks, g_failed;

#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
/* Runs one test group; the name goes out first so that a hang shows where. */
#define RUN(f) do { printf("  %s\n", #f); fflush(stdout); f(); } while (0)
#define RUN_ARG(f, a) do { printf("  %s\n", #f); fflush(stdout); f(a); } while (0)
#define REPORT(name) do { printf("%s: %d checks, %d failed\n", name, g_checks, g_failed); fflush(stdout); return g_failed != 0; } while (0)

#endif
