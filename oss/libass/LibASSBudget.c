// The memory budget: what libass, FreeType and FriBidi hold, in all contexts together, and a share for HarfBuzz on
// top. A damaged script or font can otherwise make them ask for many gigabytes.
//
// libass does not check every allocation, so over the budget its allocators don't return NULL: they jump out to the
// rs_* call on this thread, which frees all the context holds and leaves it failed for good (ASS_WITHIN).
// The other three do check. They get NULL and the context is marked failed, so the next libass allocation, or the end
// of the rs_* call, gives it up. Never jump from their allocators: a system library can be on the stack (FreeType
// allocates in libhvf's callback).
//
// HarfBuzz's blocks are not on the list, because some belong to the whole process (its languages and default
// functions). Giving a context up leaks its own ones. They stay counted, in a share of HarfBuzz's own: that bounds the
// leak, and it never takes room from later contexts' pictures.
#include "LibASSBudget.h"
#include "LibASSShim.h"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MODULE_H
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_BUDGET (256ll << 20)
#define HARFBUZZ_SHARE (64ll << 20)
enum kind { LIBASS, FREETYPE, HARFBUZZ, FRIBIDI };

static _Atomic int64_t used, harfbuzz_used, budget = DEFAULT_BUDGET;
static _Thread_local ass_budget *running;   // the context whose rs_* call this thread is in

int64_t rs_memory_used(void) { return used + harfbuzz_used; }
int64_t ass_budget_harfbuzz(void) { return harfbuzz_used; }
void rs_set_memory_budget(int64_t bytes) { budget = bytes > 0 ? bytes : DEFAULT_BUDGET; }

#ifdef ASS_BUDGET_FAULTS
static _Atomic long seen[4], left_to_fail;
static _Atomic int kind_to_fail;
static _Atomic int64_t peak;
long ass_budget_fail_at(int kind, long nth, long kinds[4]) {
    long total = 0;
    for (int i = 0; i < 4; i++) {
        long n = atomic_exchange(&seen[i], 0);
        if (kinds) kinds[i] = n;
        total += n;
    }
    kind_to_fail = kind;
    left_to_fail = nth;
    return total;
}
long ass_budget_libass_blocks(const ass_budget *b) {
    long n = 0;
    for (const ass_block *i = b->blocks.next; i != &b->blocks; i = i->next) n += i->kind == LIBASS;
    return n;
}
int64_t ass_budget_peak(void) { return atomic_exchange(&peak, rs_memory_used()); }
static int injected(enum kind kind) {
    seen[kind]++;
    return (kind_to_fail < 0 || kind_to_fail == (int)kind) && left_to_fail > 0 && atomic_fetch_sub(&left_to_fail, 1) == 1;
}
static void note_peak(void) {
    int64_t now = rs_memory_used(), most = peak;
    while (now > most && !atomic_compare_exchange_weak(&peak, &most, now)) {}
}
#else
static int injected(enum kind kind) { (void)kind; return 0; }
static void note_peak(void) {}
#endif

// ---- counting ----
static int reserve(_Atomic int64_t *count, int64_t size, int64_t cap) {
    int64_t now = *count;
    do {
        if (size > cap || now > cap - size) return 0;
    } while (!atomic_compare_exchange_weak(count, &now, now + size));
    note_peak();
    return 1;
}

static void release(int64_t size, enum kind kind) { *(kind == HARFBUZZ ? &harfbuzz_used : &used) -= size; }

// Counts `size` bytes before they are allocated. `owner` fails if they don't fit. No owner: HarfBuzz is making its
// objects for the whole process (warm_harfbuzz in the shim), a few kilobytes that must not be refused.
static int take(ass_budget *owner, size_t size, enum kind kind) {
    if (!owner) {
        harfbuzz_used += (int64_t)size;
        return 1;
    }
    int fits = !owner->failed && !injected(kind) && size <= INT64_MAX;
    if (fits) fits = kind == HARFBUZZ ? reserve(&harfbuzz_used, (int64_t)size, HARFBUZZ_SHARE)
                                      : reserve(&used, (int64_t)size, budget);
    if (!fits) owner->failed = 1;
    return fits;
}

// ---- blocks on a context's list: libass, FreeType, FriBidi ----
#define HEADER 32   // keeps malloc's 16-byte alignment
_Static_assert(sizeof(ass_block) <= HEADER, "header size");
static size_t plus(size_t size, size_t header) { return size > SIZE_MAX - header ? SIZE_MAX : size + header; }   // refused
static size_t times(size_t count, size_t size) { return __builtin_mul_overflow(count, size, &size) ? SIZE_MAX : size; }
static ass_block *block_of(void *ptr) { return (ass_block *)((char *)ptr - HEADER); }

static void *listed_new(ass_budget *owner, size_t size, int zero, enum kind kind) {
    size_t whole = plus(size, HEADER);
    if (!take(owner, whole, kind)) return NULL;
    ass_block *b = zero ? calloc(1, whole) : malloc(whole);
    if (!b) { release((int64_t)whole, kind); owner->failed = 1; return NULL; }
    b->size = (int64_t)whole;
    b->kind = kind;
    b->prev = &owner->blocks;
    b->next = owner->blocks.next;
    b->next->prev = b;
    owner->blocks.next = b;
    return (char *)b + HEADER;
}

static void listed_free(void *ptr) {
    if (!ptr) return;
    ass_block *b = block_of(ptr);
    b->prev->next = b->next;
    b->next->prev = b->prev;
    release(b->size, b->kind);
    free(b);
}

