#ifndef _OPTIONS_H
#define _OPTIONS_H

#include <stdbool.h>

#include "target.h"

struct options {
    const char *rootdir;
    const char **inputs;
    size_t inputs_count;
    size_t inputs_size;
    const char **clang_inputs;
    size_t clang_inputs_count;
    size_t clang_inputs_size;
    const char **clang_args;
    size_t clang_args_count;
    size_t clang_args_size;
    const char *output;
    const struct target *target;
    const char *optimize;
    bool dbg_info;
    bool emit_asm;
    bool emit_obj;
    bool emit_ir;
    bool color;
    bool stats;
    bool help;
};

extern struct options opts;

bool options_init(int argc, const char **argv);

void options_set_output(const char *name);

void options_help(const char *prog);

bool options_run_clang(const char *ir_file);

#endif
