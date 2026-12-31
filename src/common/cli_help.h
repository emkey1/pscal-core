/*
 * Licensed under the Apache License, Version 2.0; see LICENSE.
 *
 * What PSCAL's programs say of themselves on a command line. An option that several of them have is described here
 * once, so --help says the same of it everywhere: its text starts in column 28, and no line is longer than 80.
 * Tests/cli_options/run.py (umbrella) compares each program's help with the options it takes.
 */
#ifndef PSCAL_CLI_HELP_H
#define PSCAL_CLI_HELP_H

#include <stdio.h>

#include "core/build_info.h"
#include "core/cache.h"
#include "core/version.h"

#define PSCAL_HELP_ABOUT \
    "  -h, --help                Show this help.\n" \
    "  -v, --version             Show the version.\n"

#define PSCAL_HELP_NATIVE \
    "      --native              Translate the program to C, compile that with the\n" \
    "                            system's C compiler, keep the result and run it; if\n" \
    "                            that fails, run the program in the VM.\n"

#define PSCAL_HELP_NATIVE_SHELL \
    "      --native              Accepted and without effect: a script's time goes into\n" \
    "                            its commands, which are compiled already.\n"

#define PSCAL_HELP_CACHE \
    "      --no-cache            Compile anew; don't read or keep compiled programs.\n" \
    "      --prune-cache         Remove kept programs whose source is gone, and stop.\n" \
    "      --verbose             Say what is compiled and what was kept.\n"

#define PSCAL_HELP_OPTIMIZATIONS \
    "  -O0                       Run without optimizations, to find errors or compare\n" \
    "                            times; implies --no-cache. -O1 is the default.\n"

#define PSCAL_HELP_BUNDLE \
    "      --bundle [-o FILE]    Write one executable out of the source and this\n" \
    "                            program instead of running it. FILE is the source's\n" \
    "                            name without its extension if left out.\n" \
    "      --build [-o FILE]     The same with the source translated to C and\n" \
    "                            compiled; no C compiler is needed to run it.\n"

#define PSCAL_HELP_BUNDLE_SHELL \
    "      --bundle [-o FILE]    Write one executable out of the script and this\n" \
    "                            program instead of running it. FILE is the script's\n" \
    "                            name without its extension if left out.\n" \
    "      --build [-o FILE]     The same.\n"

#define PSCAL_HELP_EFFECTS \
    "      --deny LIST           Refuse built-in functions of these kinds: io, net,\n" \
    "                            proc, clock, random, ext, sys or all.\n" \
    "      --fx-record FILE      Write to FILE what functions with effects return:\n" \
    "                            the clock, random numbers, files and the like.\n" \
    "      --fx-replay FILE      Let them return what such a FILE holds.\n" \
    "      --ext FILE            Load more built-in functions from a shared library.\n"

#define PSCAL_HELP_EXT_BUILTINS \
    "      --dump-ext-builtins   List the optional built-in functions, and stop.\n"

#define PSCAL_HELP_DUMPS \
    "      --dump-ast-json       Print the syntax tree as JSON, and stop.\n" \
    "      --dump-bytecode       Print the bytecode, then run the program.\n" \
    "      --dump-bytecode-only  Print the bytecode, and stop.\n" \
    "      --vm-trace-head=N     Print the first N instructions that run.\n"

#define PSCAL_HELP_STEPS \
    "      --explore=FILE        Write every step of the compile to FILE as JSON:\n" \
    "                            tokens, trees and bytecode (\"-\": to standard\n" \
    "                            output), and stop.\n" \
    "      --step=FILE           Write the VM's state to FILE as JSON before each\n" \
    "                            instruction it stops at.\n" \
    "      --step-from=FILE      Read from FILE how far to go next: step, line, over,\n" \
    "                            out, run and more.\n"

/* On standard error; the caller ends with a status of its own. */
static inline void pscalUnknownOption(const char *program, const char *option) {
    fprintf(stderr, "%s: unknown option: %s\nTry '%s --help'.\n", program, option, program);
}

/* The word behind the option at argv[*index], which goes with it; NULL when there is none, which is said. */
static inline const char *pscalOptionValue(const char *program, int argc, char **argv, int *index) {
    if (*index + 1 < argc) return argv[++*index];
    fprintf(stderr, "%s: %s needs a value\nTry '%s --help'.\n", program, argv[*index], program);
    return NULL;
}

/* The version of a program that works on bytecode files. The front ends have their own first lines. */
static inline void pscalPrintToolVersion(const char *program) {
    printf("%s Version: %s (latest tag: %s)\n", program, pscal_program_version_string(), pscal_git_tag_string());
    printf("Bytecode version %u, file format %u\n", (unsigned)pscal_vm_version(), pscalBytecodeFileFormat());
}

#endif // PSCAL_CLI_HELP_H
