#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "options.h"
#include "report.h"

struct options opts;

static bool
options_check_ext(const char *str, const char *ext)
{
    size_t str_len, ext_len;

    str_len = strlen(str);
    ext_len = strlen(ext);

    if (str_len <= ext_len)
        return false;

    return strcmp(str + (str_len - ext_len), ext) == 0;
}

static bool
options_is_clang_input(const char *path)
{
    return options_check_ext(path, ".c")
        || options_check_ext(path, ".ll")
        || options_check_ext(path, ".s")
        || options_check_ext(path, ".S")
        || options_check_ext(path, ".o")
        || options_check_ext(path, ".a");
}

static void
options_push(const char ***strs, size_t *count, size_t *size, const char *value)
{
    if (*count >= *size) {
        *size = *size == 0 ? 8 : *size * 2;
        *strs = realloc(*strs, *size * sizeof(**strs));
        INVARIANT(*strs, "Failed to grow option list");
    }
    (*strs)[(*count)++] = value;
}

bool
options_init(int argc, const char **argv)
{
    int i;

    opts.color = isatty(STDERR_FILENO) && !getenv("NO_COLOR");
    opts.optimize = "-O1";

    for (i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            if (options_is_clang_input(argv[i])) {
                report_info(NULL, "Input file '%s' will be passed directly to clang",
                            argv[i]);
                options_push(&opts.clang_inputs, &opts.clang_inputs_count,
                             &opts.clang_inputs_size, argv[i]);
            } else {
                options_push(&opts.inputs, &opts.inputs_count,
                             &opts.inputs_size, argv[i]);
            }
            continue;
        }

        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            opts.help = true;
            continue;
        }

        if (!strcmp(argv[i], "-c") || !strcmp(argv[i], "--emit-obj")) {
            opts.emit_obj = true;
            continue;
        }

        if (!strcmp(argv[i], "-S") || !strcmp(argv[i], "--emit-asm")) {
            opts.emit_asm = true;
            continue;
        }

        if (!strcmp(argv[i], "--emit-ir")) {
            opts.emit_ir = true;
            continue;
        }

        if (!strcmp(argv[i], "-o")) {
            if (++i >= argc) {
                report_error(NULL, "Missing argument for -o");
                return false;
            }
            opts.output = argv[i];
            continue;
        }

        if (!strcmp(argv[i], "-O0") || !strcmp(argv[i], "-O1") ||
            !strcmp(argv[i], "-O2") || !strcmp(argv[i], "-O3") ||
            !strcmp(argv[i], "-Os") || !strcmp(argv[i], "-Oz")) {
            opts.optimize = argv[i];
            continue;
        }

        if (!strcmp(argv[i], "-g")) {
            opts.dbg_info = true;
            continue;
        }

        if (!strcmp(argv[i], "--target")) {
            if (++i >= argc) {
                report_error(NULL, "Missing argument for --target");
                return false;
            }

            opts.target = target_find(argv[i]);
            if (!opts.target) {
                report_error(NULL, "Unknown target '%s'", argv[i]);
                printf("Available targets:\n");
                target_list();
                return false;
            }
            continue;
        }

        if (!strcmp(argv[i], "--root")) {
            if (++i >= argc) {
                report_error(NULL, "Missing argument for --root");
                return false;
            }
            if (access(argv[i], F_OK) != 0) {
                report_error(NULL, "Root directory '%s' was not found",
                             argv[i]);
                return false;
            }
            opts.rootdir = argv[i];
            continue;
        }

        if (!strcmp(argv[i], "-C")) {
            if (++i >= argc) {
                report_error(NULL, "Missing argument for -C");
                return false;
            }
            options_push(&opts.clang_args, &opts.clang_args_count,
                         &opts.clang_args_size, argv[i]);
            continue;
        }

        if (!strcmp(argv[i], "--color")) {
            opts.color = true;
            continue;
        }

        if (!strcmp(argv[i], "--no-color")) {
            opts.color = false;
            continue;
        }

        if (!strcmp(argv[i], "--stats")) {
            opts.stats = true;
            continue;
        }

        report_error(NULL, "Unknown option '%s'", argv[i]);
        return false;
    }

    if (opts.help) {
        options_help(argv[0]);
        return false;
    }

    if (!opts.target)
        opts.target = target_default();

    if (opts.inputs_count == 0 && opts.clang_inputs_count == 0) {
        report_error(NULL, "No input files specified");
        return false;
    }

    if (opts.emit_ir + opts.emit_obj + opts.emit_asm > 1) {
        report_error(NULL, "Cannot combine -c, -S, and --emit-ir");
        return false;
    }

    if ((opts.emit_obj || opts.emit_asm) && opts.clang_inputs_count > 0) {
        report_error(NULL, "Cannot use -c/-S with C or assembly input files");
        return false;
    }

    return true;
}

