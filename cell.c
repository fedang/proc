#include <stdlib.h>

#include "cell.h"
#include "report.h"
#include "value.h"

#define CELL_NONE UINT32_MAX

struct cell {
    uint32_t generation;
    uint32_t next_free;
    struct value value;
};

void
cell_table_init(struct cell_table *table)
{
    table->cells = NULL;
    table->count = 0;
    table->size = 0;
    table->free_head = CELL_NONE;
}

static struct cell *
cell_resolve(struct cell_table *table, struct cell_ref ref)
{
    struct cell *cell;

    if (cell_is_invalid(ref) || ref.index >= table->count)
        return NULL;

    cell = table->cells[ref.index];
    if (cell->generation != ref.generation)
        return NULL;

    return cell;
}

struct cell_ref
cell_alloc(struct cell_table *table, struct value value)
{
    struct cell **cells;
    struct cell *cell;
    uint32_t index;
    size_t size;

    INVARIANT(!VALUE_IS_INVALID(value),
              "Cannot allocate cell with invalid value");

    if (table->free_head != CELL_NONE) {
        index = table->free_head;
        cell = table->cells[index];
        table->free_head = cell->next_free;
        cell->generation++;
    } else {
        INVARIANT(table->count < CELL_NONE, "Cell table is full");
        if (table->count >= table->size) {
            size = table->size ? table->size * 2 : 64;
            cells = realloc(table->cells, size * sizeof(*cells));
            INVARIANT(cells, "Failed to allocate cell table");
            table->cells = cells;
            table->size = size;
        }

        cell = calloc(1, sizeof(*cell));
        INVARIANT(cell, "Failed to allocate evaluation cell");
        index = (uint32_t)table->count;
        cell->generation = 1;
        cell->next_free = CELL_NONE;
        table->cells[table->count++] = cell;
    }

    if (cell->generation == 0)
        cell->generation = 1;
    cell->value = value;

    return (struct cell_ref) {
        .index = index,
        .generation = cell->generation,
    };
}

void
cell_free(struct cell_table *table, struct cell_ref ref)
{
    struct cell *cell;

    cell = cell_resolve(table, ref);
    INVARIANT(cell, "Attempted to free an invalid cell reference");

    cell->value.tag = VALUE_INVALID;
    cell->generation++;
    if (cell->generation == 0)
        cell->generation = 1;
    cell->next_free = table->free_head;
    table->free_head = ref.index;
}

struct value *
cell_get(struct cell_table *table, struct cell_ref ref)
{
    struct cell *cell;

    cell = cell_resolve(table, ref);
    if (!cell)
        return NULL;

    return &cell->value;
}

bool
cell_set(struct cell_table *table, struct cell_ref ref, struct value value)
{
    struct cell *cell;

    cell = cell_resolve(table, ref);
    if (!cell)
        return false;

    cell->value = value;
    return true;
}
