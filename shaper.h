#ifndef _SHAPER_H
#define _SHAPER_H

#include <stdbool.h>

struct decl;

struct expr;

bool shaper_decl(struct decl *decl);

bool shaper_expr(struct expr *expr);

bool shaper_type(struct expr *expr);

#endif
