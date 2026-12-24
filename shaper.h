#ifndef _SHAPER_H
#define _SHAPER_H

#include <stdbool.h>

struct decl;

struct expr;

/*
 * The shaper validates structural shape and lowers params/struct fields.
 * We do only type checks here (operators, arrows, arrays, invalid types),
 * while things like duplicate fields should be handled downstream.
 *
 * Returns true only if the whole subtree is valid, false after reporting.
 * After a recoverable error, we leave the tree in a safe state that the
 * checker can inspect afterwards.
 */
bool shaper_decl(struct decl *decl);

bool shaper_expr(struct expr *expr);

bool shaper_type(struct expr *expr);

#endif
