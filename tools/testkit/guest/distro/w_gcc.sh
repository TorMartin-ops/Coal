# Workload (d): a multi-file C project built by make -j2 with gcc, then run. Object code is compared by hash with the host's.
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
exec 2>&1 </dev/null
echo "@@BEGIN"
mkdir -p proj/src && cd proj

cat > src/util.h <<'EOF'
#ifndef UTIL_H
#define UTIL_H
#include <stddef.h>
#include <stdint.h>
uint32_t hash32(const void *p, size_t n);
size_t sieve(unsigned *out, unsigned limit);
void sort_u32(uint32_t *a, size_t n);
struct matrix { int n; long v[16][16]; };
void mat_mul(const struct matrix *a, const struct matrix *b, struct matrix *c);
void mat_pow(const struct matrix *a, unsigned e, struct matrix *r);
#endif
EOF
cat > src/util.c <<'EOF'
#include <stdlib.h>
#include <string.h>
#include "util.h"
uint32_t hash32(const void *p, size_t n) {
    const unsigned char *s = p;
    uint32_t h = 2166136261u;
    while (n--) { h ^= *s++; h *= 16777619u; }
    return h;
}
size_t sieve(unsigned *out, unsigned limit) {
    char *comp = calloc(limit + 1, 1);
    size_t n = 0;
    for (unsigned i = 2; i <= limit; i++) {
        if (comp[i]) continue;
        out[n++] = i;
        for (unsigned long j = (unsigned long)i * i; j <= limit; j += i) comp[j] = 1;
    }
    free(comp);
    return n;
}
static int cmp(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
void sort_u32(uint32_t *a, size_t n) { qsort(a, n, sizeof *a, cmp); }
EOF
cat > src/matrix.c <<'EOF'
#include <string.h>
#include "util.h"
void mat_mul(const struct matrix *a, const struct matrix *b, struct matrix *c) {
    struct matrix t;
    memset(&t, 0, sizeof t);
    t.n = a->n;
    for (int i = 0; i < a->n; i++)
        for (int j = 0; j < a->n; j++) {
            long s = 0;
            for (int k = 0; k < a->n; k++) s = (s + a->v[i][k] * b->v[k][j]) % 1000000007L;
            t.v[i][j] = s;
        }
    *c = t;
}
void mat_pow(const struct matrix *a, unsigned e, struct matrix *r) {
    struct matrix base = *a, acc;
    memset(&acc, 0, sizeof acc);
    acc.n = a->n;
    for (int i = 0; i < a->n; i++) acc.v[i][i] = 1;
    while (e) {
        if (e & 1) mat_mul(&acc, &base, &acc);
        mat_mul(&base, &base, &base);
        e >>= 1;
    }
    *r = acc;
}
EOF
cat > src/main.c <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "util.h"
int main(int argc, char **argv) {
    static unsigned primes[10000];
    size_t np = sieve(primes, 100000);
    printf("primes below 100000: %zu, last %u\n", np, primes[np - 1]);
    uint32_t r[5000], x = 12345;
    for (int i = 0; i < 5000; i++) { x = x * 1103515245u + 12345u; r[i] = x >> 8; }
    sort_u32(r, 5000);
    int ok = 1;
    for (int i = 1; i < 5000; i++) ok &= r[i - 1] <= r[i];
    printf("sorted %d, hash %08x, min %u max %u\n", ok, hash32(r, sizeof r), r[0], r[4999]);
    struct matrix f = { .n = 2 }, p;
    f.v[0][0] = f.v[0][1] = f.v[1][0] = 1;
    mat_pow(&f, 90, &p);
    printf("fib(90) mod 1e9+7 = %ld\n", p.v[0][1]);
    char buf[64];
    snprintf(buf, sizeof buf, "%s-%d", argc > 1 ? argv[1] : "none", argc);
    printf("%s %zu\n", buf, strlen(buf));
    return 0;
}
EOF
cat > Makefile <<'EOF'
CC = gcc
CFLAGS = -O2 -Wall -Wextra -g0 -fno-ident
OBJS = src/main.o src/util.o src/matrix.o
app: $(OBJS)
	$(CC) -o $@ $(OBJS)
src/%.o: src/%.c src/util.h
	$(CC) $(CFLAGS) -c -o $@ $<
clean:
	rm -f app $(OBJS)
.PHONY: clean
EOF
make -j2 2>&1 | sort | sed 's/^/make: /'
./app one two
sha256sum src/*.o | cut -d' ' -f1 | sed 's/^\(........\).*/\1/'
sha256sum app | cut -c1-16
size app | tail -1 | awk '{print $1 > 0 ? "text-ok" : "no-text"}'
make 2>&1
touch src/util.h && make -j2 2>&1 | grep -c 'gcc -O2'
echo '#include <stdio.h>
int main(void){ printf("%d\n", __GNUC__); return 0; }' > v.c && gcc -o v v.c && ./v
gcc -S -O2 -o - src/util.c | grep -c '^hash32:'
gcc -E src/util.h | grep -c typedef
echo "@@END 1"
