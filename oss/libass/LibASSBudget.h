// The memory budget (LibASSBudget.c) as the shim and the hostile run use it. Not part of the framework's interface.
#ifndef LIBASS_BUDGET_H
#define LIBASS_BUDGET_H
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>

/// A block's place in its context's list; it lies in front of the bytes the library was given.
typedef struct ass_block { struct ass_block *prev, *next; int64_t size; int kind; } ass_block;

/// What one context holds, and the way out of it. All zero to begin with.
typedef struct {
    ass_block blocks;   // the list's own link, not a block
    void *freetype, *freetype_memory;   // its FT_Library, while there is one, and that one's FT_Memory
    int failed;
    jmp_buf out;
} ass_budget;

/// Runs `work` (libass calls on `b`'s context) and gives whether it went through. If memory ran out, everything the
/// context held is freed and it stays failed. Work may stop anywhere in libass, so it must hold nothing of its own and
/// what it sets counts only on success. Never nested.
#define ASS_WITHIN(b, work) ({ \
    int done_; \
    if (_setjmp(ass_budget_begin(b)) == 0) { work; done_ = ass_budget_end(b); } \
    else { ass_budget_give_up(b); done_ = 0; } \
    done_; })
int *ass_budget_begin(ass_budget *b);
int ass_budget_end(ass_budget *b);
void ass_budget_give_up(ass_budget *b);

#ifdef ASS_BUDGET_FAULTS
/// Sanitizer build only: the `nth` allocation of `kind` from now (0 libass, 1 FreeType, 2 HarfBuzz, 3 FriBidi, -1 any)
/// finds the budget used up. `nth` 0 disarms. Returns how many there were since the last call, and in `kinds` (or
/// NULL) how many of each.
long ass_budget_fail_at(int kind, long nth, long kinds[4]);
/// Blocks libass itself still holds.
long ass_budget_libass_blocks(const ass_budget *b);
/// The most counted at once since the last call.
int64_t ass_budget_peak(void);
#endif
/// The part of rs_memory_used that HarfBuzz holds.
int64_t ass_budget_harfbuzz(void);
/// HarfBuzz's malloc. The hostile test fills its share with it.
void *ass_budget_hb_malloc(size_t size);
#endif
