#ifndef PSCAL_COMPILER_H // Ensure include guards
#define PSCAL_COMPILER_H

#include "ast/ast.h"
#include "compiler/bytecode.h"
// Assuming MAX_COMPILER_CONSTANTS is defined here or in another included header like types.h/globals.h
// If not, define it here. For example: #define MAX_COMPILER_CONSTANTS 128

typedef struct {
    char* name;
    Value value;
    char* scope; /* the file it belongs to; NULL: the main program's, or every file's */
} CompilerConstant;

#define MAX_COMPILER_CONSTANTS 128 // Adjust as needed

void resetCompilerConstants(void);
void addCompilerConstant(const char* name_original_case, const Value* value, int line);
Value* findCompilerConstant(const char* name_original_case);
/* Bracket a routine's declarations: constants added between the two calls
 * are dropped by the second, and hide outer ones of the same name. */
int compilerConstantsEnterRoutine(void);
void compilerConstantsLeaveRoutine(int outer);
/* The file whose constants are declared and read from here on; NULL is the main program. */
void compilerSetConstantScope(const char* scope);
const char* compilerGetConstantScope(void);
Value evaluateCompileTimeValue(AST* node); // For parser to evaluate const expressions
/* The value of a constant declared with `type` (TYPE_UNKNOWN: with none). A number takes the declared
 * type: `const x: Double = 3` is 3.0, and a QWord is unsigned in q - 6. */
Value evaluateConstantDeclaration(AST* expr, VarType type);

bool compileASTToBytecode(AST* rootNode, BytecodeChunk* outputChunk);
bool compileModuleAST(AST* rootNode, BytecodeChunk* outputChunk);
void compilerSetCurrentUnitName(const char *name);

// Feature toggles for frontends
void compilerEnableDynamicLocals(int enable);
void compileUnitImplementation(AST* unit_ast, BytecodeChunk* outputChunk);

void finalizeBytecode(BytecodeChunk* chunk);

// Reset compiler singletons/global state between invocations.
void compilerResetState(void);

#endif // PSCAL_COMPILER_H
