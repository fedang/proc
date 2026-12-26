#define _DEFAULT_SOURCE
#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>

#include "arena.h"
#include "source.h"
#include "scratch.h"
#include "modcache.h"
#include "checker.h"
#include "irgen.h"
#include "report.h"
#include "options.h"

static bool
open_ir_file(const char **path, FILE **out)
{
    // XXX: not reentrant
    static char tmp[] = "/tmp/comp-XXXXXX.ll";
    int fd;

    if (opts.emit_ir) {
        *path = opts.output;
        *out = fopen(*path, "wb");
    } else {
        *path = tmp;
        fd = mkstemps(tmp, 3);
        if (fd < 0) {
            *out = NULL;
            return false;
        }
        *out = fdopen(fd, "wb");
        if (!*out) {
            close(fd);
            unlink(tmp);
            return false;
        }
    }
    return *out != NULL;
}

static double
clock_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void
clock_stats(const char *what, double t0)
{
    double t1;

    if (!opts.stats)
        return;

    t1 = clock_now();
    report_info(NULL, "%s took %lf ms", what, t1 - t0);
}

int
main(int argc, const char **argv)
{
    struct modcache cache;
    struct checker check;
    struct irgen irgen;
    const char *ir_file;
    FILE *ir_out;
    double t0;
    size_t i;
    bool ok = true;

    if (!options_init(argc, argv))
        return opts.help ? 0 : 1;

    /*
     * Initialize the various memory areas
     */
    arena_init();
    scratch_init();
    symbol_init();
    type_init();
    source_init();

    t0 = clock_now();

    /*
     * Load all the root modules asked by the user
     */
    modcache_init(&cache, opts.rootdir ? opts.rootdir : ".");

    for (i = 0; i < opts.inputs_count; i++) {
        if (!modcache_load(&cache, opts.inputs[i], NULL, NULL)) {
            ok = false;
        }
    }

    if (!ok)
        return 1;

    /*
     * Verify and typecheck the modules
     */
    checker_init(&check, &cache);
    if (!checker_modcache(&check)) {
        report_info(NULL, "Failed semantic analysis");
        clock_stats("Semantic analysis", t0);
        return 1;
    }

    clock_stats("Semantic analysis", t0);

    if (!opts.output) {
        options_set_output(modcache_root_name(&cache));
    }

    if (!open_ir_file(&ir_file, &ir_out)) {
        report_info(NULL, "Failed to open IR output file");
        return 1;
    }

    t0 = clock_now();

    /*
     * Generate the LLVM IR
     */
    irgen_init(&irgen, ir_out);
    ok = irgen_modcache(&irgen, &cache);
    fclose(ir_out);

    if (!ok) {
        report_info(NULL, "Failed to generate IR");
        clock_stats("IR generation", t0);

        if (!opts.emit_ir)
            unlink(ir_file);
        return 1;
    }

    clock_stats("IR generation", t0);

    if (opts.emit_ir)
        return 0;

    t0 = clock_now();
    ok = options_run_clang(ir_file);
    unlink(ir_file);

    if (!ok) {
        report_info(NULL, "Failed to compile IR");
        clock_stats("IR generation", t0);
        return 1;
    }

    clock_stats("Codegen backend", t0);
    return 0;
}
