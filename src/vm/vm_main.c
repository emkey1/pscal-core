#include "common/cli_help.h"
#include "core/cache.h"
#include "core/utils.h"
#include "core/list.h"
#include "vm/vm.h"
#include "core/globals.h"
#include "symbol/symbol.h"
#include "backend_ast/builtin.h"
#include "vm/vm_fx_policy.h"
#include "ext_builtins/plugin_loader.h"
#include "common/frontend_kind.h"
#include "vm/vm_native.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Local copy of initSymbolSystem from main.c to set up tables. */
static void initSymbolSystem(void) {
#ifdef DEBUG
    inserted_global_names = createList();
#endif
    globalSymbols = createHashTable();
    if (!globalSymbols) {
        fprintf(stderr, "FATAL: Failed to create global symbol hash table.\n");
        EXIT_FAILURE_HANDLER();
    }
    insertStandardStreamSymbols();

    constGlobalSymbols = createHashTable();
    if (!constGlobalSymbols) {
        fprintf(stderr, "FATAL: Failed to create constant symbol hash table.\n");
        EXIT_FAILURE_HANDLER();
    }

    procedure_table = createHashTable();
    if (!procedure_table) {
        fprintf(stderr, "FATAL: Failed to create procedure hash table.\n");
        EXIT_FAILURE_HANDLER();
    }
    current_procedure_table = procedure_table;
#ifdef SDL
    initializeTextureSystem();
#endif
}

static const char PSCALVM_USAGE[] =
    "Usage: pscalvm [options] program.bc [arguments...]\n"
    "Run a bytecode file, which clike --emit-bytecode, pscaljson2bc and pscalasm\n"
    "write.\n"
    "\n"
    "Options:\n"
    PSCAL_HELP_ABOUT
    PSCAL_HELP_NATIVE
    "\n"
    "What the program may do:\n"
    PSCAL_HELP_EFFECTS;

int pscalvm_main(int argc, char* argv[]) {
    FrontendKind previousKind = frontendPushKind(FRONTEND_KIND_PASCAL);
    /* The symbol tables are process globals. Hosted in-process (the iOS tool
     * runner), another tool's tables may be installed when this runs, and
     * whatever this run creates must not be left behind -- freed but still
     * installed, or installed and leaked -- for the next tool to use. */
    HashTable* previousGlobalSymbols = globalSymbols;
    HashTable* previousConstGlobalSymbols = constGlobalSymbols;
    HashTable* previousProcedureTable = procedure_table;
    HashTable* previousCurrentProcedureTable = current_procedure_table;
    bool ownsSymbolTables = false;
    int previousSuppressSpacing = gSuppressWriteSpacing;
    int previousUppercaseBooleans = gUppercaseBooleans;
#define PSCALVM_RETURN(value)                                     \
    do {                                                          \
        int __vm_rc = (value);                                    \
        if (ownsSymbolTables) {                                   \
            if (globalSymbols) freeHashTable(globalSymbols);      \
            if (constGlobalSymbols) freeHashTable(constGlobalSymbols); \
            if (procedure_table) freeHashTable(procedure_table);  \
            globalSymbols = previousGlobalSymbols;                \
            constGlobalSymbols = previousConstGlobalSymbols;      \
            procedure_table = previousProcedureTable;             \
            current_procedure_table = previousCurrentProcedureTable; \
        }                                                         \
        gSuppressWriteSpacing = previousSuppressSpacing;          \
        gUppercaseBooleans = previousUppercaseBooleans;           \
        frontendPopKind(previousKind);                            \
        return __vm_rc;                                           \
    } while (0)
    int argi = 1;
    bool native = false;
    for (; argi < argc && argv[argi][0] == '-' && argv[argi][1]; argi++) {
        const char *option = argv[argi];
        if (strcmp(option, "-h") == 0 || strcmp(option, "--help") == 0) {
            printf("%s", PSCALVM_USAGE);
            PSCALVM_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        }
        if (strcmp(option, "-v") == 0 || strcmp(option, "--version") == 0) {
            pscalPrintToolVersion("pscalvm");
            PSCALVM_RETURN(vmExitWithCleanup(EXIT_SUCCESS));
        }
        if (strcmp(option, "--native") == 0) {
            native = true;
            continue;
        }
        bool effects = pscalFxIsCliFlag(option);
        if (!effects && !pscalExtIsCliFlag(option)) {
            pscalUnknownOption("pscalvm", option);
            PSCALVM_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
        const char *value = ++argi < argc ? argv[argi] : NULL;
        if (!(effects ? pscalFxHandleCliFlag(option, value) : pscalExtHandleCliFlag(option, value))) {
            PSCALVM_RETURN(vmExitWithCleanup(EXIT_FAILURE));
        }
    }

    if (argi >= argc) {
        fprintf(stderr, "%s", PSCALVM_USAGE);
        PSCALVM_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }

    const char* bytecode_path = argv[argi];
    gParamCount = argc - (argi + 1);
    gParamValues = (gParamCount > 0) ? &argv[argi + 1] : NULL;
    gProgramPath = bytecode_path;

    initSymbolSystem();
    ownsSymbolTables = true;
    registerAllBuiltins();

    BytecodeChunk* chunk = newBytecodeChunk();
    if (!loadBytecodeFromFile(bytecode_path, chunk)) {  // reports why itself
        PSCALVM_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }

    /* Adopt the conventions of the frontend that compiled this chunk, which
     * the PSB3 header records (cache.c). pscalvm is the one host with no
     * frontend of its own, so until this existed it ran everything as Pascal
     * and silently applied Pascal's rules to bytecode compiled under someone
     * else's: an Aether chunk indexes Text from 0, so `loop ch in s` died on
     * "String index 0 out of bounds", and copy()/pos() were off by one. The
     * string base is the loudest of these, but not the only one -- array
     * out-of-bounds diagnostics and the thread-introspection builtins are
     * frontend-specific too. FRONTEND_KIND_UNKNOWN means the producer
     * didn't record one (a hand-assembled .asm, tools/tiny); leaving Pascal
     * pushed for those keeps their long-standing behaviour exactly. */
    if (chunk->frontend_kind != FRONTEND_KIND_UNKNOWN) {
        frontendPushKind(chunk->frontend_kind);
        /* As the front ends' own mains set them: whether Write puts spaces between its arguments, and
         * how it spells a Boolean. */
        gSuppressWriteSpacing = frontendIsPascal() || frontendIsAether();
        gUppercaseBooleans = frontendIsPascal();
    }

    VM* vm = vmNew();
    if (!vm) {
        deleteBytecodeChunk(chunk);
        PSCALVM_RETURN(vmExitWithCleanup(EXIT_FAILURE));
    }
    // --native: as the front ends' flag, the program translated to C and
    // compiled (cached), the VM where that fails.
    if (native && !gPscalOptDisabled) vmNativePrepare(chunk, procedure_table, false);
    vmInitTerminalState(chunk);
    InterpretResult result = interpretBytecode(vm, chunk, globalSymbols, constGlobalSymbols, procedure_table, 0);
    int status = vmRunExitStatus(vm, result);
    vmDelete(vm);
    deleteBytecodeChunk(chunk);

    PSCALVM_RETURN(vmExitWithCleanup(status));
}
#undef PSCALVM_RETURN

#ifndef PSCAL_NO_CLI_ENTRYPOINTS
int main(int argc, char* argv[]) {
    return pscalvm_main(argc, argv);
}
#endif
