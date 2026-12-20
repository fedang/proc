#ifndef _MODULE_H
#define _MODULE_H

struct scope;
struct expr;
struct type;

struct module {
    struct scope *scope;
    struct expr *sig_expr;
    struct type *sig;
};

#endif