void
options_set_output(const char *name)
{
    const char *ext;
    char *out;
    size_t len;

    INVARIANT((!name || name[0]), "Output file name must not be empty");

    if (opts.emit_ir)
        ext = ".ll";
    else if (opts.emit_asm)
        ext = ".S";
    else if (opts.emit_obj)
        ext = ".o";
    else if (!name)
        ext = ".elf";
    else
        ext = "";

    if (!name)
        name = "out";

    len = strlen(name) + strlen(ext) + 1;
    out = malloc(len);
    INVARIANT(out, "Failed to allocate output path");
    snprintf(out, len, "%s%s", name, ext);
    opts.output = out;
}

void
options_help(const char *prog)
{
    printf("Usage: %s [options] file...\n\n", prog);
    printf("Options:\n");
    printf("  -o <file>          Select output file\n");
    printf("  --root <dir>       Set module root directory (default: $PWD)\n");
    printf("  -O<level>          Set optimization level (0, 1, 2, 3, s, z)\n");
    printf("  -g                 Enable debug information\n");
    printf("  -C <clang_arg>     Pass option directly to the clang backend\n");
    printf("  -c, --emit-obj     Compile to object file without linking\n");
    printf("  -S, --emit-asm     Emit assembly instead of linking\n");
    printf("  --emit-ir          Emit LLVM IR only without invoking clang\n");
    printf("  --color            Force colored diagnostics\n");
    printf("  --no-color         Disable colored diagnostics\n");
    printf("  --stats            Display compilation timings\n");
    printf("  -h, --help         Display this help message\n");
    printf("  --target <name>    Set target name or triple (default: %s)\n",
           target_default()->name);
    printf("Available targets:\n");
    target_list();
}

bool
options_run_clang(const char *ir_file)
{
    const char **argv;
    size_t i, len, argc;
    pid_t pid;
    int status;
    bool ok;

    len = 16 + opts.clang_inputs_count + opts.clang_args_count;
    argv = malloc(len * sizeof(*argv));
    INVARIANT(argv, "Failed to allocate clang command line");

    argc = 0;
    argv[argc++] = "clang";
    argv[argc++] = opts.optimize;
    argv[argc++] = "-Wno-override-module";

    if (opts.emit_asm) {
        argv[argc++] = "-S";
    } else if (opts.emit_obj) {
        argv[argc++] = "-c";
    }

    argv[argc++] = "-o";
    argv[argc++] = opts.output;
    argv[argc++] = ir_file;

    for (i = 0; i < opts.clang_inputs_count; i++) {
        argv[argc++] = opts.clang_inputs[i];
    }

    for (i = 0; i < opts.clang_args_count; i++) {
        argv[argc++] = opts.clang_args[i];
    }

    argv[argc++] = "-target";
    argv[argc++] = opts.target->triple;

    if (opts.target->freestanding) {
        argv[argc++] = "-ffreestanding";
        if (!opts.emit_asm && !opts.emit_obj)
            argv[argc++] = "-nostdlib";
    }

    argv[argc] = NULL;
    INVARIANT(argc < len, "Clang argument list overflow");

    pid = fork();
    if (pid < 0) {
        free(argv);
        return false;
     }

    if (pid == 0) {
        execvp("clang", (char **)argv);
        perror("execvp(clang)");
        _exit(127);
    }

    if (waitpid(pid, &status, 0) < 0) {
        free(argv);
        return false;
    }

    ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        report_error(NULL, "Failed to run clang, exited with status %d",
                     WIFEXITED(status) ? WEXITSTATUS(status) : -1);

        report_info(NULL, "Full command was:");
        for (i = 0; i < argc; i++)
            fprintf(stderr, "%s%s", i ? " " : "", argv[i]);
        fprintf(stderr, "\n");
    }

    free(argv);
    return ok;
}
