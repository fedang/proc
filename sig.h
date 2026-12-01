#ifndef _SIG_H
#define _SIG_H

#include <stdbool.h>

#include "type.h"
#include "scope.h"
#include "span.h"

bool sig_binding_visible(const struct scope *curr_scope,
                         struct scope *scope,
                         struct binding *bind,
                         struct span span);

bool sig_forward_types(struct scope *scope, struct scope *sig_scope);

struct type *sig_rebind_type(struct type *type, struct scope *scope,
                             struct scope *sig_scope, bool seal);

#endif
