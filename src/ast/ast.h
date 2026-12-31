#ifndef AST_H
#define AST_H
#include "common/stack_guard.h"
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
    bool unknown_field;      // Rea: names a field its record lacks, or reads from what does; reported once
    struct AST *type_def;    // For TYPE_REFERENCE etc.
    bool freed;              // Internal flag to guard against double free
    int depth;               // Levels of tree from here down; kept by the setters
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
    // Pascal: the source has a bare name here, which the parser took for a
    // call of that function (AST_PROCEDURE_CALL) or for that procedure's
    // address (AST_ADDR_OF). In a WITH or a method it may be a field after all.
    bool bare_name;
    // Pascal: the {$Q}/{$R} switches where the parser made this node
    // (PSCAL_LEXER_CHECK_* in lexer/lexer.h). Arithmetic, assignments and
    // calls read them; nodes made after the parse have none.
    unsigned char pas_checks;
    // Where this node was last found among its parent's children: a hint, for
    // astSlotInParent only, which looks before it believes it.
    int slot;
    // Which names a long list of declarations and statements declares, made by
    // astNextDeclaring when it is first asked. Owned by this node; not copied.
    struct AstDeclIndex *decl_index;
    // The entry of a type table that has this node as its type: see
    // typeEntryTakes in core/type_registry.h. Not copied.
    struct TypeEntry_s *type_entry;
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

/* Looking a name up in a list of declarations and statements (a compound's children, a program's
 * declarations). astNextDeclaring gives the first place at or after `from` whose child may declare
 * `name` (a variable, a constant, a routine, or a group of variables), or child_count: the caller
 * still has to look at that child. In a short list it is `from` itself. A walk through a long list
 * for each name in it made the time to compile grow with the square of the program's size.
 *
 * Code that changes such a list other than by addChild, and keeps its length, says so: with
 * astPutChild for a child that takes another's place, with astListChanged after moving or removing
 * children or giving a declaration another name. A build with PSCAL_CHECK_DECL_INDEX walks the list
 * as well and stops at the first name that the index misses. */
int astNextDeclaring(AST *list, const char *name, int from);
/* The place of `node` among its parent's children, or -1. */
int astSlotInParent(AST *node);
void astListChanged(AST *list);
void astPutChild(AST *list, int at, AST *child);
/* Another number after each routine node that this thread has made or freed: as long as it stays the same, so do
 * the routines of a tree. */
unsigned astRoutineChanges(void);
void freeAST(AST *node);
void setLeft(AST *parent, AST *child);
/* A method call holds its receiver in `left` and again as its first child. A walk over all parts of
 * a node takes this for its left one, so that it goes into a receiver once: going in twice would
 * double its work with each call of a chain such as a.b().c().d(). */
static inline AST *astOwnLeft(const AST *node) {
    return node->child_count > 0 && node->children[0] == node->left ? NULL : node->left;
}
void setRight(AST *parent, AST *child);
void setExtra(AST *parent, AST *child);
/* The setters keep every tree within pscalTreeDepthLimit() levels (common/stack_guard.h): a child
 * that would make it deeper is left out, and not freed, since the caller may still hold it.
 * A program may have half of that when it has been parsed, which leaves the passes after the
 * parser room for the nodes they put in between. astTooDeepLine(root) is the line that is one
 * level too deep, and the compile has to end with an error there; 0 when all is well.
 * astForgetTooDeep() starts a new compile. */
int astTooDeepLine(AST *root);
void astForgetTooDeep(void);
/* Notes such a line; the first one counts. */
void astNoteTooDeep(int line);
/* Asked first by every function that walks a tree by calling itself: true when this thread's stack
 * has no room left to go into `node`, and its line is kept for astTooDeepLine(). What the function
 * returns then does not matter, since the compile ends with that error. */
bool astHadNoRoomFor(const AST *node);
static inline bool astNoRoomFor(const AST *node) {
    return pscalStackLow() && astHadNoRoomFor(node);
}
/* For children moved from one node to another by hand: `to` is at least as deep as `from`. */
void astTakeDepth(AST *to, const AST *from);
void dumpAST(AST *node, int indent);
void dumpASTFromRoot(AST *node);
void debugAST(AST *node, int indent);
void setTypeAST(AST *node, VarType type);
void becomeExtended(AST *node);
void annotateTypes(AST *node, AST *currentScopeNode, AST *globalProgramNode);
/* Pascal: the type of a row, an array indexed with fewer indexes than it has dimensions. */
AST *pascalRowType(AST *array, int used);
void pascalGiveArrayType(AST* node, AST* type);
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
