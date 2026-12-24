#ifndef _SPAN_H
#define _SPAN_H

#include "report.h"

struct span {
    unsigned src_id;
    unsigned start;
    unsigned end;
    unsigned line;
};

static inline struct span
span_merge(struct span start, struct span end)
{
    struct span merge;

    INVARIANT(start.src_id == end.src_id);
    INVARIANT(start.start <= end.end);
    INVARIANT(start.line <= end.line);

    merge.src_id = start.src_id;
    merge.start = start.start;
    merge.end = end.end;
    merge.line = start.line;
    return merge;
}

static inline bool
span_same(struct span a, struct span b)
{
    return a.src_id == b.src_id
        && a.start == b.start
        && a.end == b.end
        && a.line == b.line;
}

#endif
