#ifndef _SOURCE_H
#define _SOURCE_H

#include <stdbool.h>

#include "symbol.h"
#include "span.h"

struct source {
    unsigned src_id;
    char *path;
    const char *str;
    size_t len;
};

#define SOURCE_SPAN(src) \
    ((struct span) { .src_id = (src)->src_id })

struct source *source_append(const char *path);

bool source_load(struct source *src, const char *abs_path);

const struct source *source_get(unsigned src_id);

void source_init(void);

#endif