static void *listed_resize(ass_budget *owner, void *ptr, size_t size, enum kind kind) {
    if (!ptr) return listed_new(owner, size, 0, kind);
    size_t whole = plus(size, HEADER);
    // Old and new block can both exist while it moves, so both are counted until it has.
    if (!take(owner, whole, kind)) return NULL;
    ass_block *b = realloc(block_of(ptr), whole);
    if (!b) { release((int64_t)whole, kind); owner->failed = 1; return NULL; }
    release(b->size, kind);
    b->size = (int64_t)whole;
    b->prev->next = b;
    b->next->prev = b;
    return (char *)b + HEADER;
}

// ---- entering and leaving ----
int *ass_budget_begin(ass_budget *b) {
    if (!b->blocks.next) b->blocks.next = b->blocks.prev = &b->blocks;
    running = b;
    return b->out;
}

int ass_budget_end(ass_budget *b) {
    if (b->failed) ass_budget_give_up(b);
    running = NULL;
    return !b->failed;
}

void ass_budget_give_up(ass_budget *b) {
    b->failed = 1;
    // FreeType is at rest here. It closes its own faces, which also unmaps the system font files they were read from.
    if (b->freetype) FT_Done_Library(b->freetype);
    b->freetype = NULL;
    while (b->blocks.next != &b->blocks) listed_free((char *)b->blocks.next + HEADER);
    running = NULL;
}

// ---- libass (ass_budget.h in patches/libass-budget.patch): never NULL ----
static void *or_out(void *ptr) {
    if (!ptr) _longjmp(running->out, 1);
    return ptr;
}
void *ass_budget_malloc(size_t size) { return or_out(listed_new(running, size, 0, LIBASS)); }
void *ass_budget_calloc(size_t count, size_t size) { return or_out(listed_new(running, times(count, size), 1, LIBASS)); }
void *ass_budget_realloc(void *ptr, size_t size) { return or_out(listed_resize(running, ptr, size, LIBASS)); }
void ass_budget_free(void *ptr) { listed_free(ptr); }
char *ass_budget_strndup(const char *str, size_t size) {
    size_t length = strnlen(str, size);
    char *copy = ass_budget_malloc(length + 1);
    memcpy(copy, str, length);
    copy[length] = 0;
    return copy;
}
char *ass_budget_strdup(const char *str) { return ass_budget_strndup(str, SIZE_MAX); }

// ---- FreeType ----
static void *freetype_alloc(FT_Memory m, long size) { return listed_new(m->user, (size_t)size, 0, FREETYPE); }
static void freetype_free(FT_Memory m, void *ptr) { (void)m; listed_free(ptr); }
static void *freetype_realloc(FT_Memory m, long old, long size, void *ptr) {
    (void)old;
    return listed_resize(m->user, ptr, (size_t)size, FREETYPE);
}

// What FT_Init_FreeType does, with our allocators.
int ass_budget_freetype_init(FT_Library *library) {
    FT_Memory memory = ass_budget_malloc(sizeof *memory);
    *memory = (struct FT_MemoryRec_){running, freetype_alloc, freetype_free, freetype_realloc};
    FT_Error error = FT_New_Library(memory, library);
    if (error) return error;   // the context is failed then, and gives `memory` back with the rest
    running->freetype = *library;
    running->freetype_memory = memory;
    FT_Add_Default_Modules(*library);
    FT_Set_Default_Properties(*library);
    return 0;
}

void ass_budget_freetype_done(FT_Library library) {
    running->freetype = NULL;
    FT_Done_Library(library);
    ass_budget_free(running->freetype_memory);
}

// ---- FriBidi: only while one of its calls runs ----
void *ass_budget_fribidi_malloc(size_t size) { return listed_new(running, size, 0, FRIBIDI); }
void ass_budget_fribidi_free(void *ptr) { listed_free(ptr); }

// ---- HarfBuzz: counted, on no list ----
#define HB_HEADER 16
static void *hb_block(int64_t *b, size_t whole) {
    if (!b) {
        release((int64_t)whole, HARFBUZZ);
        if (running) running->failed = 1;
        return NULL;
    }
    *b = (int64_t)whole;
    return (char *)b + HB_HEADER;
}
static int64_t *hb_block_of(void *ptr) { return (int64_t *)((char *)ptr - HB_HEADER); }

void *ass_budget_hb_malloc(size_t size) {
    size_t whole = plus(size, HB_HEADER);
    return take(running, whole, HARFBUZZ) ? hb_block(malloc(whole), whole) : NULL;
}
void *ass_budget_hb_calloc(size_t count, size_t size) {
    size_t whole = plus(times(count, size), HB_HEADER);
    return take(running, whole, HARFBUZZ) ? hb_block(calloc(1, whole), whole) : NULL;
}
void ass_budget_hb_free(void *ptr) {
    if (!ptr) return;
    release(*hb_block_of(ptr), HARFBUZZ);
    free(hb_block_of(ptr));
}
void *ass_budget_hb_realloc(void *ptr, size_t size) {
    if (!ptr) return ass_budget_hb_malloc(size);
    size_t whole = plus(size, HB_HEADER);
    int64_t old = *hb_block_of(ptr);
    if (!take(running, whole, HARFBUZZ)) return NULL;
    void *moved = hb_block(realloc(hb_block_of(ptr), whole), whole);
    if (moved) release(old, HARFBUZZ);
    return moved;
}
