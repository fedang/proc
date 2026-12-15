#ifndef _SIG_H
#define _SIG_H

#include <stdbool.h>

#include "type.h"
#include "scope.h"
#include "span.h"
#include "scratch.h"

bool sig_binding_visible(const struct scope *scope, struct binding *bind,
                         struct span span);

bool sig_forward_decls(struct scope *scope, struct scope *sig_scope);

size_t sig_collect_unresolved(struct scratch_frame *frame, struct type *type,
                              struct scope *scope, struct scope *sig_scope);

struct type *sig_rebind_type(struct type *type, struct scope *scope,
                             struct scope *sig_scope, bool seal);

bool sig_check_vtable(struct type *sig, struct span span);

bool sig_binding_is_slot(const struct binding *bind);

struct binding *sig_lookup_slot(struct scope *sig_scope, struct symbol *name,
                                unsigned *out_slot);

#endif
