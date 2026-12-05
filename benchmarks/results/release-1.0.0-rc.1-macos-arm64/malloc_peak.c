// Peak live heap bytes, allocation count and allocations of 64 KiB or more, via dyld interposition (macOS).
// cc -O2 -dynamiclib -o malloc_peak.dylib malloc_peak.c; DYLD_INSERT_LIBRARIES=$PWD/malloc_peak.dylib <probe> latency
#include <malloc/malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static size_t live, peak, count, big[64]; static int nbig;
static void note(void* p) { if (!p) return; size_t s = malloc_size(p); live += s; count++; if (live > peak) peak = live;
    if (s >= 65536 && nbig < 64) big[nbig++] = s; }
static void* my_malloc(size_t n) { void* p = malloc(n); note(p); return p; }
static void* my_calloc(size_t a, size_t b) { void* p = calloc(a, b); note(p); return p; }
static void my_free(void* p) { if (p) live -= malloc_size(p); free(p); }
static void* my_realloc(void* p, size_t n) { if (p) live -= malloc_size(p); void* q = realloc(p, n); note(q); return q; }
static int my_posix_memalign(void** r, size_t a, size_t n) { int e = posix_memalign(r, a, n); if (!e) note(*r); return e; }
static void* my_aligned_alloc(size_t a, size_t n) { void* p = aligned_alloc(a, n); note(p); return p; }
__attribute__((destructor)) static void report(void) { fprintf(stderr, "mtrace peak_live=%zu allocations=%zu large:", peak, count);
    for (int i = 0; i < nbig; i++) fprintf(stderr, " %zu", big[i]); fprintf(stderr, "\n"); }
#define I(n) __attribute__((used)) static struct { const void* r; const void* o; } interpose_##n __attribute__((section("__DATA,__interpose"))) = { (const void*)my_##n, (const void*)n };
I(malloc) I(calloc) I(free) I(realloc) I(posix_memalign) I(aligned_alloc)
