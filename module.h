#ifndef _MODULE_H
#define _MODULE_H

struct scope;

struct type;

struct module {
    struct scope *scope;
    struct type *sig;
};

#endif
