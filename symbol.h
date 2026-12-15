#ifndef _SYMBOL_H
#define _SYMBOL_H

#include <stddef.h>
#include <stdint.h>

#define SYMBOL_LIST(X) \
    /* Keywords */ \
    X(var, var) \
    X(const, const) \
    X(let, let) \
    X(if, if) \
    X(else, else) \
    X(return, return) \
    X(while, while) \
    X(break, break) \
    X(continue, continue) \
    X(proc, proc) \
    X(struct, struct) \
    X(type, type) \
    X(module, module) \
    X(sig, sig) \
    X(import, import) \
    /* Special idents */ \
    X(true, true) \
    X(false, false) \
    X(len, len) \
    X(ptr, ptr) \
    X(start, start) \
    X(end, end) \
    X(underscore, _) \
    X(main, main) \
    /* Builtins */ \
    X(sizeof, size_of) \
    X(alignof, align_of) \
    X(countof, count_of) \
    X(offsetof, offset_of) \
    X(typeof, type_of) \
    X(cast, cast) \
    X(slice, slice) \
    X(zero, zero) \
    X(undef, undef) \
    X(fill, fill) \
    X(null, null) \
    /* Attributes */ \
    X(volatile, volatile) \
    X(extern, extern) \
    X(export, export) \
    X(link_name, link_name) \
    X(noinline, noinline) \
    X(section, section) \
    X(align, align) \
    X(packed, packed) \
    X(comptime, comptime) \
    /* End */

struct symbol {
    const char *str;
    uint32_t len;
    uint32_t hash;
};

#define X(sym, _) \
    extern struct symbol *symbol_ ## sym;
SYMBOL_LIST(X)
#undef X

struct symbol *symbol_intern(const char *str, size_t len);

struct symbol *symbol_make(const char *str);

struct symbol *symbol_mangle(struct symbol *prefix, struct symbol *sym);

void symbol_init(void);

#endif
