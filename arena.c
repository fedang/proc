#include <string.h>
#include <sys/mman.h>

#include "arena.h"
#include "report.h"

#define ARENA_SIZE  (512UL * 1024 * 1024)
#define ARENA_ALIGN (sizeof(void *))

struct arena arena_ast;
struct arena arena_blob;
struct arena arena_type;
struct arena arena_sym;
struct arena arena_scope;

static void *
arena_reserve(size_t size)
{
    void *ptr;

    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    INVARIANT(ptr != MAP_FAILED, "Failed to reserve arena memory");
    return ptr;
}

void
arena_setup(struct arena *arena, size_t size)
{
    arena->base = arena_reserve(size);
    arena->size = size;
    arena->top = 0;
}

void
arena_init(void)
{
    arena_setup(&arena_ast, ARENA_SIZE);
    arena_setup(&arena_blob, ARENA_SIZE);
    arena_setup(&arena_type, ARENA_SIZE);
    arena_setup(&arena_sym, ARENA_SIZE);
    arena_setup(&arena_scope, ARENA_SIZE);
}

void *
arena_alloc(struct arena *arena, size_t size)
{
    size_t aligned;

    INVARIANT(arena->base, "Arena is not initialized");
    aligned = ROUND_UP(arena->top, ARENA_ALIGN);
    INVARIANT(aligned <= arena->size, "Arena alignment exceeds arena size");
    arena->top = aligned;
    return arena_append(arena, size);
}

void *
arena_alloc_zero(struct arena *arena, size_t size)
{
    void *ptr;

    ptr = arena_alloc(arena, size);
    if (size > 0)
        memset(ptr, 0, size);
    return ptr;
}

void *
arena_append(struct arena *arena, size_t size)
{
    void *ptr;

    INVARIANT(arena->base, "Arena is not initialized");
    INVARIANT(size <= arena->size - arena->top,
              "Arena allocation exceeds remaining size");

    ptr = arena->base + arena->top;
    arena->top += size;
    return ptr;
}

char *
arena_strndup(struct arena *arena, const char *str, size_t len)
{
    char *copy;

    copy = arena_alloc(arena, len + 1);
    if (len > 0) {
        memcpy(copy, str, len);
    }
    copy[len] = '\0';
    return copy;
}

char *
arena_strdup(struct arena *arena, const char *str)
{
    return arena_strndup(arena, str, strlen(str));
}
