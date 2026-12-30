#ifndef _CELL_H
#define _CELL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

struct value;

struct cell;

struct cell_ref {
    uint32_t index;
    uint32_t generation;
};

struct cell_table {
    struct cell **cells;
    size_t count;
    size_t size;
    uint32_t free_head;
};

static inline struct cell_ref
cell_get_invalid(void)
{
    return (struct cell_ref) {
        .index = 0,
        .generation = 0,
    };
}

static inline bool
cell_is_invalid(struct cell_ref ref)
{
    return ref.generation == 0;
}

void cell_table_init(struct cell_table *table);

struct cell_ref cell_alloc(struct cell_table *table, struct value value);

void cell_free(struct cell_table *table, struct cell_ref ref);

struct value *cell_get(struct cell_table *table, struct cell_ref ref);

bool cell_set(struct cell_table *table, struct cell_ref ref,
              struct value value);

#endif
