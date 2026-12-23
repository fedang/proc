
#include "arena.h"
#include "scratch.h"
#include "report.h"

#define SCRATCH_SIZE  (512UL * 1024 * 1024)
#define SCRATCH_ALIGN (sizeof(void *))

static struct arena scratch_arena;
static struct scratch_frame *active_frame;

void
scratch_init(void)
{
    arena_setup(&scratch_arena, SCRATCH_SIZE);
    active_frame = NULL;
}

void
scratch_begin_at(struct scratch_frame *frame, const char *func)
{
    size_t aligned;

    INVARIANT(scratch_arena.base, "Scratch arena is not initialized");
    aligned = ROUND_UP(scratch_arena.top, SCRATCH_ALIGN);
    INVARIANT(aligned <= scratch_arena.size,
              "Scratch arena alignment exceeds arena size");

    frame->prev = active_frame;
    frame->func = func;
    frame->top = scratch_arena.top;
    frame->start = aligned;

    scratch_arena.top = aligned;
    active_frame = frame;
}

void *
scratch_alloc(struct scratch_frame *frame, size_t size)
{
    INVARIANT(active_frame == frame, "Scratch frame is not active");
    return arena_alloc(&scratch_arena, size);
}

void *
scratch_append(struct scratch_frame *frame, size_t size)
{
    INVARIANT(active_frame == frame, "Scratch frame is not active");
    return arena_append(&scratch_arena, size);
}

void *
scratch_data(const struct scratch_frame *frame)
{
    return scratch_arena.base + frame->start;
}

void
scratch_end(struct scratch_frame *frame)
{
    INVARIANT(active_frame == frame, "Scratch frame is not active");
    active_frame = frame->prev;
    scratch_arena.top = frame->top;
}
