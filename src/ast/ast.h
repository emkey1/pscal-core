#ifndef AST_H
#define AST_H
#include "core/types.h"
#include "symbol/symbol.h"

struct Symbol_s; // Forward declaration of the struct tag
typedef struct Symbol_s Symbol; // Typedef

typedef struct AST {
    ASTNodeType type;
    Token *token;            /* For names, field names, type names, nil, ^, etc. */
    List *unit_list;         // List of unit names (for 'uses' clause)
    Symbol *symbol_table;    // Symbol table for the unit (if applicable)
    VarType var_type;        // <<< RENAMED from int to VarType for clarity >>>
    int by_ref;              /* 1 if parameter passed by reference */
    bool is_const_param;     // A Pascal `const` parameter
    struct AST *left;        // Left child or operand
    struct AST *right;       // Right child, type node, return type, base type (for POINTER_TYPE)
    struct AST *extra;       // Else branch (IF), body (FOR), implementation decls (UNIT), function block
    struct AST **children;   // Children nodes (compound statements, params, args, array indices, record fields)
    struct AST *parent;      // Pointer to parent node
    int child_count;
    int child_capacity;
    int i_val;               // Used for enum ordinal value storage in AST_ENUM_VALUE
    bool is_global_scope;    // Flag for block nodes
    bool is_inline;          // Flag for inline directive on procedures/functions
    bool is_forward_decl;    // Flag for forward or interface-only routine declarations
    bool is_virtual;         // Flag for class methods participating in V-table
    bool is_exported;        // Flag for exported module declarations
    struct AST *type_def;    // For TYPE_REFERENCE etc.
    bool freed;              // Internal flag to guard against double free
    // AST_RECORD_TYPE only: the field layout createEmptyRecord last computed
    // for this type (core/utils.c, RecordTypeLayout), reused while the symbol
    // and type tables are unchanged. Owned by this node; not copied.
    struct RecordTypeLayout *record_layout;
    // A Pascal routine whose open-array parameters' uses have been rebased on
    // 0 (compiler.c, pascalRebaseOpenArrayParams), so a second compile of it
    // (an inline routine's, another tab's) does not rebase them again.
    bool open_arrays_rebased;
    // A Pascal untyped parameter (`var x`, `const x`, `out x` with no type):
    // the parser declares it a Pointer to the caller's variable and the
    // semantic pass passes `@arg` and reads it through casts (semantic.c).
    bool untyped_param;
    // A Pascal `v: T absolute other` variable: extra holds the AST_VARIABLE
    // naming `other`; the semantic pass rewrites v's uses (semantic.c).
    bool is_absolute;
    // Pascal: the {$Q}/{$R} switches where the parser made this node
    // (PSCAL_LEXER_CHECK_* in lexer/lexer.h). Arithmetic, assignments and
    // calls read them; nodes made after the parse have none.
    unsigned char pas_checks;
} AST;

/* i_val on an AST_CASE: C's switch. Every branch runs on into the next until a break leaves the
 * switch, and the branch with no label (left is NULL) is the default, wherever it stands. */
#define AST_CASE_C_SWITCH 1
/* i_val on a compound AST_ASSIGN used as a value: it is what the target held before (C's x++). */
#define AST_ASSIGN_VALUE_BEFORE 1
/* i_val on a compound AST_ASSIGN: the target is read after the right side has run, which may call a
 * function that changes the target (C's total += next()). */
#define AST_ASSIGN_RIGHT_FIRST 2
/* i_val on an AST_BINARY_OP of an arithmetic operator: the right side is computed first. (Pascal's
 * parser uses 1.) */
#define AST_BINARY_RIGHT_FIRST 2

AST *newASTNode(ASTNodeType type, Token *token);
void addChild(AST *parent, AST *child);
void freeAST(AST *node);
void setLeft(AST *parent, AST *child);
void setRight(AST *parent, AST *child);
void setExtra(AST *parent, AST *child);
void dumpAST(AST *node, int indent);
void dumpASTFromRoot(AST *node);
void debugAST(AST *node, int indent);
void setTypeAST(AST *node, VarType type);
void annotateTypes(AST *node, AST *currentScopeNode, AST *globalProgramNode);
AST *copyAST(AST *node);
bool verifyASTLinks(AST *node, AST *expectedParent);
void freeTypeTableASTNodes(void);
AST* findDeclarationInScope(const char* varName, AST* currentScopeNode, AST* referenceNode);
AST* findStaticDeclarationInAST(const char* varName, AST* currentScopeNode, AST* globalProgramNode);
VarType getBuiltinReturnType(const char* name);
void dumpASTJSON(AST *node, FILE *outFile);
Symbol *resolveProcedureSymbolInScope(const char *name, AST *referenceNode, AST *globalProgramNode);

// Threading helpers
AST *newThreadSpawn(AST *call);
AST *newThreadJoin(AST *expr);
AST *newLabelDeclaration(Token *labelToken);
AST *newLabelStatement(Token *labelToken, AST *statement);
AST *newGotoStatement(Token *labelToken);
/* True when two procedure types take as many parameters and give the same
 * kind of result. */
bool procPtrTypesHaveSameShape(AST* a, AST* b);

#endif // AST_H
