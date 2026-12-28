#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "core/utils.h"
#include "backend_ast/builtin.h"
#include "common/path_virtualization.h"
#include "common/frontend_kind.h"

static Value vmBuiltinFileExists(struct VM_s* vm, int arg_count, Value* args) {
    if (arg_count != 1) {
        runtimeError(vm, "FileExists expects exactly 1 argument.");
        return makeBoolean(0);
    }
    if (arg_count > 0) pscalCharArgToString(&args[0]);
    if (!isPascalStringType(VALUE_TYPE(args[0]))) {
        runtimeError(vm, "FileExists argument must be a string.");
        return makeBoolean(0);
    }
    const char* path = AS_STRING(args[0]);
    if (!path) {
        runtimeError(vm, "FileExists received NIL string.");
        return makeBoolean(0);
    }
    /* Free Pascal's FileExists is false for a directory (DirectoryExists
     * asks about those); fopen opens one for reading on some systems. */
    struct stat st;
    const bool known = stat(path, &st) == 0;
    if (known && S_ISDIR(st.st_mode) && frontendIsPascal()) return makeBoolean(0);
    /* Opening a FIFO waits for its other end. */
    if (known && S_ISFIFO(st.st_mode)) return makeBoolean(access(path, R_OK) == 0);
    FILE* f = fopen(path, "r");
    if (f) {
        fclose(f);
        return makeBoolean(1);
    }
    return makeBoolean(0);
}

void registerFileExistsBuiltin(void) {
    registerVmBuiltin("fileexists", vmBuiltinFileExists,
                      BUILTIN_TYPE_FUNCTION, "FileExists", FX_IO);
}

