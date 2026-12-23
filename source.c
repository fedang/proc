#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "arena.h"
#include "source.h"
#include "report.h"

static struct source **src_table;
static size_t src_count;
static size_t src_size;

static void
source_grow(size_t size)
{
    struct source **table;
    size_t i;

    table = calloc(size, sizeof(struct source *));
    INVARIANT(table, "Failed to allocate source table");

    for (i = 0; i < src_count; i++) {
        table[i] = src_table[i];
    }

    free(src_table);
    src_table = table;
    src_size = size;
}

struct source *
source_append(const char *path)
{
    struct source *src;

    INVARIANT(src_table, "Source table is not initialized");
    if (src_count >= src_size)
        source_grow(src_size * 2);

    src = arena_alloc_zero(&arena_blob, sizeof(struct source));
    src->src_id = src_count;
    src->path = arena_strdup(&arena_blob, path);
    src_table[src_count++] = src;
    return src;
}

bool
source_load(struct source *src, const char *abs_path)
{
    const char *path;
    struct stat st;
    void *map;
    int fd;

    INVARIANT(!src->str && !src->len, "Source has already been loaded");

    path = abs_path ? abs_path : src->path;
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;

    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }

    if (st.st_size == 0) {
        close(fd);
        src->str = "";
        src->len = 0;
        return true;
    }

    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED)
        return false;

    src->str = map;
    src->len = (size_t)st.st_size;
    return true;
}

const struct source *
source_get(unsigned src_id)
{
    INVARIANT(src_table, "Source table is not initialized");
    if (src_id >= src_count)
        return src_table[0];

    return src_table[src_id];
}

void
source_init(void)
{
    /*
     * Allocate a sensible size for the source table
     */
    source_grow(512);

    /*
     * The first source is a sentinel for invalid spans
     */
    source_append("<unknown>");
}
