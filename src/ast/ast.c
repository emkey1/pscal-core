#include "core/types.h"
#include "core/type_registry.h"
#include "core/utils.h"
#include "core/list.h"
#include "ast.h"
#include "common/name_index.h"
#include "core/globals.h"
#include "symbol/symbol.h"
#include "backend_ast/builtin.h"
#include "lexer/lexer.h"
#include "common/frontend_kind.h"
#include "common/stack_guard.h"
#include "compiler/compiler.h"
#include <float.h>
#include <string.h>

bool isNodeInTypeTable(AST* nodeToFind) {
    return typeEntryOf(nodeToFind) != NULL;
}

// Resolve type references to their concrete definitions.
static AST* resolveTypeAlias(AST* type_node) {
    AST* last = NULL;
    while (type_node && type_node != last) {
        last = type_node;
        if ((type_node->type == AST_TYPE_REFERENCE || type_node->type == AST_VARIABLE) &&
            type_node->token && type_node->token->value) {
            AST* looked = lookupType(type_node->token->value);
            if (!looked || looked == type_node) {
                break;
            }
            type_node = looked;
            continue;
        }
        if (type_node->type == AST_TYPE_DECL && type_node->left) {
            type_node = type_node->left;
            continue;
        }
        break;
    }
    return type_node;
}

static AST* findRecordFieldDecl(AST* recordType, const char* fieldName) {
    recordType = resolveTypeAlias(recordType);
    if (!recordType || astNoRoomFor(recordType) || !fieldName) {
        return NULL;
    }

    if (recordType->type == AST_TYPE_DECL && recordType->left) {
        recordType = resolveTypeAlias(recordType->left);
    }
    if (!recordType || recordType->type != AST_RECORD_TYPE) {
        return NULL;
    }

    if (recordType->extra) {
        AST *parent = resolveTypeAlias(recordType->extra);
        if (!parent && recordType->extra->token && recordType->extra->token->value) {
            parent = resolveTypeAlias(lookupType(recordType->extra->token->value));
        }
        AST *parentField = findRecordFieldDecl(parent, fieldName);
        if (parentField) {
            return parentField;
        }
    }

    for (int i = 0; i < recordType->child_count; i++) {
        AST *fieldDecl = recordType->children[i];
        if (!fieldDecl || fieldDecl->type != AST_VAR_DECL) {
            continue;
        }
        for (int j = 0; j < fieldDecl->child_count; j++) {
            AST *fieldNameNode = fieldDecl->children[j];
            if (fieldNameNode && fieldNameNode->token && fieldNameNode->token->value &&
                strcasecmp(fieldNameNode->token->value, fieldName) == 0) {
                return fieldDecl;
            }
        }
    }

    return NULL;
}

static void applyRecordLiteralType(AST *literal, AST *recordType) {
    if (!literal || astNoRoomFor(literal)) return;
    AST *resolvedRecord = resolveTypeAlias(recordType);
    if (resolvedRecord && resolvedRecord->type == AST_TYPE_DECL && resolvedRecord->left) {
        resolvedRecord = resolveTypeAlias(resolvedRecord->left);
    }

    literal->var_type = TYPE_RECORD;
    literal->type_def = resolvedRecord ? resolvedRecord : recordType;

    if (!resolvedRecord || resolvedRecord->type != AST_RECORD_TYPE) {
        return;
    }

    for (int i = 0; i < literal->child_count; i++) {
        AST *fieldAssign = literal->children[i];
        if (!fieldAssign || fieldAssign->type != AST_ASSIGN ||
            !fieldAssign->left || !fieldAssign->right ||
            !fieldAssign->left->token || !fieldAssign->left->token->value) {
            continue;
        }

        AST *fieldDecl = findRecordFieldDecl(resolvedRecord, fieldAssign->left->token->value);
        if (!fieldDecl) {
            fprintf(stderr, "Type error: unknown record-constructor field '%s'.\n",
                    pscalPlainName(fieldAssign->left->token->value));
            pascal_semantic_error_count++;
            continue;
        }

        fieldAssign->var_type = fieldDecl->var_type;
        fieldAssign->type_def = fieldDecl->right;
        fieldAssign->left->var_type = fieldDecl->var_type;
        fieldAssign->left->type_def = fieldDecl->right;

        if (fieldAssign->right->type == AST_RECORD_LITERAL) {
            applyRecordLiteralType(fieldAssign->right, fieldDecl->right);
        }
    }
}

static Symbol *lookupProcedureInAncestors(const char *loweredName, AST *scope) {
    for (AST *curr = scope; curr; curr = curr->parent) {
        /* A unit's list is no routine table: it has the names of its interface, variables among them. */
        if (!curr->symbol_table || curr->type == AST_UNIT) {
            continue;
        }

        HashTable *table = (HashTable *)curr->symbol_table;
        Symbol *sym = hashTableLookup(table, loweredName);
        if (sym) {
            return resolveSymbolAlias(sym);
        }
    }
    return NULL;
}

Symbol *resolveProcedureSymbolInScope(const char *name, AST *referenceNode, AST *globalProgramNode) {
    if (!name) {
        return NULL;
    }

    char lowered[MAX_SYMBOL_LENGTH];
    strncpy(lowered, name, sizeof(lowered) - 1);
    lowered[sizeof(lowered) - 1] = '\0';
    toLowerString(lowered);

    Symbol *sym = lookupProcedure(lowered);
    /* Pascal: `f(1)` where f is a unit's variable calls what f holds, and f's type has the parameters and the result. */
    if (!sym && !frontendIsPascal()) {
        sym = lookupGlobalSymbol(lowered);
    }
    if (sym) {
        return resolveSymbolAlias(sym);
    }
    /* A routine of the Pascal unit being read: entered as unit.name until the unit is linked. */
    const char *unit = compilerCurrentUnitName();
    if (unit && frontendIsPascal() && !strchr(lowered, '.')) {
        char qualified[MAX_SYMBOL_LENGTH * 2 + 2];
        snprintf(qualified, sizeof(qualified), "%s.%s", unit, lowered);
        toLowerString(qualified);
        sym = lookupProcedure(qualified);
        if (sym) return resolveSymbolAlias(sym);
    }

    sym = lookupProcedureInAncestors(lowered, referenceNode);
    if (!sym && globalProgramNode) {
        sym = lookupProcedureInAncestors(lowered, globalProgramNode);
    }
    if (!sym) {
        AST *decl = findStaticDeclarationInAST(name, referenceNode, globalProgramNode);
        if (decl) {
            sym = lookupProcedureInAncestors(lowered, decl);
        }
    }
    return sym ? resolveSymbolAlias(sym) : NULL;
}

static VarType procPointerParamType(AST* param) {
    if (!param) {
        return TYPE_VOID;
    }
    if (param->type == AST_VAR_DECL) {
        if (param->type_def && param->type_def->var_type != TYPE_VOID) {
            return param->type_def->var_type;
        }
        if (param->right && param->right->var_type != TYPE_VOID) {
            return param->right->var_type;
        }
        return param->var_type;
    }
    return param->var_type;
}

static bool procPointerParamByRef(AST* param) {
    if (!param) {
        return false;
    }
    if (param->type == AST_VAR_DECL) {
        return param->by_ref != 0;
    }
    return param->by_ref != 0;
}

static bool compareProcPointerParams(AST* lhsParams, AST* rhsParams, const char* rhsName) {
    int lhsCount = lhsParams ? lhsParams->child_count : 0;
    int rhsCount = rhsParams ? rhsParams->child_count : 0;
    if (lhsCount != rhsCount) {
        if (rhsName) {
            fprintf(stderr,
                    "Type error: proc pointer arity mismatch for '%s' (expected %d, got %d).\n",
                    pscalPlainName(rhsName), lhsCount, rhsCount);
        } else {
            fprintf(stderr,
                    "Type error: proc pointer arity mismatch in assignment (expected %d, got %d).\n",
                    lhsCount, rhsCount);
        }
        pascal_semantic_error_count++;
        return false;
    }

    for (int i = 0; i < lhsCount; ++i) {
        AST* lhsParam = lhsParams ? lhsParams->children[i] : NULL;
        AST* rhsParam = rhsParams ? rhsParams->children[i] : NULL;
        if (!lhsParam || !rhsParam) {
            continue;
        }
        bool lhsByRef = procPointerParamByRef(lhsParam);
        bool rhsByRef = procPointerParamByRef(rhsParam);
        if (lhsByRef != rhsByRef) {
            const char* expected_conv = lhsByRef ? "VAR/OUT" : "value";
            const char* got_conv = rhsByRef ? "VAR/OUT" : "value";
            if (rhsName) {
                fprintf(stderr,
                        "Type error: proc pointer param %lld passing convention mismatch for '%s' (expected %s, got %s).\n",
                        (long long)i + 1, pscalPlainName(rhsName), expected_conv, got_conv);
            } else {
                fprintf(stderr,
                        "Type error: proc pointer param %lld passing convention mismatch in assignment (expected %s, got %s).\n",
                        (long long)i + 1, expected_conv, got_conv);
            }
            pascal_semantic_error_count++;
            return false;
        }
        VarType lhsType = procPointerParamType(lhsParam);
        VarType rhsType = procPointerParamType(rhsParam);
        if (lhsType != rhsType) {
            if (rhsName) {
                fprintf(stderr,
                        "Type error: proc pointer param %lld type mismatch for '%s' (expected %s, got %s).\n",
                        (long long)i + 1, pscalPlainName(rhsName),
                        varTypeToString(lhsType),
                        varTypeToString(rhsType));
            } else {
                fprintf(stderr,
                        "Type error: proc pointer param %lld type mismatch in assignment (expected %s, got %s).\n",
                        (long long)i + 1,
                        varTypeToString(lhsType),
                        varTypeToString(rhsType));
            }
            pascal_semantic_error_count++;
            return false;
        }
    }
    return true;
}

/* `call` names a function whose result is a routine of procType's shape. */
static bool pascalFunctionReturnsRoutineFor(AST* call, AST* procType, AST* root) {
    Symbol* fs = resolveProcedureSymbolInScope(call->token->value, call, root);
    if (!fs || !fs->type_def || fs->type_def->type != AST_FUNCTION_DECL || !fs->type_def->right) return false;
    AST* rt = resolveTypeAlias(fs->type_def->right);
    return rt && rt->type == AST_PROC_PTR_TYPE && (rt == procType || procPtrTypesHaveSameShape(rt, procType));
}

static bool verifyProcPointerAgainstDecl(AST* lhsProcPtr, AST* decl, const char* procName, bool emitError) {
    if (!lhsProcPtr || lhsProcPtr->type != AST_PROC_PTR_TYPE || !decl) {
        return true;
    }

    AST* lhsParams = (lhsProcPtr->child_count > 0) ? lhsProcPtr->children[0] : NULL;
    int lhsCount = lhsParams ? lhsParams->child_count : 0;
    int declCount = decl->child_count;
    if (lhsCount != declCount) {
        if (emitError) {
            fprintf(stderr,
                    "Type error: proc pointer arity mismatch for '%s' (expected %d, got %d).\n",
                    pscalPlainName(procName), lhsCount, declCount);
            pascal_semantic_error_count++;
        }
        return false;
    }

    for (int i = 0; i < declCount; ++i) {
        AST* lhsParam = lhsParams ? lhsParams->children[i] : NULL;
        AST* declParam = decl->children[i];
        if (!lhsParam || !declParam) {
            continue;
        }
        bool lhsByRef = procPointerParamByRef(lhsParam);
        bool declByRef = procPointerParamByRef(declParam);
        if (lhsByRef != declByRef) {
            if (emitError) {
                fprintf(stderr,
                        "Type error: proc pointer param %lld passing convention mismatch for '%s' (expected %s, got %s).\n",
                        (long long)i + 1, pscalPlainName(procName),
                        lhsByRef ? "VAR/OUT" : "value",
                        declByRef ? "VAR/OUT" : "value");
                pascal_semantic_error_count++;
            }
            return false;
        }
        VarType lhsType = procPointerParamType(lhsParam);
        VarType declType = procPointerParamType(declParam);
        if (lhsType != declType) {
            if (emitError) {
                fprintf(stderr,
                        "Type error: proc pointer param %lld type mismatch for '%s' (expected %s, got %s).\n",
                        (long long)i + 1, pscalPlainName(procName),
                        varTypeToString(lhsType),
                        varTypeToString(declType));
                pascal_semantic_error_count++;
            }
            return false;
        }
    }

    AST* lhsRet = lhsProcPtr->right;
    AST* declRet = decl->right;
    VarType lhsRetType = lhsRet ? lhsRet->var_type : TYPE_VOID;
    VarType declRetType = declRet ? declRet->var_type : TYPE_VOID;
    if (lhsRetType != declRetType) {
        if (emitError) {
            fprintf(stderr,
                    "Type error: proc pointer return type mismatch for '%s' (expected %s, got %s).\n",
                    pscalPlainName(procName),
                    varTypeToString(lhsRetType),
                    varTypeToString(declRetType));
            pascal_semantic_error_count++;
        }
        return false;
    }
    return true;
}

static bool verifyProcPointerTypesCompatible(AST* lhsProcPtr, AST* rhsProcPtr) {
    if (!lhsProcPtr || lhsProcPtr->type != AST_PROC_PTR_TYPE ||
        !rhsProcPtr || rhsProcPtr->type != AST_PROC_PTR_TYPE) {
        return true;
    }

    AST* lhsParams = (lhsProcPtr->child_count > 0) ? lhsProcPtr->children[0] : NULL;
    AST* rhsParams = (rhsProcPtr->child_count > 0) ? rhsProcPtr->children[0] : NULL;
    if (!compareProcPointerParams(lhsParams, rhsParams, NULL)) {
        return false;
    }

    AST* lhsRet = lhsProcPtr->right;
    AST* rhsRet = rhsProcPtr->right;
    VarType lhsRetType = lhsRet ? lhsRet->var_type : TYPE_VOID;
    VarType rhsRetType = rhsRet ? rhsRet->var_type : TYPE_VOID;
    if (lhsRetType != rhsRetType) {
        fprintf(stderr,
                "Type error: proc pointer return type mismatch in assignment (expected %s, got %s).\n",
                varTypeToString(lhsRetType),
                varTypeToString(rhsRetType));
        pascal_semantic_error_count++;
        return false;
    }

    return true;
}

static PSCAL_THREAD_LOCAL unsigned routineChanges;
unsigned astRoutineChanges(void) { return routineChanges; }

AST *newASTNode(ASTNodeType type, Token *token) {
    // Zeroed, so that a field added to the struct starts out false, 0 or NULL without a line here.
    AST *node = calloc(1, sizeof(AST));
    if (!node) { fprintf(stderr, "Memory allocation error in new_ast_node\n"); EXIT_FAILURE_HANDLER(); }

    // Ensure token is copied correctly, handling NULL
    node->token = token ? copyToken(token) : NULL;
    if (token && !node->token) { // Check if copyToken failed
        fprintf(stderr, "Memory allocation error copying token in newASTNode\n");
        free(node); // Free the partially allocated node
        EXIT_FAILURE_HANDLER();
    }

    node->type = type;
    if (type == AST_FUNCTION_DECL || type == AST_PROCEDURE_DECL) routineChanges++;
    setTypeAST(node, TYPE_VOID);
    node->depth = 1;
    node->pas_checks = pscalLexerNodeChecks();

    return node;
}

AST *newThreadSpawn(AST *call) {
    AST *node = newASTNode(AST_THREAD_SPAWN, NULL);
    setLeft(node, call);
    return node;
}

AST *newThreadJoin(AST *expr) {
    AST *node = newASTNode(AST_THREAD_JOIN, NULL);
    setLeft(node, expr);
    return node;
}

AST *newLabelDeclaration(Token *labelToken) {
    return newASTNode(AST_LABEL_DECL, labelToken);
}

AST *newLabelStatement(Token *labelToken, AST *statement) {
    AST *node = newASTNode(AST_LABEL, labelToken);
    if (statement && statement->type != AST_NOOP) {
        setLeft(node, statement);
    } else if (statement) {
        freeAST(statement);
    }
    return node;
}

AST *newGotoStatement(Token *labelToken) {
    return newASTNode(AST_GOTO, labelToken);
}

#ifdef DEBUG
#define MAX_DEBUG_DEPTH 50
void debugAST(AST *node, int indent) {
    if (!node || astNoRoomFor(node)) return;
    if (indent > MAX_DEBUG_DEPTH) {
        for (int i = 0; i < indent; i++) printf("  ");
        printf("... (Max recursion depth %d reached in debugAST)\n", MAX_DEBUG_DEPTH);
        return;
    }
    for (int i = 0; i < indent; i++) printf("  ");
    printf("Node(type=%s", astTypeToString(node->type));
    if (node->token && node->token->value)
        printf(", token=\"%s\"", node->token->value);
    printf(", var_type=%s", varTypeToString(node->var_type));
    printf(")\n");

    if (node->left) {
        for (int i = 0; i < indent+1; i++) { printf("  "); }
        printf("Left:\n");
        debugAST(node->left, indent + 2);
    }
    if (node->right) {
        for (int i = 0; i < indent+1; i++) { printf("  "); }
        printf("Right:\n");
        debugAST(node->right, indent + 2);
    }
    if (node->extra) {
        for (int i = 0; i < indent+1; i++) { printf("  "); }
        printf("Extra:\n");
        debugAST(node->extra, indent + 2);
    }
    if (node->children && node->child_count > 0) {
        for (int i = 0; i < indent+1; i++) { printf("  "); }
        printf("Children (%d):\n", node->child_count);
        for (int i = astOwnLeft(node) == node->left ? 0 : 1; i < node->child_count; i++) {
            debugAST(node->children[i], indent + 2);
        }
    }
}
#endif // DEBUG

static PSCAL_THREAD_LOCAL int gTooDeepLine = 0;

static int astLine(const AST *node) {
    return node && node->token && node->token->line > 0 ? node->token->line : 0;
}

void astForgetTooDeep(void) { gTooDeepLine = 0; }

void astNoteTooDeep(int line) {
    if (!gTooDeepLine) gTooDeepLine = line > 0 ? line : 1;
}

bool astHadNoRoomFor(const AST *node) {
    astNoteTooDeep(astLine(node));
    return true;
}

int astTooDeepLine(AST *root) {
    if (gTooDeepLine || !root) return gTooDeepLine;
    int most = pscalTreeDepthLimit() / 2;
    if (root->depth <= most) return 0;
    /* Down the deepest way to the level that is one too many, or the first one below it that has a line
     * when none has so far. */
    int line = 0;
    for (AST *node = root; node && (most >= 0 || !line); most--) {
        if (astLine(node)) line = astLine(node);
        AST *deepest = node->left;
        if (node->right && node->type != AST_TYPE_REFERENCE && (!deepest || node->right->depth > deepest->depth)) deepest = node->right;
        if (node->extra && (!deepest || node->extra->depth > deepest->depth)) deepest = node->extra;
        for (int i = 0; i < node->child_count; i++) {
            AST *child = node->children[i];
            if (child && (!deepest || child->depth > deepest->depth)) deepest = child;
        }
        node = deepest;
    }
    return line;
}

/* True when `parent` may take `child`: parent and what it hangs from are then as deep as that makes
 * them. A tree is built from its leaves up, so the loop goes round once for nearly every node. */
static bool astMayTake(AST *parent, const AST *child) {
    if (!child) return true;
    int below = child->depth, limit = pscalTreeDepthLimit();
    for (AST *up = parent; up && up->depth <= below; up = up->parent) {
        if (below >= limit) {
            astNoteTooDeep(astLine(child));
            return false;
        }
        up->depth = ++below;
    }
    return true;
}

void astTakeDepth(AST *to, const AST *from) {
    if (to && from && to->depth < from->depth) to->depth = from->depth;
}

typedef struct AstDeclIndex {
    AST **children; /* What the list was when this was made, and with what addChild has added since */
    int count;
    int entered;     /* How many of the children have their names in the index */
    NameIndex names;
    int *at;         /* The place of each name in the list */
    int at_capacity;
    int *any; /* Places that can hold any name (modules), from the first to the last */
    int any_count, any_capacity;
} AstDeclIndex;

static bool declIndexIsCurrent(const AST *list) {
    const AstDeclIndex *index = list->decl_index;
    return index && index->children == list->children && index->count == list->child_count;
}

void addChild(AST *parent, AST *child) {
    if (!parent) {
        return;
    }
    if (!astMayTake(parent, child)) return;
    bool indexed = declIndexIsCurrent(parent);

    if (parent->child_capacity == 0) {
        parent->child_capacity = 4;
        parent->children = malloc(sizeof(AST*) * parent->child_capacity);
        if (!parent->children) { fprintf(stderr, "Memory allocation error in addChild\n"); EXIT_FAILURE_HANDLER(); }
        for (int i = 0; i < parent->child_capacity; ++i) parent->children[i] = NULL;
    } else if (parent->child_count >= parent->child_capacity) {
        int old_capacity = parent->child_capacity;
        parent->child_capacity *= 2;
        parent->children = realloc(parent->children, sizeof(AST*) * parent->child_capacity);
        if (!parent->children) { fprintf(stderr, "Memory allocation error in addChild (realloc)\n"); EXIT_FAILURE_HANDLER(); }
        for (int i = old_capacity; i < parent->child_capacity; ++i) parent->children[i] = NULL;
    }

    /* A name added to a declaration that stands in a list already. */
    if (parent->parent && (parent->type == AST_VAR_DECL || parent->type == AST_COMPOUND)) astListChanged(parent);
    if (child) {
        child->slot = parent->child_count;
        child->parent = parent;
    }
    parent->children[parent->child_count++] = child;
    if (indexed && parent->decl_index) { /* Its names enter the index with the next lookup */
        parent->decl_index->children = parent->children;
        parent->decl_index->count = parent->child_count;
    }
}

/* Lists shorter than this are walked. */
#define DECL_INDEX_FROM 24

static void freeDeclIndex(AST *list) {
    AstDeclIndex *index = list->decl_index;
    if (!index) return;
    list->decl_index = NULL;
    nameIndexFree(&index->names);
    free(index->at);
    free(index->any);
    free(index);
}

/* Also for a declaration in a list: the list is that of the nearest compound that isn't itself a
 * group of variables (int a, b;), which is a child of one. */
void astListChanged(AST *list) {
    while (list) {
        if (list->decl_index) freeDeclIndex(list);
        bool part = list->type == AST_VAR_DECL ||
                    (list->type == AST_COMPOUND && list->token && list->token->type == TOKEN_VAR);
        if (!part) return;
        list = list->parent;
    }
}

static bool mayDeclare(const AST *node) {
    return node && (node->type == AST_VAR_DECL || node->type == AST_CONST_DECL || node->type == AST_FUNCTION_DECL ||
                    node->type == AST_PROCEDURE_DECL || node->type == AST_MODULE ||
                    (node->type == AST_COMPOUND && node->token && node->token->type == TOKEN_VAR));
}

/* The child that was there may be freed already. If the index has its names, they lead to this place for nothing. */
void astPutChild(AST *list, int at, AST *child) {
    if (list->decl_index && mayDeclare(child)) freeDeclIndex(list);
    list->children[at] = child;
    if (child) child->slot = at;
}

int astSlotInParent(AST *node) {
    AST *parent = node ? node->parent : NULL;
    if (!parent) return -1;
    if (node->slot >= 0 && node->slot < parent->child_count && parent->children[node->slot] == node) return node->slot;
    for (int i = 0; i < parent->child_count; i++) {
        if (parent->children[i] == node) return node->slot = i;
    }
    return -1;
}

static bool growPlaces(int **places, int count, int *capacity) {
    if (count < *capacity) return true;
    int wider = *capacity ? *capacity * 2 : 64;
    int *grown = realloc(*places, (size_t)wider * sizeof(int));
    if (!grown) return false;
    *places = grown;
    *capacity = wider;
    return true;
}

static bool indexName(AstDeclIndex *index, const Token *token, int at) {
    if (!token || !token->value) return true;
    if (!growPlaces(&index->at, index->names.count, &index->at_capacity)) return false;
    index->at[index->names.count] = at;
    return nameIndexAdd(&index->names, token->value, strlen(token->value));
}

static bool indexAny(AstDeclIndex *index, int at) {
    if (index->any_count && index->any[index->any_count - 1] == at) return true;
    if (!growPlaces(&index->any, index->any_count, &index->any_capacity)) return false;
    index->any[index->any_count++] = at;
    return true;
}

/* The names that the child `node` at `at` declares; false without memory. */
static bool indexDeclaration(AstDeclIndex *index, AST *node, int at) {
    if (!node) return true;
    switch (node->type) {
        case AST_VAR_DECL:
            for (int i = 0; i < node->child_count; i++) {
                AST *name = node->children[i];
                if (name && name->type == AST_ASSIGN) name = name->left;
                if (name && name->type == AST_VARIABLE && !indexName(index, name->token, at)) return false;
            }
            return true;
        case AST_CONST_DECL:
        case AST_FUNCTION_DECL:
        case AST_PROCEDURE_DECL:
            return indexName(index, node->token, at);
        case AST_MODULE:
            return indexAny(index, at);
        case AST_COMPOUND:
            if (!node->token || node->token->type != TOKEN_VAR) return true;
            if (astNoRoomFor(node)) return indexAny(index, at);
            for (int i = 0; i < node->child_count; i++) {
                if (!indexDeclaration(index, node->children[i], at)) return false;
            }
            return true;
        default:
            return true;
    }
}

/* The index of a long list as it is now; NULL for a short one, or without memory. */
static AstDeclIndex *declIndexOf(AST *list) {
    AstDeclIndex *index = list->decl_index;
    if (!declIndexIsCurrent(list)) {
        freeDeclIndex(list);
        if (list->child_count < DECL_INDEX_FROM) return NULL;
        index = calloc(1, sizeof(AstDeclIndex));
        if (!index) return NULL;
        list->decl_index = index;
        index->children = list->children;
        index->count = list->child_count;
    }
    for (; index->entered < index->count; index->entered++) {
        if (!indexDeclaration(index, list->children[index->entered], index->entered)) {
            freeDeclIndex(list);
            return NULL;
        }
    }
    return index;
}

#ifdef PSCAL_CHECK_DECL_INDEX
static bool declaresName(AST *node, const char *name) {
    AstDeclIndex one = {0};
    indexDeclaration(&one, node, 0);
    bool found = one.any_count || nameIndexNewest(&one.names, name, strlen(name)) >= 0;
    nameIndexFree(&one.names);
    free(one.at);
    free(one.any);
    return found;
}
#endif

int astNextDeclaring(AST *list, const char *name, int from) {
    AstDeclIndex *index = declIndexOf(list);
    if (!index) return from;
    int found = list->child_count;
    for (int i = nameIndexNewest(&index->names, name, strlen(name)); i >= 0; i = nameIndexOlder(&index->names, i)) {
        if (index->at[i] < from) break;
        found = index->at[i];
    }
    int low = 0, high = index->any_count; /* How many of the places for any name are before `from` */
    while (low < high) {
        int middle = low + (high - low) / 2;
        if (index->any[middle] < from) low = middle + 1; else high = middle;
    }
    if (low < index->any_count && index->any[low] < found) found = index->any[low];
#ifdef PSCAL_CHECK_DECL_INDEX
    for (int i = from; i < found; i++) {
        if (!declaresName(list->children[i], name)) continue;
        fprintf(stderr, "the index of a list with %d entries misses '%s' at %d\n", list->child_count, name, i);
        abort();
    }
#endif
    return found;
}

void setLeft(AST *parent, AST *child) {
    if (!parent || !astMayTake(parent, child)) return;
    parent->left = child;
    if (child) {
#ifdef DEBUG
        fprintf(stderr, "[setLeft] Parent: %p (Type: %s), Child: %p (Type: %s). Setting child->parent to %p.\n",
                (void*)parent, astTypeToString(parent->type),
                (void*)child, astTypeToString(child->type),
                (void*)parent);
        fflush(stderr);
#endif
        child->parent = parent;
    }
}

void setRight(AST *parent, AST *child) {
    if (!parent || !astMayTake(parent, child)) return;
    parent->right = child;
    if (child) {
#ifdef DEBUG
        fprintf(stderr, "[setRight] Parent: %p (Type: %s), Child: %p (Type: %s). Setting child->parent to %p.\n",
                (void*)parent, astTypeToString(parent->type),
                (void*)child, astTypeToString(child->type),
                (void*)parent);
        fflush(stderr);
#endif
        child->parent = parent;
    }
}
void setExtra(AST *parent, AST *child) {
    if (!parent || !astMayTake(parent, child)) return;
    parent->extra = child;
    if (child) child->parent = parent;
}

void freeAST(AST *node) {
    if (!node) return;

    /* node->freed is the double-free guard. It is set below BEFORE recursing
     * into the children and the node is not free()d until the very end, so a
     * node revisited during its own walk -- a cycle, or a subtree reachable by
     * two paths within one tree -- reads a still-live flag here and bails.
     *
     * This used to be backed by a file-static list of every address ever
     * freed, scanned linearly on entry. That made teardown quadratic, never
     * released the list, and -- the real defect -- silently refused to free a
     * NEW node that malloc happened to place at a recycled address. Its one
     * unique capability was catching a freeAST() call on an already-free()d
     * pointer, which the in-node flag cannot do; that is a genuine double free
     * and should crash rather than be absorbed by an address compare. */
    /* Without room to go on, a tree that is too deep to compile stays allocated. */
    if (node->freed || pscalStackLow()) {
        return;
    }
    if (isNodeInTypeTable(node)) {
        /* The shared type registry still owns this node. Only
         * freeTypeTableASTNodes() may release it, and it unlinks the entry
         * first so this guard no longer matches.
         *
         * Return WITHOUT marking the node freed. Stray callers do hit this
         * path -- insertType() on a redefinition, and the freeAST(sym->type_def)
         * calls in every frontend when a symbol's type_def aliases a table node
         * rather than owning a copy. Stamping node->freed here would make the
         * eventual teardown free a silent no-op via the node->freed check
         * above, which is exactly how every user-defined type's definition AST
         * used to leak. */
        return;
    }

    node->freed = true;
    if (node->type == AST_FUNCTION_DECL || node->type == AST_PROCEDURE_DECL) routineChanges++;

    bool skip_left_free = (node->type == AST_TYPE_DECL);
    bool skip_right_free = (node->type == AST_TYPE_REFERENCE);

    /* A node's edge set can name the SAME pointer twice, so remember what the
     * single edges pointed at and release each distinct pointer exactly once.
     *
     * The case that occurs is a lowered method call: `recv.m(a)` becomes
     * AST_PROCEDURE_CALL(token=m, left=recv, children=[recv, a]) -- the
     * compiler reads the receiver from `left` to pick the method and from
     * `children[0]` as the implicit first argument. Both rea's parser.c and
     * aether's ast_parser.c build it that way (`setLeft(call, recv);
     * addChild(call, recv);`). Walking left and then children therefore
     * reached the receiver twice and freed it twice. */
    AST *left_edge = node->left;
    AST *right_edge = node->right;
    AST *extra_edge = node->extra;
    bool left_walked = false, right_walked = false, extra_walked = false;

    if (node->left) {
        if (!skip_left_free) { freeAST(node->left); left_walked = true; }
        node->left = NULL;
    }
    if (node->right) {
        if (!skip_right_free) { freeAST(node->right); right_walked = true; }
        node->right = NULL;
    }
    if (node->extra) {
        freeAST(node->extra);
        extra_walked = true;
        node->extra = NULL;
    }
    freeDeclIndex(node);
    if (node->children) {
        for (int i = 0; i < node->child_count; i++) {
            AST *child = node->children[i];
            node->children[i] = NULL;
            if (!child) continue;
            if ((left_walked && child == left_edge) ||
                (right_walked && child == right_edge) ||
                (extra_walked && child == extra_edge)) {
                continue;  /* already walked through the single edge above */
            }
            freeAST(child);
        }
        free(node->children);
        node->children = NULL;
        node->child_count = 0;
        node->child_capacity = 0;
    }

    if (node->type == AST_USES_CLAUSE && node->unit_list) {
        freeList(node->unit_list);
        node->unit_list = NULL;
    }
    if (node->type == AST_UNIT && node->symbol_table) {
        node->symbol_table = NULL; // Should be freed by freeUnitSymbolTable
    }

    if (node->token) {
        freeToken(node->token);
        node->token = NULL;
    }
    pscalRecordTypeLayoutDiscard(node);
    free(node);
}

void dumpASTFromRoot(AST *node) {
    printf("===== Dumping AST From Root START =====\n");
    if (!node) return;
    while (node->parent != NULL) {
        node = node->parent;
    }
    dumpAST(node, 0);
    printf("===== Dumping AST From Root END =====\n");
}

static void printIndent(int indent) { // Kept your original printIndent for textual dump
    for (int i = 0; i < indent; i++) {
        printf("  ");
    }
}

void dumpAST(AST *node, int indent) { // This is your original textual dump
    if (node == NULL || astNoRoomFor(node)) return;
    printIndent(indent);
    printf("Node(type=%s", astTypeToString(node->type));
    if (node->token && node->token->value)
        printf(", token=\"%s\"", node->token->value);
    printf(", var_type=%s", varTypeToString(node->var_type));
    printf(")\n");

    if (node->left) {
        printIndent(indent + 1);
        printf("Left:\n");
        dumpAST(node->left, indent + 2);
    }
    if (node->right) {
        printIndent(indent + 1);
        printf("Right:\n");
        dumpAST(node->right, indent + 2);
    }
    if (node->extra) {
        printIndent(indent + 1);
        printf("Extra:\n");
        dumpAST(node->extra, indent + 2);
    }
    if (node->children && node->child_count > 0) {
        printIndent(indent + 1);
        printf("Children (%d):\n", node->child_count);
        for (int i = 0; i < node->child_count; i++) {
            printIndent(indent + 2);
            if (i == 0 && node->children[0] == node->left) {
                printf("Child[0]: the left one\n");
                continue;
            }
            printf("Child[%d]:\n", i);
            dumpAST(node->children[i], indent + 3);
        }
    }
    printf("Node(type=%s", astTypeToString(node->type));
    if (node->token && node->token->value)
        printf(", token=\"%s\"", node->token->value);
    printf(", var_type=%s", varTypeToString(node->var_type));
    if (node->type == AST_BOOLEAN || node->type == AST_NUMBER || node->type == AST_ENUM_VALUE) { // Add AST_BOOLEAN here
        printf(", i_val=%d", node->i_val); // Print i_val for these types
    }
    printf(")\n");
}

void setTypeAST(AST *node, VarType type) {
    if (!node) {
        fprintf(stderr, "Internal error: setTypeAST called with NULL node.\n");
        return;
    }
    node->var_type = type;
}

static bool constDeclMatches(AST* node, const char* varName) {
    return node && node->type == AST_CONST_DECL &&
           node->token && node->token->value &&
           strcasecmp(node->token->value, varName) == 0;
}

static int declarationLine(AST* decl) {
    if (!decl) return 0;
    if (decl->token) return decl->token->line;
    if (decl->child_count > 0 && decl->children) {
        for (int i = 0; i < decl->child_count; i++) {
            AST* child = decl->children[i];
            if (!child) continue;
            if (child->token) return child->token->line;
            if (child->left && child->left->token) return child->left->token->line;
            if (child->right && child->right->token) return child->right->token->line;
        }
    }
    if (decl->left && decl->left->token) return decl->left->token->line;
    if (decl->right && decl->right->token) return decl->right->token->line;
    return 0;
}

static AST* matchVarDecl(AST* varDeclGroup, const char* varName);
static AST* matchSiblingDeclaration(AST* node, const char* varName);

AST* findDeclarationInScope(const char* varName, AST* currentScopeNode, AST* referenceNode) {
    if (!currentScopeNode || !varName || !referenceNode) return NULL;

    int referenceLine = 0;
    if (referenceNode->token) {
        referenceLine = referenceNode->token->line;
    }

    AST* node = referenceNode;
    if (node && node == currentScopeNode) {
        node = node->parent;
    }
    while (node && node != currentScopeNode) {
        AST* parent = node->parent;
        if (parent && parent->type == AST_COMPOUND) {
            int end = astSlotInParent(node);
            if (end < 0) end = parent->child_count;
            for (int i = astNextDeclaring(parent, varName, 0); i < end; i = astNextDeclaring(parent, varName, i + 1)) {
                AST* sibling = parent->children[i];
                if (!sibling) continue;
                AST* found = matchSiblingDeclaration(sibling, varName);
                if (found) {
                    return found;
                }
            }
        }
        node = parent;
    }

    if (currentScopeNode->type == AST_COMPOUND) {
        return NULL;
    }

    if (currentScopeNode->type != AST_PROCEDURE_DECL &&
        currentScopeNode->type != AST_FUNCTION_DECL) {
        return NULL;
    }

    bool scanningParameters = (referenceNode == currentScopeNode);
    for (int i = 0; i < currentScopeNode->child_count; i++) {
        AST* paramDeclGroup = currentScopeNode->children[i];
        if (!paramDeclGroup) continue;
        if (paramDeclGroup->type == AST_VAR_DECL) {
            AST* found = matchVarDecl(paramDeclGroup, varName);
            if (found) {
                if (!scanningParameters && referenceLine > 0) {
                    int declLine = declarationLine(paramDeclGroup);
                    if (pscalIsLineBelow(declLine, referenceLine)) continue;
                }
                return paramDeclGroup;
            }
        } else if (constDeclMatches(paramDeclGroup, varName)) {
            if (referenceLine > 0) {
                int declLine = declarationLine(paramDeclGroup);
                if (pscalIsLineBelow(declLine, referenceLine)) continue;
            }
            return paramDeclGroup;
        }
    }

    if (currentScopeNode->type == AST_FUNCTION_DECL) {
        // Pascal's implicit `result`; under Aether it is an ordinary name (D84).
        if (strcasecmp(currentScopeNode->token->value, varName) == 0 ||
            (strcasecmp("result", varName) == 0 && !frontendIsAether())) {
            return currentScopeNode;
        }
    }

    AST* blockNode = (currentScopeNode->type == AST_PROCEDURE_DECL)
                         ? currentScopeNode->right
                         : currentScopeNode->extra;
    if (blockNode && blockNode->type == AST_BLOCK && blockNode->child_count > 0) {
        AST* declarationsNode = blockNode->children[0];
        if (declarationsNode && declarationsNode->type == AST_COMPOUND) {
            for (int i = astNextDeclaring(declarationsNode, varName, 0); i < declarationsNode->child_count;
                 i = astNextDeclaring(declarationsNode, varName, i + 1)) {
                AST* varDeclGroup = declarationsNode->children[i];
                if (!varDeclGroup) continue;
                if (varDeclGroup->type == AST_VAR_DECL) {
                    AST* found = matchVarDecl(varDeclGroup, varName);
                    if (found) {
                        if (referenceLine > 0) {
                            int declLine = declarationLine(varDeclGroup);
                            if (pscalIsLineBelow(declLine, referenceLine)) continue;
                        }
                        return varDeclGroup;
                    }
                } else if (constDeclMatches(varDeclGroup, varName)) {
                    if (referenceLine > 0) {
                        int declLine = declarationLine(varDeclGroup);
                        if (pscalIsLineBelow(declLine, referenceLine)) continue;
                    }
                    return varDeclGroup;
                }
            }
        }
    }

    return NULL;
}

static AST* matchVarDecl(AST* varDeclGroup, const char* varName) {
    for (int j = 0; j < varDeclGroup->child_count; j++) {
        AST* varNameNode = varDeclGroup->children[j];
        if (!varNameNode) continue;
        if (varNameNode->type == AST_VARIABLE && varNameNode->token &&
            strcasecmp(varNameNode->token->value, varName) == 0) {
            return varDeclGroup;
        } else if (varNameNode->type == AST_ASSIGN && varNameNode->left &&
                   varNameNode->left->type == AST_VARIABLE &&
                   varNameNode->left->token &&
                   strcasecmp(varNameNode->left->token->value, varName) == 0) {
            return varDeclGroup;
        }
    }
    return NULL;
}

static AST* matchSiblingDeclaration(AST* node, const char* varName) {
    if (!node) {
        return NULL;
    }

    if (node->type == AST_VAR_DECL) {
        return matchVarDecl(node, varName);
    }

    if (constDeclMatches(node, varName)) {
        return node;
    }

    if (node->type == AST_COMPOUND && node->token && node->token->type == TOKEN_VAR && !astNoRoomFor(node)) {
        for (int i = 0; i < node->child_count; i++) {
            AST *child = node->children[i];
            if (!child) {
                continue;
            }
            AST *match = matchSiblingDeclaration(child, varName);
            if (match) {
                return match;
            }
        }
    }

    return NULL;
}

static AST* findInlineForDeclaration(const char* varName, AST* referenceNode) {
    AST* node = referenceNode;
    while (node) {
        AST* parent = node->parent;
        if (parent &&
            (parent->type == AST_FOR_TO || parent->type == AST_FOR_DOWNTO) &&
            parent->extra == node &&
            parent->child_count > 1) {
            AST* inlineDecl = parent->children[1];
            if (inlineDecl && inlineDecl->type == AST_VAR_DECL &&
                matchVarDecl(inlineDecl, varName)) {
                return inlineDecl;
            }
        }
        node = parent;
    }
    return NULL;
}

static AST* findStaticDeclarationInASTWithRef(const char* varName, AST* currentScopeNode, AST* referenceNode, AST* globalProgramNode) {
     if (!varName) return NULL;
     AST* foundDecl = NULL;

     int referenceLine = 0;
     if (referenceNode && referenceNode->token) {
         referenceLine = referenceNode->token->line;
     }

     // First, check for the identifier in the global symbol table. This will find enums.
     Symbol* sym = lookupGlobalSymbol(varName);
     if (sym) {
         // If a symbol is found, return its type definition AST node.
         // For enums, this correctly points back to the AST_ENUM_TYPE node.
         return sym->type_def;
     }

    // First, search within the current scope (procedure/function) where the
    // reference occurs. This finds parameters and locals declared in the
    // scope's declarations block.
    if (currentScopeNode) {
        // Quick path: directly scan the current scope's local declarations.
        if ((currentScopeNode->type == AST_PROCEDURE_DECL || currentScopeNode->type == AST_FUNCTION_DECL) &&
            currentScopeNode->right && currentScopeNode->right->type == AST_BLOCK &&
            currentScopeNode->right->child_count > 0) {
            AST* declarationsNode = currentScopeNode->right->children[0];
            if (declarationsNode && declarationsNode->type == AST_COMPOUND) {
                for (int i = astNextDeclaring(declarationsNode, varName, 0);
                     i < declarationsNode->child_count && !foundDecl; i = astNextDeclaring(declarationsNode, varName, i + 1)) {
                    AST* varDeclGroup = declarationsNode->children[i];
                    if (!varDeclGroup) continue;
                    if (varDeclGroup->type == AST_VAR_DECL) {
                        for (int j = 0; j < varDeclGroup->child_count; j++) {
                            AST* nameNode = varDeclGroup->children[j];
                            if (!nameNode) continue;
                            if ((nameNode->type == AST_VARIABLE && nameNode->token && nameNode->token->value &&
                                 strcasecmp(nameNode->token->value, varName) == 0) ||
                                (nameNode->type == AST_ASSIGN && nameNode->left && nameNode->left->type == AST_VARIABLE &&
                                 nameNode->left->token && nameNode->left->token->value &&
                                 strcasecmp(nameNode->left->token->value, varName) == 0)) {
                                foundDecl = varDeclGroup;
                                break;
                            }
                        }
                    } else if (constDeclMatches(varDeclGroup, varName)) {
                        foundDecl = varDeclGroup;
                    }
                }
            }
        }

        // Fallback to the general-purpose scope walk if still not found.
        if (!foundDecl) {
        foundDecl = findDeclarationInScope(varName, currentScopeNode, referenceNode ? referenceNode : currentScopeNode);
        }

        if (!foundDecl && referenceNode) {
            foundDecl = findInlineForDeclaration(varName, referenceNode);
        }

    }

    // As an additional fallback (handles languages where declarations and
    // statements are interleaved inside a single COMPOUND), walk up the
    // nearest COMPOUND ancestors of the reference node and scan earlier
    // siblings for a matching declaration. This also covers the main program
    // block, where currentScopeNode is NULL.
    if (!foundDecl && referenceNode) {
        AST* ancestor = referenceNode->parent;
        while (ancestor && ancestor != currentScopeNode) {
            if (ancestor->type == AST_COMPOUND) {
                /* Only the list that holds the reference itself ends there. */
                int end = ancestor == referenceNode->parent ? astSlotInParent(referenceNode) : -1;
                if (end < 0) end = ancestor->child_count;
                for (int i = astNextDeclaring(ancestor, varName, 0); i < end && !foundDecl;
                     i = astNextDeclaring(ancestor, varName, i + 1)) {
                    AST* sibling = ancestor->children[i];
                    if (!sibling) continue;
                    AST* m = matchSiblingDeclaration(sibling, varName);
                    if (m) {
                        if (referenceLine > 0) {
                            int declLine = declarationLine(m);
                            if (pscalIsLineBelow(declLine, referenceLine)) continue;
                        }
                        foundDecl = m;
                        break;
                    }
                }
            }
            if (foundDecl) break;
            ancestor = ancestor->parent;
        }
    }

    // If not found, walk outward and search enclosing procedure/function scopes.
    if (!foundDecl) {
        AST* parentScope = currentScopeNode ? currentScopeNode->parent : NULL;
        while (!foundDecl && parentScope) {
            if (parentScope->type == AST_PROCEDURE_DECL ||
                parentScope->type == AST_FUNCTION_DECL) {
                /* Measured from the reference: an enclosing routine's locals
                 * come after its own heading, so with the heading as the
                 * reference they were all taken as declared too late and an
                 * outer Int64 had no type (`Acc and $FF` was Boolean). */
                foundDecl = findDeclarationInScope(varName, parentScope,
                                                   referenceNode ? referenceNode : parentScope);
                if (foundDecl) break;
            }
            parentScope = parentScope->parent;
        }
    }

    if (!foundDecl && globalProgramNode && globalProgramNode->type == AST_PROGRAM) {
          if (globalProgramNode->right && globalProgramNode->right->type == AST_BLOCK && globalProgramNode->right->child_count > 0) {
              // Both halves of the program block hold global declarations. A
              // Pascal-style frontend puts them all in children[0]; a C-like one
              // leaves a variable declaration in children[1] among the statements,
              // because there its position relative to them is what the source
              // means. Either way the declaration is a global.
              for (int part = 0; part < 2 && part < globalProgramNode->right->child_count; part++) {
              AST* globalDeclarationsNode = globalProgramNode->right->children[part];
              if (globalDeclarationsNode && globalDeclarationsNode->type == AST_COMPOUND) {
                   for (int i = astNextDeclaring(globalDeclarationsNode, varName, 0); i < globalDeclarationsNode->child_count;
                        i = astNextDeclaring(globalDeclarationsNode, varName, i + 1)) {
                       AST* declGroup = globalDeclarationsNode->children[i];
                       if (declGroup && declGroup->type == AST_VAR_DECL) {
                           for (int j = 0; j < declGroup->child_count; j++) {
                               AST* varNameNode = declGroup->children[j];
                               if (varNameNode) {
                                   if (varNameNode->token && varNameNode->type == AST_VARIABLE &&
                                       strcasecmp(varNameNode->token->value, varName) == 0) {
                                       if (referenceLine <= 0 || !pscalIsLineBelow(declarationLine(declGroup), referenceLine)) {
                                           foundDecl = declGroup;
                                           goto found_static_decl;
                                       }
                                    } else if (varNameNode->type == AST_ASSIGN && varNameNode->left &&
                                                varNameNode->left->type == AST_VARIABLE && varNameNode->left->token &&
                                                strcasecmp(varNameNode->left->token->value, varName) == 0) {
                                       if (referenceLine <= 0 || !pscalIsLineBelow(declarationLine(declGroup), referenceLine)) {
                                           foundDecl = declGroup;
                                           goto found_static_decl;
                                       }
                                    }
                                }
                            }
                       }
                        else if (declGroup && declGroup->type == AST_CONST_DECL) {
                             if (declGroup->token && strcasecmp(declGroup->token->value, varName) == 0) {
                                  if (referenceLine <= 0 || !pscalIsLineBelow(declarationLine(declGroup), referenceLine)) {
                                      foundDecl = declGroup;
                                      goto found_static_decl;
                                  }
                             }
                       }
                   }
              }
              }
          }
     }
 found_static_decl:;
     return foundDecl;
}

// Backwards-compatible wrapper retained for existing call sites.
AST* findStaticDeclarationInAST(const char* varName, AST* currentScopeNode, AST* globalProgramNode) {
    return findStaticDeclarationInASTWithRef(varName, currentScopeNode, currentScopeNode, globalProgramNode);
}

/* Parameter count of a procedure type (its list's names, group by group). */
static int procPtrParamCount(AST* t) {
    int n = 0;
    AST* list = (t && t->child_count > 0) ? t->children[0] : NULL;
    for (int i = 0; list && i < list->child_count; i++) {
        AST* group = list->children[i];
        if (!group) continue;
        n += group->child_count > 0 ? group->child_count : 1;
    }
    return n;
}

/* True when two procedure types take as many parameters and give the same
 * kind of result (a function and a procedure never match). */
bool procPtrTypesHaveSameShape(AST* a, AST* b) {
    if (!a || !b) return true;
    if (procPtrParamCount(a) != procPtrParamCount(b)) return false;
    AST* ra = a->right ? resolveTypeAlias(a->right) : NULL;
    AST* rb = b->right ? resolveTypeAlias(b->right) : NULL;
    if ((ra == NULL) != (rb == NULL)) return false;
    if (ra && rb && ra->var_type != rb->var_type) return false;
    return true;
}

/* The program-level `var` declaration of name (not one inside a routine). */
static AST* pascalFindProgramVarDecl(AST* n, const char* name, int depth) {
    if (!n || astNoRoomFor(n) || !name || depth > 64) return NULL;
    if (n->type == AST_PROCEDURE_DECL || n->type == AST_FUNCTION_DECL) return NULL;
    if (n->type == AST_TYPE_DECL || n->type == AST_RECORD_TYPE) return NULL;   /* a record's fields are no variables */
    if (n->type == AST_CONST_DECL) return n->token && n->token->value && strcasecmp(n->token->value, name) == 0 ? n : NULL;
    if (n->type == AST_VAR_DECL) {
        for (int i = 0; i < n->child_count; i++) {
            AST* v = n->children[i];
            if (v && v->token && v->token->value && strcasecmp(v->token->value, name) == 0) return n;
        }
        return NULL;
    }
    /* The names of variables and constants stand among declarations only. */
    if (n->type != AST_COMPOUND && n->type != AST_UNIT && n->type != AST_PROGRAM && n->type != AST_BLOCK) return NULL;
    AST* r = pascalFindProgramVarDecl(astOwnLeft(n), name, depth + 1);
    if (!r) r = pascalFindProgramVarDecl(n->right, name, depth + 1);
    for (int i = 0; !r && i < n->child_count; i++) r = pascalFindProgramVarDecl(n->children[i], name, depth + 1);
    return r;
}

/* ---- Free Pascal's type helpers and format settings ---------------------
 * s.PadLeft(5), IntToStr(n).Trim, n.ToString, Integer.MaxValue and the like:
 * SysUtils' standard helpers for strings, integers, floats and Booleans are
 * calls of SysUtils routines (_HStr*, _HInt*, ...) with the receiver first.
 * Format and FormatFloat are given DefaultFormatSettings' separators and
 * currency fields through __pas_fmt_settings. */

static AST* phNewNode(ASTNodeType type, TokenType tt, const char* text, int line) {
    char lowered[MAX_SYMBOL_LENGTH];
    if (text && tt == TOKEN_IDENTIFIER) {
        /* Identifiers are lower case after parsing. */
        snprintf(lowered, sizeof(lowered), "%s", text);
        toLowerString(lowered);
        text = lowered;
    }
    Token* t = text ? newToken(tt, text, line, 0) : NULL;
    AST* n = newASTNode(type, t);
    if (t) freeToken(t);
    return n;
}

static int phLine(AST* n) {
    return (n && n->token) ? n->token->line : 0;
}

static bool phIsStringType(VarType t) {
    return t == TYPE_STRING || t == TYPE_UNICODE_STRING;
}

static bool phIsLvalue(AST* n) {
    return n && (n->type == AST_VARIABLE || n->type == AST_FIELD_ACCESS ||
                 n->type == AST_ARRAY_ACCESS || n->type == AST_DEREFERENCE);
}

/* The Pascal name of an integer receiver's type (byte, integer, int64, ...). */
static const char* phIntTypeName(AST* recv) {
    switch (recv->var_type) {
        case TYPE_INT8: return "shortint";
        case TYPE_UINT8: case TYPE_BYTE: return "byte";
        case TYPE_INT16: return "smallint";
        case TYPE_UINT16: case TYPE_WORD: return "word";
        case TYPE_UINT32: return "cardinal";
        case TYPE_INT64: return "int64";
        case TYPE_UINT64: return "qword";
        default: return "integer";
    }
}

static int phIntSize(AST* recv) {
    /* An integer literal has fpc's smallest type that holds it
     * (255.ToHexString is 'FF', a Byte's). */
    if (recv->type == AST_NUMBER && recv->token && recv->token->type == TOKEN_INTEGER_CONST &&
        recv->token->value) {
        long long v = strtoll(recv->token->value, NULL, 10);
        if (v >= -128 && v <= 255) return 1;
        if (v >= -32768 && v <= 65535) return 2;
        if (v >= -2147483648LL && v <= 4294967295LL) return 4;
        return 8;
    }
    switch (recv->var_type) {
        case TYPE_INT8: case TYPE_UINT8: case TYPE_BYTE: return 1;
        case TYPE_INT16: case TYPE_UINT16: case TYPE_WORD: return 2;
        case TYPE_INT64: case TYPE_UINT64: return 8;
        default: return 4;
    }
}

/* Appends a routine's default arguments to a call this pass made. */
static void phApplyDefaults(AST* call) {
    if (!call || !call->token || !call->token->value) return;
    Symbol* sym = resolveProcedureSymbolInScope(call->token->value, call, NULL);
    if (!sym) {
        char q[MAX_SYMBOL_LENGTH];
        snprintf(q, sizeof(q), "sysutils.%s", call->token->value);
        toLowerString(q);
        sym = lookupProcedure(q);
        if (sym) sym = resolveSymbolAlias(sym);
    }
    AST* decl = sym ? sym->type_def : NULL;
    if (!decl || (decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL)) return;
    /* [a, b] for an open-array parameter is an array constructor. */
    for (int i = 0; i < call->child_count && i < decl->child_count; i++) {
        AST* arg = call->children[i];
        AST* param = decl->children[i];
        if (!arg || arg->type != AST_SET || !param || param->type != AST_VAR_DECL) continue;
        AST* pt = param->right;
        /* `set of T` shares the ARRAY_TYPE node, marked TYPE_SET. */
        if (!pt || pt->type != AST_ARRAY_TYPE || pt->child_count != 0 || pt->var_type == TYPE_SET) continue;
        arg->type = AST_ARRAY_LITERAL;
        arg->var_type = TYPE_ARRAY;
    }
    for (int i = call->child_count; i < decl->child_count; i++) {
        AST* param = decl->children[i];
        if (!param || param->type != AST_VAR_DECL || !param->left) return;
        AST* arg = copyAST(param->left);
        if (!arg) return;
        addChild(call, arg);
    }
}

/* Makes `node` the call name(prefix..., old arguments...). */
static void phBecomeCall(AST* node, const char* name, AST** prefix, int nprefix, int drop_args) {
    int old = node->child_count;
    AST** oldc = node->children;
    int keep = old - drop_args;
    if (keep < 0) keep = 0;
    int total = nprefix + keep;
    AST** nc = total ? (AST**)calloc((size_t)total, sizeof(AST*)) : NULL;
    for (int i = 0; i < nprefix; i++) nc[i] = prefix[i];
    for (int i = 0; i < keep; i++) nc[nprefix + i] = oldc[i];
    for (int i = keep; i < old; i++) if (oldc[i]) freeAST(oldc[i]);
    free(oldc);
    node->children = nc;
    node->child_count = total;
    node->child_capacity = total;
    for (int i = 0; i < total; i++) if (nc[i]) nc[i]->parent = node;
    int line = phLine(node);
    char lowered[MAX_SYMBOL_LENGTH];
    snprintf(lowered, sizeof(lowered), "%s", name);
    toLowerString(lowered);
    Token* t = newToken(TOKEN_IDENTIFIER, lowered, line, 0);
    if (node->token) freeToken(node->token);
    node->token = t;
    node->type = AST_PROCEDURE_CALL;
    node->left = NULL;
    node->var_type = TYPE_VOID;
    node->type_def = NULL;
}

static AST* phTypeCall(const char* fn, const char* type_name, int line) {
    AST* c = phNewNode(AST_PROCEDURE_CALL, TOKEN_IDENTIFIER, fn, line);
    addChild(c, phNewNode(AST_VARIABLE, TOKEN_IDENTIFIER, type_name, line));
    return c;
}

/* Turns node into an expression of another node (copying its fields over). */
static void phReplaceWith(AST* node, AST* repl) {
    AST* parent = node->parent;
    for (int i = 0; i < node->child_count; i++) if (node->children[i]) freeAST(node->children[i]);
    free(node->children);
    if (node->left) freeAST(node->left);
    if (node->token) freeToken(node->token);
    node->type = repl->type;
    node->token = repl->token; repl->token = NULL;
    node->children = repl->children; repl->children = NULL;
    node->child_count = repl->child_count; repl->child_count = 0;
    node->child_capacity = repl->child_capacity; repl->child_capacity = 0;
    node->left = repl->left; repl->left = NULL;
    node->right = repl->right; repl->right = NULL;
    node->var_type = TYPE_VOID;
    node->type_def = NULL;
    for (int i = 0; i < node->child_count; i++) if (node->children[i]) node->children[i]->parent = node;
    if (node->left) node->left->parent = node;
    if (node->right) node->right->parent = node;
    node->parent = parent;
    freeAST(repl);
}

typedef struct { const char* method; int min_args, max_args; const char* fn; } PhMethod;

static const PhMethod kStringMethods[] = {
    {"length", 0, 0, "length"},
    {"toupper", 0, 0, "UpperCase"}, {"toupperinvariant", 0, 0, "UpperCase"},
    {"tolower", 0, 0, "LowerCase"}, {"tolowerinvariant", 0, 0, "LowerCase"},
    {"padleft", 1, 2, "_HStrPadLeft"}, {"padright", 1, 2, "_HStrPadRight"},
    {"contains", 1, 1, "_HStrContains"},
    {"startswith", 1, 2, "_HStrStartsWith"}, {"endswith", 1, 2, "_HStrEndsWith"},
    {"indexof", 1, 3, "_HStrIndexOf"}, {"lastindexof", 1, 3, "_HStrLastIndexOf"},
    {"indexofany", 1, 3, "_HStrIndexOfAny"}, {"lastindexofany", 1, 3, "_HStrLastIndexOfAny"},
    {"substring", 1, 2, "_HStrSubstring"},
    {"remove", 1, 2, "_HStrRemove"},
    {"isempty", 0, 0, "_HStrIsEmpty"},
    {"countchar", 1, 1, "_HStrCountChar"},
    {"quotedstring", 0, 1, "_HStrQuotedString"}, {"dequotedstring", 0, 1, "_HStrDeQuotedString"},
    {"equals", 1, 1, "_HStrEquals"}, {"compareto", 1, 1, "_HStrCompareTo"},
    {"tointeger", 0, 0, "StrToInt"}, {"toint64", 0, 0, "StrToInt64"},
    {"todouble", 0, 0, "StrToFloat"}, {"toextended", 0, 0, "StrToFloat"}, {"tosingle", 0, 0, "StrToFloat"},
    {"toboolean", 0, 0, "StrToBool"},
    {"tochararray", 0, 0, "_HStrToCharArray"},
    {"lastdelimiter", 1, 1, "_HStrLastDelimiter"},
    {NULL, 0, 0, NULL}
};

static const PhMethod* phFind(const PhMethod* table, const char* name) {
    for (const PhMethod* m = table; m->method; m++) {
        if (strcasecmp(m->method, name) == 0) return m;
    }
    return NULL;
}

static bool phArgIsStringArray(AST* a) {
    if (!a || (a->type != AST_SET && a->type != AST_ARRAY_LITERAL) || a->child_count == 0) return false;
    AST* e = a->children[0];
    return e && phIsStringType(e->var_type);
}

/* TStringSplitOptions.None / .ExcludeEmpty, before or after this pass
 * rewrote it into _HSplitOpt(n). */
static bool phIsSplitOption(AST* a) {
    if (!a) return false;
    if (a->type == AST_PROCEDURE_CALL && a->token && a->token->value &&
        strcasecmp(a->token->value, "_hsplitopt") == 0) return true;
    return a->type == AST_FIELD_ACCESS && a->left && a->left->type == AST_VARIABLE &&
           a->left->token && a->left->token->value &&
           strcasecmp(a->left->token->value, "tstringsplitoptions") == 0;
}

/* The standard type a name stands for, or TYPE_VOID. */
static VarType phBuiltinTypeName(const char* n) {
    static const struct { const char* name; VarType vt; } k[] = {
        {"string", TYPE_STRING}, {"ansistring", TYPE_STRING}, {"shortstring", TYPE_STRING},
        {"unicodestring", TYPE_STRING},
        {"integer", TYPE_INT32}, {"longint", TYPE_INT32}, {"cardinal", TYPE_UINT32},
        {"longword", TYPE_UINT32}, {"int64", TYPE_INT64}, {"qword", TYPE_UINT64},
        {"uint64", TYPE_UINT64}, {"byte", TYPE_BYTE}, {"shortint", TYPE_INT8},
        {"word", TYPE_WORD}, {"smallint", TYPE_INT16}, {"nativeint", TYPE_INT64},
        {"nativeuint", TYPE_UINT64},
        {"double", TYPE_DOUBLE}, {"real", TYPE_DOUBLE}, {"extended", TYPE_DOUBLE},
        {"single", TYPE_FLOAT},
        {NULL, TYPE_VOID}
    };
    for (int i = 0; n && k[i].name; i++) {
        if (strcasecmp(k[i].name, n) == 0) return k[i].vt;
    }
    return TYPE_VOID;
}

/* A static helper on a type name: string.Join, Integer.MaxValue, ... */
static bool phRewriteStatic(AST* node, AST* recv, const char* method, int nargs, AST* scope, AST* global) {
    const char* tn = recv->token->value;
    VarType vt = phBuiltinTypeName(tn);
    if (vt == TYPE_VOID) {
        AST* td = lookupType(tn);
        if (!td) return false;
        AST* rt = resolveTypeAlias(td);
        vt = rt ? rt->var_type : td->var_type;
    }
    int line = phLine(node);
    if (phIsStringType(vt) || strcasecmp(tn, "string") == 0 || strcasecmp(tn, "ansistring") == 0) {
        if (strcasecmp(method, "join") == 0 && nargs == 2) { phBecomeCall(node, "_HStrJoin", NULL, 0, 0); }
        else if (strcasecmp(method, "isnullorempty") == 0 && nargs == 1) { phBecomeCall(node, "_HStrIsEmpty", NULL, 0, 0); }
        else if (strcasecmp(method, "compare") == 0 && (nargs == 2 || nargs == 3)) { phBecomeCall(node, "_HStrCompare", NULL, 0, 0); }
        else if (strcasecmp(method, "empty") == 0 && nargs == 0) {
            AST* e = phNewNode(AST_STRING, TOKEN_STRING_CONST, "", line);
            e->var_type = TYPE_STRING;
            phReplaceWith(node, e);
            node->var_type = TYPE_STRING;
            return true;
        } else return false;
        phApplyDefaults(node);
        return true;
    }
    if (isIntegerFamilyType(vt) || vt == TYPE_DOUBLE || vt == TYPE_FLOAT || vt == TYPE_LONG_DOUBLE) {
        bool isint = isIntegerFamilyType(vt);
        if ((strcasecmp(method, "maxvalue") == 0 || strcasecmp(method, "minvalue") == 0) && nargs == 0) {
            if (isint) {
                phReplaceWith(node, phTypeCall(strcasecmp(method, "maxvalue") == 0 ? "high" : "low", tn, line));
            } else {
                bool sgl = vt == TYPE_FLOAT;
                const char* txt = strcasecmp(method, "maxvalue") == 0
                    ? (sgl ? "3.40282346638528859811704183484516925440e+38" : "1.7976931348623157081e+308")
                    : (sgl ? "-3.40282346638528859811704183484516925440e+38" : "-1.7976931348623157081e+308");
                AST* num = phNewNode(AST_NUMBER, TOKEN_REAL_CONST, txt[0] == '-' ? txt + 1 : txt, line);
                num->var_type = sgl ? TYPE_FLOAT : TYPE_DOUBLE;
                if (txt[0] == '-') {
                    AST* neg = phNewNode(AST_UNARY_OP, TOKEN_MINUS, "-", line);
                    setLeft(neg, num);
                    num = neg;
                }
                phReplaceWith(node, num);
            }
            annotateTypes(node, scope, global);
            return true;
        }
        if (strcasecmp(method, "size") == 0 && nargs == 0) {
            phReplaceWith(node, phTypeCall("sizeof", tn, line));
            annotateTypes(node, scope, global);
            return true;
        }
        if (isint && strcasecmp(method, "parse") == 0 && nargs == 1) {
            phBecomeCall(node, vt == TYPE_INT64 || vt == TYPE_UINT64 ? "StrToInt64" : "StrToInt", NULL, 0, 0);
            return true;
        }
        if (isint && strcasecmp(method, "tryparse") == 0 && nargs == 2) {
            phBecomeCall(node, vt == TYPE_INT64 || vt == TYPE_UINT64 ? "TryStrToInt64" : "TryStrToInt", NULL, 0, 0);
            return true;
        }
        if (!isint && strcasecmp(method, "parse") == 0 && nargs == 1) {
            phBecomeCall(node, "StrToFloat", NULL, 0, 0);
            phApplyDefaults(node);
            return true;
        }
        if (!isint && strcasecmp(method, "tryparse") == 0 && nargs == 2) {
            phBecomeCall(node, "TryStrToFloat", NULL, 0, 0);
            phApplyDefaults(node);
            return true;
        }
    }
    return false;
}

/* Math's InRange and EnsureRange with a real argument: Free Pascal's
 * Double forms (the unit's own take Int64). */
static void pascalRewriteRealOverload(AST* node) {
    if (!node->token || !node->token->value || node->left) return;
    const char* n = node->token->value;
    bool cmp = strcasecmp(n, "comparevalue") == 0;
    if (cmp ? (node->child_count < 2 || node->child_count > 3) : node->child_count != 3) return;
    const char* to = strcasecmp(n, "ensurerange") == 0 ? "_EnsureRangeF"
                   : strcasecmp(n, "inrange") == 0 ? "_InRangeF"
                   : cmp ? "_CompareValueF" : NULL;
    if (!to) return;
    Symbol* sym = resolveProcedureSymbolInScope(n, node, NULL);
    Symbol* mathSym = lookupProcedure(strcasecmp(n, "inrange") == 0 ? "math.inrange"
                                      : cmp ? "math.comparevalue" : "math.ensurerange");
    if (mathSym) mathSym = resolveSymbolAlias(mathSym);
    if (!sym || !mathSym || resolveSymbolAlias(sym) != mathSym) return;
    /* CompareValue(A, B, Delta) exists only for reals. */
    bool real = cmp && node->child_count == 3;
    for (int i = 0; i < node->child_count; i++) {
        AST* a = node->children[i];
        if (a && isRealType(a->var_type)) real = true;
    }
    if (!real) return;
    phBecomeCall(node, to, NULL, 0, 0);
    phApplyDefaults(node);
}

/* SysUtils' IntToHex with an Int64 argument: Free Pascal's Int64 overload,
 * whose negative values are 64-bit two's complement (the unit's IntToHex,
 * taking every integer, gives a LongInt's -1 as FFFFFFFF). */
static void pascalRewriteIntToHex64(AST* node) {
    if (!node->token || !node->token->value || node->left || node->child_count != 2) return;
    if (strcasecmp(node->token->value, "inttohex") != 0) return;
    AST* a = node->children[0];
    if (!a || a->var_type != TYPE_INT64) return;
    Symbol* sym = resolveProcedureSymbolInScope("inttohex", node, NULL);
    Symbol* own = lookupProcedure("sysutils.inttohex");
    if (!sym || !own || resolveSymbolAlias(sym) != resolveSymbolAlias(own)) return;
    if (!lookupProcedure("_inttohex64")) return;
    phBecomeCall(node, "_IntToHex64", NULL, 0, 0);
}

/* TypInfo's GetEnumName(TypeInfo(T), n) and GetEnumValue(TypeInfo(T), s)
 * for an enumeration T: the unit's _TIEnumName(Ord(n), Names) and
 * _TIEnumValue(s, Names), Names being T's value names as its declaration
 * spells them. PSCAL has no run-time type information to hand over. */
static void pascalRewriteTypInfo(AST* node) {
    if (!node->token || !node->token->value || node->left || node->child_count != 2) return;
    const char* n = node->token->value;
    bool isName = strcasecmp(n, "getenumname") == 0;
    if (!isName && strcasecmp(n, "getenumvalue") != 0) return;
    /* Without `uses TypInfo` the call stays as written, and is undefined. */
    if (!lookupProcedure(isName ? "_tienumname" : "_tienumvalue")) return;
    Symbol* sym = resolveProcedureSymbolInScope(n, node, NULL);
    if (sym) {
        Symbol* own = lookupProcedure(isName ? "typinfo.getenumname" : "typinfo.getenumvalue");
        if (!own || resolveSymbolAlias(sym) != resolveSymbolAlias(own)) return; /* the program's own */
    }
    AST* ti = node->children[0];
    if (!ti || ti->type != AST_PROCEDURE_CALL || !ti->token || !ti->token->value ||
        strcasecmp(ti->token->value, "typeinfo") != 0 || ti->child_count != 1 || !ti->children[0] ||
        !ti->children[0]->token || !ti->children[0]->token->value) return;
    AST* et = lookupType(ti->children[0]->token->value);
    for (int i = 0; et && i < 16; i++) {
        if (et->type == AST_TYPE_DECL && et->left) { et = et->left; continue; }
        if (et->type == AST_TYPE_REFERENCE && et->right) { et = et->right; continue; }
        if (et->type == AST_TYPE_REFERENCE && et->token && et->token->value) {
            AST* next = lookupType(et->token->value);
            if (next == et) break;
            et = next;
            continue;
        }
        break;
    }
    if (!et || et->type != AST_ENUM_TYPE) return;
    int line = phLine(node);
    AST* names = newASTNode(AST_ARRAY_LITERAL, NULL);
    names->var_type = TYPE_ARRAY;
    for (int i = 0; i < et->child_count; i++) {
        AST* v = et->children[i];
        const char* text = (v && v->token) ? (v->token->display ? v->token->display : v->token->value) : NULL;
        AST* lit = phNewNode(AST_STRING, TOKEN_STRING_CONST, text ? text : "", line);
        lit->var_type = TYPE_STRING;
        addChild(names, lit);
    }
    AST* arg = node->children[1];
    node->children[1] = NULL;
    AST* prefix[2];
    if (isName) {
        AST* ord = phNewNode(AST_PROCEDURE_CALL, TOKEN_IDENTIFIER, "ord", line);
        addChild(ord, arg);
        ord->var_type = TYPE_INT64;
        prefix[0] = ord;
    } else {
        prefix[0] = arg;
    }
    prefix[1] = names;
    phBecomeCall(node, isName ? "_TIEnumName" : "_TIEnumValue", prefix, 2, 2);
}

/* Free Pascal's Swap(X) function: the high and low halves of X exchanged
 * (the bytes of a Word or SmallInt, the words of a LongInt or LongWord, the
 * dwords of an Int64 or QWord), the result of X's type. PSCAL's Swap(A, B)
 * procedure keeps its two-argument form. */
static AST* phBin(TokenType tt, const char* op, AST* l, AST* r, int line) {
    AST* b = phNewNode(AST_BINARY_OP, tt, op, line);
    setLeft(b, l);
    setRight(b, r);
    return b;
}

static AST* phInt(long long v, int line) {
    char txt[32];
    snprintf(txt, sizeof(txt), "%lld", v);
    AST* n = phNewNode(AST_NUMBER, TOKEN_INTEGER_CONST, txt, line);
    n->var_type = TYPE_INT64;
    n->i_val = v;
    return n;
}

static bool pascalRewriteSwapFunction(AST* node, AST* scope, AST* root) {
    if (!node->token || !node->token->value || node->left || node->child_count != 1 ||
        strcasecmp(node->token->value, "swap") != 0) return false;
    AST* own = findStaticDeclarationInAST("swap", node, root);
    if (own && (own->type == AST_FUNCTION_DECL || own->type == AST_PROCEDURE_DECL)) return false;
    AST* x = node->children[0];
    if (!x) return false;
    const char* tname = NULL;
    int half = 0;
    switch (x->var_type) {
        case TYPE_WORD: case TYPE_UINT16: tname = "word"; half = 8; break;
        case TYPE_INT16: tname = "smallint"; half = 8; break;
        case TYPE_INT32: tname = "longint"; half = 16; break;
        case TYPE_UINT32: tname = "longword"; half = 16; break;
        case TYPE_INT64: tname = "int64"; half = 32; break;
        case TYPE_UINT64: tname = "qword"; half = 32; break;
        default: return false;
    }
    int line = phLine(node);
    long long mask = (1LL << half) - 1;
    node->children[0] = NULL;
    AST* x2 = copyAST(x);
    AST* lowUp = phBin(TOKEN_SHL, "shl", phBin(TOKEN_AND, "and", x, phInt(mask, line), line), phInt(half, line), line);
    AST* highDown = phBin(TOKEN_AND, "and", phBin(TOKEN_SHR, "shr", x2, phInt(half, line), line), phInt(mask, line), line);
    AST* both = phBin(TOKEN_OR, "or", lowUp, highDown, line);
    phBecomeCall(node, tname, &both, 1, 1);
    annotateTypes(node, scope, root);
    return true;
}

/* R.Fn(x) where Fn is a record field of a procedural type: a call through
 * the field's value, like Ops[i](x). The parser reads it as a call of Fn
 * with R as its receiver. */
static bool pascalRewriteProcFieldCall(AST* node, AST* scope, AST* root) {
    /* Pred(13) where the program's own variable Pred holds a function: a
     * call through the variable, which hides the built-in of that name. */
    if (!node->left && node->token && node->token->value && isBuiltin(node->token->value) &&
        !lookupProcedure(node->token->value)) {
        AST* decl = findStaticDeclarationInAST(node->token->value, node, root);
        AST* dt = (decl && decl->type == AST_VAR_DECL) ? resolveTypeAlias(decl->right) : NULL;
        if (dt && dt->type == AST_PROC_PTR_TYPE) {
            AST* callee = newASTNode(AST_VARIABLE, node->token);
            setLeft(node, callee);
            freeToken(node->token);
            node->token = NULL;
            annotateTypes(callee, scope, root);
            return true;
        }
        return false;
    }
    if (!node->left || !node->token || !node->token->value) return false;
    AST* recv = node->left;
    if (recv->var_type != TYPE_RECORD || !recv->type_def) return false;
    AST* fieldDecl = findRecordFieldDecl(recv->type_def, node->token->value);
    AST* ft = fieldDecl ? resolveTypeAlias(fieldDecl->right) : NULL;
    if (!ft || ft->type != AST_PROC_PTR_TYPE) return false;
    AST* fa = newASTNode(AST_FIELD_ACCESS, node->token);
    node->left = NULL;
    setLeft(fa, recv);
    setLeft(node, fa);
    freeToken(node->token);
    node->token = NULL;
    annotateTypes(fa, scope, root);
    return true;
}

/* An `array of const` parameter: the parser makes it an open array of
 * SysUtils' TVarRec. */
static bool phIsArrayOfConstParam(AST* param) {
    if (!param || param->type != AST_VAR_DECL) return false;
    AST* pt = param->right;
    if (!pt || pt->type != AST_ARRAY_TYPE || pt->child_count != 0 || !pt->right) return false;
    AST* et = pt->right;
    return et->token && et->token->value && strcasecmp(et->token->value, "tvarrec") == 0;
}

/* A string value's TVarRec kind: a ShortString (string[N], or `string`
 * under {$H-}) is vtString, any other vtAnsiString. */
static bool phIsShortStringExpr(AST* e) {
    if (!e || e->type == AST_STRING) return false;
    AST* t = e->type_def;
    for (int i = 0; t && i < 16; i++) {
        if (t->type == AST_TYPE_DECL && t->left) { t = t->left; continue; }
        if (t->type == AST_TYPE_REFERENCE && t->right) { t = t->right; continue; }
        break;
    }
    return t && t->type == AST_VARIABLE && t->var_type == TYPE_STRING && t->right != NULL;
}

/* An expression whose type is an array of Char with one dimension. In Pascal
 * it stands for the text it holds. */
static bool pascalIsCharArrayValue(AST* e) {
    AST* t = (e && e->var_type == TYPE_ARRAY && frontendIsPascal()) ? resolveTypeAlias(e->type_def) : NULL;
    if (t && t->type == AST_TYPE_DECL && t->left) t = resolveTypeAlias(t->left);
    if (!t || t->type != AST_ARRAY_TYPE || t->child_count > 1 || !t->right) return false;
    AST* element = resolveTypeAlias(t->right);
    return element && element->var_type == TYPE_CHAR;
}

/* The SysUtils constructor of the TVarRec for an argument, or NULL. */
static const char* phVarRecMaker(AST* e) {
    if (!e) return NULL;
    VarType vt = e->var_type;
    switch (vt) {
        case TYPE_BOOLEAN: return "_VRBool";
        case TYPE_CHAR: return "_VRChar";
        case TYPE_INT64: return "_VRInt64";
        case TYPE_UINT64: return "_VRQWord";
        case TYPE_CURRENCY: return "_VRCurr";
        case TYPE_ARRAY:
            if (pascalIsCharArrayValue(e)) return "_VRAnsi";
            break;
        case TYPE_STRING:
            if (e->type == AST_STRING && e->token && e->token->value && strlen(e->token->value) == 1) return "_VRChar";
            return phIsShortStringExpr(e) ? "_VRShort" : "_VRAnsi";
        case TYPE_POINTER: {
            AST* t = e->type_def ? resolveTypeAlias(e->type_def) : NULL;
            if (t && t->type == AST_POINTER_TYPE && t->right) {
                AST* base = resolveTypeAlias(t->right);
                if (base && (base->var_type == TYPE_CHAR ||
                             (base->token && base->token->value && strcasecmp(base->token->value, "char") == 0)))
                    return "_VRPChar";
            }
            return "_VRPtr";
        }
        case TYPE_NIL: return "_VRPtr";
        default: break;
    }
    if (isRealType(vt)) return "_VRExt";
    if (isIntegerFamilyType(vt)) {
        if (e->type == AST_NUMBER && e->token && e->token->value) {
            long long v = strtoll(e->token->value, NULL, e->token->type == TOKEN_HEX_CONST ? 16 : 10);
            if (v > 2147483647LL || v < -2147483647LL - 1) return "_VRInt64";
        }
        return "_VRInt";
    }
    return NULL;
}

/* f([a, b, c]) for an `array of const` parameter: each element becomes the
 * TVarRec Free Pascal passes for it. */
static void pascalWrapArrayOfConst(AST* node, AST* scope, AST* global) {
    if (!node->token || !node->token->value || node->left || node->child_count == 0) return;
    Symbol* sym = resolveProcedureSymbolInScope(node->token->value, node, NULL);
    if (sym) sym = resolveSymbolAlias(sym);
    AST* decl = sym ? sym->type_def : NULL;
    if (!decl || (decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL)) return;
    for (int i = 0; i < node->child_count && i < decl->child_count; i++) {
        AST* arg = node->children[i];
        if (!arg || (arg->type != AST_SET && arg->type != AST_ARRAY_LITERAL)) continue;
        if (!phIsArrayOfConstParam(decl->children[i])) continue;
        for (int j = 0; j < arg->child_count; j++) {
            AST* e = arg->children[j];
            if (!e) continue;
            if (e->type == AST_PROCEDURE_CALL && e->token && e->token->value &&
                strncasecmp(e->token->value, "_vr", 3) == 0) continue;
            if (e->var_type == TYPE_VOID || e->var_type == TYPE_UNKNOWN) annotateTypes(e, scope, global);
            if ((e->var_type == TYPE_VOID || e->var_type == TYPE_UNKNOWN) && e->type == AST_PROCEDURE_CALL &&
                e->token && e->token->value && e->child_count == 1 && e->children[0] &&
                (strcasecmp(e->token->value, "high") == 0 || strcasecmp(e->token->value, "low") == 0)) {
                /* High(Int64), Low(T): of the type T, or of an ordinal's own type */
                AST* a = e->children[0];
                VarType tv = (a->type == AST_VARIABLE && a->token && a->token->value)
                    ? phBuiltinTypeName(a->token->value) : TYPE_VOID;
                if (tv == TYPE_VOID && a->type == AST_VARIABLE && a->token && a->token->value) {
                    AST* td = resolveTypeAlias(lookupType(a->token->value));
                    if (td) tv = td->var_type;
                }
                if (tv == TYPE_VOID && a->var_type != TYPE_ARRAY && a->var_type != TYPE_STRING) tv = a->var_type;
                if (tv == TYPE_VOID || tv == TYPE_ARRAY || tv == TYPE_STRING) tv = TYPE_INT32;
                e->var_type = tv;
            }
            const char* mk = phVarRecMaker(e);
            if (!mk) {
                fprintf(stderr, "%s: Compiler error: this value can't be an element of an 'array of const' argument.\n", pscalLineName(phLine(e)));
                pascal_semantic_error_count++;
                continue;
            }
            AST* call = phNewNode(AST_PROCEDURE_CALL, TOKEN_IDENTIFIER, mk, phLine(e));
            addChild(call, e);
            arg->children[j] = call;
            call->parent = arg;
            annotateTypes(call, scope, global);
        }
        arg->type = AST_ARRAY_LITERAL;
        arg->var_type = TYPE_ARRAY;
    }
}

/* Rewrites a helper call; true when node changed. */
static bool pascalRewriteTypeHelper(AST* node, AST* scope, AST* global) {
    if (!frontendIsPascal()) return false;
    if (node->type != AST_FIELD_ACCESS && node->type != AST_PROCEDURE_CALL) return false;
    AST* recv = node->left;
    if (!recv || !node->token || !node->token->value) return false;
    const char* method = node->token->value;
    int nargs = node->type == AST_PROCEDURE_CALL ? node->child_count : 0;
    int line = phLine(node);
    if (node->type == AST_FIELD_ACCESS && phIsSplitOption(node) &&
        !findStaticDeclarationInAST(recv->token->value, recv, global)) {
        int opt = strcasecmp(method, "none") == 0 ? 0 : strcasecmp(method, "excludeempty") == 0 ? 1 : -1;
        if (opt < 0) return false;
        AST* num = phNewNode(AST_NUMBER, TOKEN_INTEGER_CONST, opt ? "1" : "0", line);
        num->var_type = TYPE_INT32;
        node->left = NULL;
        freeAST(recv);
        AST* pre[1] = { num };
        phBecomeCall(node, "_HSplitOpt", pre, 1, 0);
        return true;
    }
    if (recv->type == AST_VARIABLE && recv->token && recv->token->value &&
        /* a variable named like a type (a parameter `Word`) is the variable */
        !(recv->var_type != TYPE_VOID && recv->var_type != TYPE_UNKNOWN &&
          findStaticDeclarationInAST(recv->token->value, recv, global)) &&
        (phBuiltinTypeName(recv->token->value) != TYPE_VOID ||
         (lookupType(recv->token->value) &&
          (recv->var_type == TYPE_VOID || recv->var_type == TYPE_UNKNOWN || recv->type_def == lookupType(recv->token->value))))) {
        return phRewriteStatic(node, recv, method, nargs, scope, global);
    }
    VarType vt = recv->var_type;
    if (phIsStringType(vt) && node->type == AST_FIELD_ACCESS && strcasecmp(method, "chars") == 0) {
        /* s.Chars[i] is s[i + 1]: the helper's index counts from 0. */
        AST* parent = node->parent;
        if (!parent || parent->type != AST_ARRAY_ACCESS || parent->left != node || parent->child_count != 1) return false;
        AST* idx = parent->children[0];
        AST* plus = phNewNode(AST_BINARY_OP, TOKEN_PLUS, "+", line);
        AST* one = phNewNode(AST_NUMBER, TOKEN_INTEGER_CONST, "1", line);
        one->var_type = TYPE_INT32;
        idx->parent = NULL;
        setLeft(plus, idx);
        setRight(plus, one);
        parent->children[0] = plus;
        plus->parent = parent;
        annotateTypes(plus, scope, global);
        node->left = NULL;
        phReplaceWith(node, recv);
        annotateTypes(node, scope, global);
        return true;
    }
    if (phIsStringType(vt)) {
        if (strcasecmp(method, "trim") == 0 || strcasecmp(method, "trimleft") == 0 || strcasecmp(method, "trimright") == 0) {
            if (nargs > 1) return false;
            const char* fn = nargs == 0
                ? (strcasecmp(method, "trim") == 0 ? "Trim" : strcasecmp(method, "trimleft") == 0 ? "TrimLeft" : "TrimRight")
                : (strcasecmp(method, "trim") == 0 ? "_HStrTrimChars" : strcasecmp(method, "trimleft") == 0 ? "_HStrTrimLeftChars" : "_HStrTrimRightChars");
            AST* pre[1] = { recv };
            phBecomeCall(node, fn, pre, 1, 0);
            return true;
        }
        if (strcasecmp(method, "replace") == 0 && (nargs == 2 || nargs == 3)) {
            AST* pre[1] = { recv };
            phBecomeCall(node, nargs == 2 ? "_HStrReplace" : "StringReplace", pre, 1, 0);
            return true;
        }
        if (strcasecmp(method, "insert") == 0 && nargs == 2) {
            AST* pre[1] = { recv };
            phBecomeCall(node, phIsLvalue(recv) ? "_HStrInsert" : "_HStrInsertValue", pre, 1, 0);
            return true;
        }
        if (strcasecmp(method, "split") == 0 && nargs == 2 && phIsSplitOption(node->children[1])) {
            /* s.Split(seps, TStringSplitOptions.X) */
            AST* a = node->children[0];
            AST* opt = node->children[1];
            const char* fn = (a && (a->type == AST_SET || a->type == AST_ARRAY_LITERAL))
                ? (phArgIsStringArray(a) ? "_HStrSplitStrings" : "_HStrSplitChars") : "_HStrSplitOne";
            node->children[1] = NULL;
            node->child_count = 1;
            AST* pre[1] = { recv };
            phBecomeCall(node, fn, pre, 1, 0);
            phApplyDefaults(node);
            AST* inner = phNewNode(AST_PROCEDURE_CALL, TOKEN_IDENTIFIER, node->token->value, line);
            for (int i = 0; i < node->child_count; i++) addChild(inner, node->children[i]);
            free(node->children);
            node->children = NULL;
            node->child_count = 0;
            AST* pre2[2] = { inner, opt };
            phBecomeCall(node, "_HStrSplitDropEmpty", pre2, 2, 0);
            return true;
        }
        if (strcasecmp(method, "split") == 0 && nargs == 1) {
            AST* a = node->children[0];
            const char* fn = (a && (a->type == AST_SET || a->type == AST_ARRAY_LITERAL))
                ? (phArgIsStringArray(a) ? "_HStrSplitStrings" : "_HStrSplitChars") : "_HStrSplitOne";
            AST* pre[1] = { recv };
            phBecomeCall(node, fn, pre, 1, 0);
            return true;
        }
        const PhMethod* m = phFind(kStringMethods, method);
        if (!m || nargs < m->min_args || nargs > m->max_args) return false;
        AST* pre[1] = { recv };
        phBecomeCall(node, m->fn, pre, 1, 0);
        phApplyDefaults(node);
        return true;
    }
    if (isIntegerFamilyType(vt)) {
        AST* pre[2] = { recv, NULL };
        if (strcasecmp(method, "tostring") == 0 && nargs == 0) { phBecomeCall(node, "IntToStr", pre, 1, 0); return true; }
        if (strcasecmp(method, "tohexstring") == 0 && nargs <= 1) {
            if (nargs == 0) {
                char digits[8];
                snprintf(digits, sizeof(digits), "%d", phIntSize(recv) * 2);
                pre[1] = phNewNode(AST_NUMBER, TOKEN_INTEGER_CONST, digits, line);
                pre[1]->var_type = TYPE_INT32;
                phBecomeCall(node, "IntToHex", pre, 2, 0);
            } else {
                phBecomeCall(node, "IntToHex", pre, 1, 0);
            }
            return true;
        }
        if (strcasecmp(method, "toboolean") == 0 && nargs == 0) { phBecomeCall(node, "_HIntToBoolean", pre, 1, 0); return true; }
        if ((strcasecmp(method, "todouble") == 0 || strcasecmp(method, "toextended") == 0 || strcasecmp(method, "tosingle") == 0) && nargs == 0) {
            phBecomeCall(node, "_HIntToDouble", pre, 1, 0);
            return true;
        }
        if ((strcasecmp(method, "maxvalue") == 0 || strcasecmp(method, "minvalue") == 0 || strcasecmp(method, "size") == 0) && nargs == 0) {
            const char* tn = phIntTypeName(recv);
            freeAST(recv);
            node->left = NULL;
            phReplaceWith(node, phTypeCall(strcasecmp(method, "maxvalue") == 0 ? "high" : strcasecmp(method, "minvalue") == 0 ? "low" : "sizeof", tn, line));
            annotateTypes(node, scope, global);
            return true;
        }
        return false;
    }
    if (vt == TYPE_DOUBLE || vt == TYPE_FLOAT || vt == TYPE_LONG_DOUBLE) {
        AST* pre[1] = { recv };
        if (strcasecmp(method, "tostring") == 0 && nargs == 0) { phBecomeCall(node, vt == TYPE_FLOAT ? "_HSingleToString" : "FloatToStr", pre, 1, 0); phApplyDefaults(node); return true; }
        if (strcasecmp(method, "isnan") == 0 && nargs == 0) { phBecomeCall(node, "IsNaN", pre, 1, 0); return true; }
        if (strcasecmp(method, "isinfinity") == 0 && nargs == 0) { phBecomeCall(node, "IsInfinite", pre, 1, 0); return true; }
        if (strcasecmp(method, "ispositiveinfinity") == 0 && nargs == 0) { phBecomeCall(node, "_HFloatIsPosInf", pre, 1, 0); return true; }
        if (strcasecmp(method, "isnegativeinfinity") == 0 && nargs == 0) { phBecomeCall(node, "_HFloatIsNegInf", pre, 1, 0); return true; }
        return false;
    }
    if (vt == TYPE_BOOLEAN) {
        if (strcasecmp(method, "tostring") == 0 && nargs <= 1) {
            /* fpc 3.2.2's TBooleanHelper.ToString(B) gives BoolToStr(B):
             * the receiver only counts when there is no argument. */
            if (nargs == 1) {
                freeAST(recv);
                node->left = NULL;
                phBecomeCall(node, "BoolToStr", NULL, 0, 0);
            } else {
                AST* pre[1] = { recv };
                phBecomeCall(node, "BoolToStr", pre, 1, 0);
            }
            phApplyDefaults(node);
            return true;
        }
        if (strcasecmp(method, "tointeger") == 0 && nargs == 0) {
            AST* pre[1] = { recv };
            phBecomeCall(node, "ord", pre, 1, 0);
            return true;
        }
    }
    return false;
}

/* Is SysUtils' DefaultFormatSettings a program-wide variable here? */
static bool phHaveFormatSettings(void) {
    return lookupGlobalSymbol("defaultformatsettings") != NULL;
}

static AST* phField(AST* base, const char* field, int line) {
    AST* fa = phNewNode(AST_FIELD_ACCESS, TOKEN_IDENTIFIER, field, line);
    setLeft(fa, base);
    return fa;
}

/* Format(f, args[, FS]) and FormatFloat(f, x[, FS]): the format argument
 * becomes __pas_fmt_settings(<FS or DefaultFormatSettings fields>) + f. */
/* FloatToStr(x, FS), DateToStr(d, FS), ...: SysUtils takes the settings as a
 * PFormatSettings (nil for DefaultFormatSettings), so a TFormatSettings
 * argument is passed by its address. */
static void pascalAddressFormatSettingsArgs(AST* node) {
    bool any = false;
    for (int i = 0; i < node->child_count; i++) {
        if (node->children[i] && node->children[i]->var_type == TYPE_RECORD) any = true;
    }
    if (!any) return;
    Symbol* sym = resolveProcedureSymbolInScope(node->token->value, node, NULL);
    AST* decl = sym ? sym->type_def : NULL;
    if (!decl || (decl->type != AST_PROCEDURE_DECL && decl->type != AST_FUNCTION_DECL)) return;
    for (int i = 0; i < node->child_count && i < decl->child_count; i++) {
        AST* arg = node->children[i];
        AST* param = decl->children[i];
        if (!arg || arg->var_type != TYPE_RECORD || !param || param->type != AST_VAR_DECL) continue;
        AST* pt = param->right;
        if (!pt || !pt->token || !pt->token->value || strcasecmp(pt->token->value, "pformatsettings") != 0) continue;
        AST* addr = phNewNode(AST_ADDR_OF, TOKEN_AT, "@", phLine(node));
        arg->parent = NULL;
        setLeft(addr, arg);
        addr->var_type = TYPE_POINTER;
        addr->type_def = pt;
        node->children[i] = addr;
        addr->parent = node;
    }
}

static void pascalRewriteFormatSettings(AST* node, AST* scope, AST* global) {
    if (!frontendIsPascal() || node->type != AST_PROCEDURE_CALL || node->left || !node->token || !node->token->value) return;
    pascalAddressFormatSettingsArgs(node);
    const char* name = node->token->value;
    bool isFormat = strcasecmp(name, "format") == 0;
    bool isFormatFloat = strcasecmp(name, "formatfloat") == 0;
    if (!isFormat && !isFormatFloat) return;
    if (node->child_count < 2 || node->child_count > 3) return;
    AST* first = node->children[0];
    if (!first) return;
    if (first->type == AST_BINARY_OP && first->left && first->left->type == AST_PROCEDURE_CALL &&
        first->left->token && first->left->token->value &&
        (strcasecmp(first->left->token->value, "__pas_fmt_settings") == 0 ||
         strcasecmp(first->left->token->value, "_fsprefix") == 0)) {
        return;
    }
    if (isFormatFloat && !(phIsStringType(first->var_type) || first->var_type == TYPE_CHAR)) return;
    AST* fs = NULL;
    int line = phLine(node);
    if (node->child_count == 3) {
        AST* third = node->children[2];
        if (!third || third->var_type != TYPE_RECORD) return;
        fs = third;
        node->children[2] = NULL;
        node->child_count = 2;
    } else {
        if (!phHaveFormatSettings()) return;
        fs = phNewNode(AST_VARIABLE, TOKEN_IDENTIFIER, "DefaultFormatSettings", line);
    }
    static const char* const fields[6] = { "DecimalSeparator", "ThousandSeparator", "CurrencyString",
                                           "CurrencyFormat", "NegCurrFormat", "CurrencyDecimals" };
    AST* call = phNewNode(AST_PROCEDURE_CALL, TOKEN_IDENTIFIER, "__pas_fmt_settings", line);
    for (int i = 0; i < 6; i++) addChild(call, phField(i == 5 ? fs : copyAST(fs), fields[i], line));
    AST* plus = phNewNode(AST_BINARY_OP, TOKEN_PLUS, "+", line);
    setLeft(plus, call);
    first->parent = NULL;
    setRight(plus, first);
    node->children[0] = plus;
    plus->parent = node;
    annotateTypes(call, scope, global);
    plus->var_type = TYPE_STRING;
}

static bool pascalDeclHasNoParams(AST* decl) {
    for (int i = 0; decl && i < decl->child_count; i++) {
        if (decl->children[i] && decl->children[i]->type == AST_VAR_DECL) {
            return false;
        }
    }
    return decl != NULL;
}

static AST* pascalFollowTypeRef(AST* t) {
    for (int guard = 0; t && guard < 32; guard++) {
        if (t->type == AST_TYPE_REFERENCE) {
            /* The named type's definition first: a reference made while
             * that type was still being declared (a method of IBox
             * returning IBox) points at an empty copy of it. */
            if (t->token && t->token->value) {
                AST* looked = lookupType(t->token->value);
                if (looked && looked != t) { t = looked; continue; }
            }
            if (t->right) { t = t->right; continue; }
            break;
        }
        AST* r = resolveTypeAlias(t);
        if (!r || r == t) break;
        t = r;
    }
    return t;
}

/* The parameterless function method `name` of an interface or record type
 * (its bases, its `inherit`ed record), or NULL. */
static AST* pascalFindMethodInTypeEx(AST* t, const char* name, int depth, bool anyParams);
static AST* pascalFindMethodInType(AST* t, const char* name, int depth) {
    return pascalFindMethodInTypeEx(t, name, depth, false);
}

/* The function method `name` (parameterless only unless anyParams) of an
 * interface or record type, its bases and `inherit`ed records, or NULL. */
static AST* pascalFindMethodInTypeEx(AST* t, const char* name, int depth, bool anyParams) {
    t = pascalFollowTypeRef(t);
    if (!t || astNoRoomFor(t) || depth > 16) return NULL;
    if (t->type != AST_RECORD_TYPE && t->var_type != TYPE_INTERFACE) return NULL;
    for (int i = 0; i < t->child_count; i++) {
        AST* c = t->children[i];
        if (!c || !c->token || !c->token->value) continue;
        if (c->type == AST_VAR_DECL) {
            /* a field of that name wins (already looked up by the caller) */
            for (int j = 0; j < c->child_count; j++) {
                AST* f = c->children[j];
                if (f && f->token && f->token->value && strcasecmp(f->token->value, name) == 0) return NULL;
            }
            continue;
        }
        if (c->type == AST_FUNCTION_DECL && strcasecmp(c->token->value, name) == 0) {
            return (anyParams || pascalDeclHasNoParams(c)) ? c : NULL;
        }
    }
    AST* base = t->extra;
    if (base && base->type == AST_LIST) {
        for (int i = 0; i < base->child_count; i++) {
            AST* found = pascalFindMethodInTypeEx(base->children[i], name, depth + 1, anyParams);
            if (found) return found;
        }
        return NULL;
    }
    return base ? pascalFindMethodInTypeEx(base, name, depth + 1, anyParams) : NULL;
}

/* 1 when interface type t (or a base) declares a method `name`, 0 when it
 * declares none, -1 when t is not a known, filled-in interface. */
static int pascalInterfaceDeclares(AST* t, const char* name, int depth) {
    t = pascalFollowTypeRef(t);
    if (!t || astNoRoomFor(t) || depth > 16 || t->var_type != TYPE_INTERFACE || t->type == AST_RECORD_TYPE) return -1;
    bool any = false;
    for (int i = 0; i < t->child_count; i++) {
        AST* c = t->children[i];
        if (!c) continue;
        any = true;
        if ((c->type == AST_FUNCTION_DECL || c->type == AST_PROCEDURE_DECL) &&
            c->token && c->token->value && strcasecmp(c->token->value, name) == 0) return 1;
    }
    AST* base = t->extra;
    if (base && base->type == AST_LIST) {
        for (int i = 0; i < base->child_count; i++) {
            int r = pascalInterfaceDeclares(base->children[i], name, depth + 1);
            if (r == 1) return 1;
            if (r == 0) any = true;
        }
    } else if (base) {
        int r = pascalInterfaceDeclares(base, name, depth + 1);
        if (r == 1) return 1;
        if (r == 0) any = true;
    }
    return any ? 0 : -1;
}

static AST* pascalFindParameterlessMethod(AST* receiver, const char* name) {
    if (!receiver || !name) return NULL;
    if (receiver->var_type != TYPE_RECORD && receiver->var_type != TYPE_INTERFACE) return NULL;
    return pascalFindMethodInType(receiver->type_def, name, 0);
}

/* The procedure type of a parameterless function variable, or NULL. */
static AST* pascalParameterlessFnVarType(AST *expr) {
    if (!expr || (expr->type != AST_VARIABLE && expr->type != AST_FIELD_ACCESS) ||
        expr->child_count > 0) {
        return NULL;
    }
    /* r.get for a field holding a routine: called as r.get() is */
    if (expr->type == AST_FIELD_ACCESS && (!expr->left || !expr->token)) {
        return NULL;
    }
    AST *t = resolveTypeAlias(expr->type_def);
    if (!t || t->type != AST_PROC_PTR_TYPE || !t->right) {
        return NULL;
    }
    for (int i = 0; i < t->child_count; i++) {
        AST *params = t->children[i];
        if (params && params->type == AST_LIST && params->child_count > 0) {
            return NULL;
        }
    }
    return t;
}

static bool pascalIsProcValueExpr(AST *expr) {
    AST *t = expr ? resolveTypeAlias(expr->type_def) : NULL;
    return t && t->type == AST_PROC_PTR_TYPE;
}

/* Turns a parameterless function variable read as a value into a call of
 * it, as Free Pascal does outside procedure-variable contexts. */
static void pascalAutoCallProcVar(AST *expr) {
    AST *t = pascalParameterlessFnVarType(expr);
    if (!t) {
        return;
    }
    AST *result = resolveTypeAlias(t->right);
    expr->type = AST_PROCEDURE_CALL;
    expr->type_def = t->right;
    expr->var_type = result ? result->var_type : t->right->var_type;
}


/* Pascal: a call through a routine variable (p('a'), Ops[i](x), r.cb(1)) that
 * leaves trailing arguments off gets copies of the procedure type's default
 * values, as a call to a declared routine does in the parser. */
static AST *pascalCallProcType(AST *call, AST *scope, AST *globalProgramNode) {
    if (call->left && !call->token && call->left->type_def) {
        return resolveTypeAlias(call->left->type_def);
    }
    if (!call->token || !call->token->value) return NULL;
    if (call->left) {
        if (call->left->var_type != TYPE_RECORD || !call->left->type_def) return NULL;
        AST *rec = resolveTypeAlias(call->left->type_def);
        if (!rec || rec->type != AST_RECORD_TYPE) return NULL;
        for (int i = 0; i < rec->child_count; i++) {
            AST *f = rec->children[i];
            if (!f || f->type != AST_VAR_DECL) continue;
            for (int k = 0; k < f->child_count; k++) {
                AST *n = f->children[k];
                if (n && n->token && n->token->value && strcasecmp(n->token->value, call->token->value) == 0) {
                    return f->right ? resolveTypeAlias(f->right) : NULL;
                }
            }
        }
        return NULL;
    }
    if (resolveProcedureSymbolInScope(call->token->value, call, globalProgramNode)) return NULL;
    AST *vdecl = findStaticDeclarationInASTWithRef(call->token->value, scope, call, globalProgramNode);
    AST *vt = NULL;
    if (vdecl) vt = vdecl->type == AST_VAR_DECL ? vdecl->right : vdecl; /* a unit's variable is found as its type */
    return vt ? resolveTypeAlias(vt) : NULL;
}

static void pascalApplyProcTypeDefaults(AST *call, AST *scope, AST *globalProgramNode) {
    if (!call || call->type != AST_PROCEDURE_CALL) return;
    AST *pt = pascalCallProcType(call, scope, globalProgramNode);
    if (!pt || pt->type != AST_PROC_PTR_TYPE || pt->child_count < 1) return;
    AST *params = pt->children[0];
    if (!params || call->child_count >= params->child_count) return;
    for (int i = call->child_count; i < params->child_count; i++) {
        AST *param = params->children[i];
        if (!param || param->type != AST_VAR_DECL || !param->left) return;
    }
    for (int i = call->child_count; i < params->child_count; i++) {
        AST *arg = copyAST(params->children[i]->left);
        if (!arg) return;
        addChild(call, arg);
        annotateTypes(arg, scope, globalProgramNode);
    }
}

static bool isExtended(AST *type) {
    AST *actual = type ? resolveTypeAlias(type) : NULL;
    return actual && actual->var_type == TYPE_LONG_DOUBLE;
}

static bool numberInText(const AST *node, long double *value) {
    if (!node || node->type != AST_NUMBER || !node->token ||
        (node->token->type != TOKEN_REAL_CONST && node->token->type != TOKEN_INTEGER_CONST)) return false;
    *value = strtold(node->token->value, NULL);
    return true;
}

static bool isSum(TokenType op) {
    return op == TOKEN_PLUS || op == TOKEN_MINUS || op == TOKEN_MUL || op == TOKEN_SLASH;
}

static void becomeNumber(AST *node, long double value) {
    Value number = value == (double)value ? makeReal((double)value) : makeLongDouble(value);
    becomeLiteral(node, &number);
    freeValue(&number);
}

/* On Linux an Extended has more digits than a Double, whose 0.1 isn't what an Extended 1 divided by 10 is. So the
 * numbers of the program's text that are given to an Extended, or calculated or compared with one, are read as
 * Extended, and so are constants declared without a type. In Pascal what a Double holds exactly stays as it is:
 * 1.0 / 10 is calculated as a Single there, whatever takes it. */
void becomeExtended(AST *node) {
    if (LDBL_MANT_DIG == DBL_MANT_DIG || !node) return;
    TokenType op = node->token ? node->token->type : TOKEN_UNKNOWN;
    long double a = 0, b = 0;
    if (node->type == AST_NUMBER) {
        if (op == TOKEN_REAL_CONST && (!frontendIsPascal() || strtold(node->token->value, NULL) != strtod(node->token->value, NULL))) {
            setTypeAST(node, TYPE_LONG_DOUBLE);
        }
        return;
    }
    if (node->type == AST_VARIABLE) {
        /* A name that is all of a variable's first value has been given the variable's type, not its own. */
        bool first = node->parent && node->parent->type == AST_VAR_DECL;
        bool typed = !first && node->var_type != TYPE_VOID && node->var_type != TYPE_UNKNOWN;
        if ((typed && (!isRealType(node->var_type) || node->var_type == TYPE_LONG_DOUBLE)) || !node->token) return;
        AST *routine = NULL, *program = NULL;
        for (AST *up = node->parent; up; program = up, up = up->parent) {
            if (!routine && (up->type == AST_FUNCTION_DECL || up->type == AST_PROCEDURE_DECL)) routine = up;
        }
        const char *name = node->token->value;
        AST *found = findStaticDeclarationInASTWithRef(name, routine, node, program);
        AST *text = !found ? compilerConstantText(name) : found->type == AST_CONST_DECL && !found->right ? found->left : NULL;
        if (text) {
            AST *value = copyAST(text);
            value->parent = found;
            becomeExtended(value);
            if (numberInText(value, &a)) becomeNumber(node, a);
            value->parent = NULL;
            freeAST(value);
        } else if (!found && frontendIsPascal() && strcasecmp(name, "pi") == 0 && !lookupGlobalSymbol(name) && !findCompilerConstant(name)) {
            becomeNumber(node, 3.14159265358979323846264338327950288L);
        }
        return;
    }
    if (node->type == AST_TERNARY) {
        becomeExtended(node->right);
        becomeExtended(node->extra);
        return;
    }
    bool sign = node->type == AST_UNARY_OP && (op == TOKEN_PLUS || op == TOKEN_MINUS);
    if (!sign && !(node->type == AST_BINARY_OP && isSum(op) && node->left && node->right)) return;
    becomeExtended(node->left);
    becomeExtended(node->right);
    if (op == TOKEN_SLASH && isIntegerFamilyType(node->left->var_type) && isIntegerFamilyType(node->right->var_type)) {
        AST *number = numberInText(node->right, &b) ? node->right : numberInText(node->left, &a) ? node->left : NULL;
        if (number) setTypeAST(number, TYPE_LONG_DOUBLE);
    }
    bool wide = node->left->var_type == TYPE_LONG_DOUBLE || (!sign && node->right->var_type == TYPE_LONG_DOUBLE);
    if (!wide) return;
    setTypeAST(node, TYPE_LONG_DOUBLE);
    if (!numberInText(node->left, &a) || (!sign && !numberInText(node->right, &b)) || (op == TOKEN_SLASH && b == 0)) return;
    if (sign) becomeNumber(node, op == TOKEN_MINUS ? -a : a);
    else becomeNumber(node, op == TOKEN_PLUS ? a + b : op == TOKEN_MINUS ? a - b : op == TOKEN_MUL ? a * b : a / b);
}

/* A variable's or a constant's first value; an array's is a list, or lists in a list, a record's its fields. */
static void firstValueBecomesExtended(AST *type, AST *value) {
    AST *actual = type ? resolveTypeAlias(type) : NULL;
    if (!value || !actual) return;
    if (value->type == AST_ARRAY_LITERAL) {
        while (actual && actual->type == AST_ARRAY_TYPE) actual = resolveTypeAlias(actual->right);
        for (int i = 0; i < value->child_count; i++) firstValueBecomesExtended(actual, value->children[i]);
    } else if (value->type == AST_RECORD_LITERAL && actual->type == AST_RECORD_TYPE) {
        for (int i = 0; i < value->child_count; i++) {
            AST *given = value->children[i];
            if (!given || given->type != AST_ASSIGN || !given->left || !given->left->token) continue;
            AST *field = findRecordFieldDecl(actual, given->left->token->value);
            if (field) firstValueBecomesExtended(field->right, given->right);
        }
    } else if (isExtended(actual)) {
        becomeExtended(value);
    }
}

/* What `node` gives to an Extended, or calculates or compares with one. */
static void numbersBecomeExtended(AST *node, AST *scope, AST *program) {
    AST *left = node->left, *right = node->right;
    bool in_extended_function = scope && scope->type == AST_FUNCTION_DECL && isExtended(scope->right);
    switch (node->type) {
        case AST_ASSIGN:
            if (left && left->var_type == TYPE_LONG_DOUBLE) becomeExtended(right);
            break;
        case AST_BINARY_OP:
            if (!left || !right) break;
            if (left->var_type == TYPE_LONG_DOUBLE) becomeExtended(right);
            else if (right->var_type == TYPE_LONG_DOUBLE) becomeExtended(left);
            else break;
            if (node->token && isSum(node->token->type)) setTypeAST(node, TYPE_LONG_DOUBLE);
            break;
        case AST_NEW:
            for (int i = 0; node->token && node->extra && i < node->extra->child_count; i++) {
                AST *given = node->extra->children[i];
                AST *field = given && given->left && given->left->token
                                 ? findRecordFieldDecl(lookupType(node->token->value), given->left->token->value) : NULL;
                if (field && isExtended(field->right)) becomeExtended(given->right);
            }
            break;
        case AST_VAR_DECL:
        case AST_CONST_DECL:
            firstValueBecomesExtended(right, left);
            break;
        case AST_RETURN:
            if (in_extended_function) becomeExtended(left);
            break;
        case AST_PROCEDURE_CALL: {
            bool any = false;
            for (int i = 0; i < node->child_count && !any; i++) {
                AST *given = node->children[i];
                any = given && (isRealType(given->var_type) || given->type == AST_BINARY_OP); /* 1 / 10 may count as whole here */
            }
            if (!any || left || !node->token) break;
            if (in_extended_function && strcasecmp(node->token->value, "exit") == 0) {
                becomeExtended(node->children[0]);
                break;
            }
            Symbol *routine = resolveProcedureSymbolInScope(node->token->value, node, program);
            AST *declaration = routine ? routine->type_def : NULL;
            for (int i = 0; declaration && i < declaration->child_count && i < node->child_count; i++) {
                AST *parameter = declaration->children[i];
                if (parameter && !parameter->by_ref && isExtended(parameter->right)) becomeExtended(node->children[i]);
            }
            break;
        }
        default:
            break;
    }
}

/* The type of a row, b[2] of array[1..2, 1..3] of T: an array of the dimensions behind the first `used`. It is made
 * once and belongs to the array's type, as its `extra` (whose own `extra` is the row with one dimension less). */
AST* pascalRowType(AST* array, int used) {
    AST* row = array;
    for (int i = 0; i < used && row; i++) {
        if (!row->extra) {
            AST* next = newASTNode(AST_ARRAY_TYPE, NULL);
            next->var_type = TYPE_ARRAY;
            for (int k = 1; k < row->child_count; k++) addChild(next, copyAST(row->children[k]));
            setRight(next, copyAST(row->right));
            setExtra(row, next);
        }
        row = row->extra;
    }
    return row;
}

/* The type of a dynamic array (or an open one), `type` itself resolved; NULL for any other type. */
static AST* pascalDynamicArrayType(AST* type) {
    AST* t = resolveTypeAlias(type);
    for (int hops = 0; t && t->type == AST_TYPE_REFERENCE && t->right && t->right != t && hops < 16; hops++) {
        t = resolveTypeAlias(t->right);
    }
    /* `set of T` shares the ARRAY_TYPE node, marked TYPE_SET. */
    return (t && t->type == AST_ARRAY_TYPE && t->child_count == 0 && t->var_type != TYPE_SET) ? t : NULL;
}

static int pascalDynamicArrayDepth(AST* type) {
    int depth = 0;
    for (AST* t = pascalDynamicArrayType(type); t && depth < 64; t = pascalDynamicArrayType(t->right)) depth++;
    return depth;
}

static void pascalRenameCall(AST* node, const char* name) {
    int line = node->token ? node->token->line : phLine(node);
    if (node->token) freeToken(node->token);
    node->token = newToken(TOKEN_IDENTIFIER, name, line, 0);
    node->type = AST_PROCEDURE_CALL;
}

static bool pascalIsCallTo(const AST* node, const char* name) {
    return node && node->type == AST_PROCEDURE_CALL && !node->left && node->token && node->token->value &&
           strcasecmp(node->token->value, name) == 0;
}

/* a + b on dynamic arrays is Concat(a, b). */
static void pascalMakeConcat(AST* node, AST* type) {
    AST* a = node->left;
    AST* b = node->right;
    node->left = node->right = NULL;
    addChild(node, a);
    addChild(node, b);
    pascalRenameCall(node, "concat");
    node->var_type = TYPE_ARRAY;
    node->type_def = type;
}

/* `node` stands where a dynamic array of `type` is wanted: a [a, b, c] there, or in a + or a Concat there, is an
 * array of that type, and so are those among its elements when the elements are arrays. It becomes the call
 * __pas_array(a, b, c), whose type_def is the array's type. */
void pascalGiveArrayType(AST* node, AST* type) {
    AST* array = pascalDynamicArrayType(type);
    if (!array || !node || astNoRoomFor(node)) return;
    if (node->type == AST_SET) {
        for (int i = 0; i < node->child_count; i++) {
            if (node->children[i] && node->children[i]->type == AST_SUBRANGE) return;
        }
        int line = node->child_count > 0 ? phLine(node->children[0]) : phLine(node->parent);
        pascalRenameCall(node, "__pas_array");
        node->token->line = line;
        node->var_type = TYPE_ARRAY;
        node->type_def = array;
        for (int i = 0; i < node->child_count; i++) pascalGiveArrayType(node->children[i], array->right);
    } else if (node->type == AST_BINARY_OP && node->token && node->token->type == TOKEN_PLUS && node->left && node->right) {
        pascalGiveArrayType(node->left, type);
        pascalGiveArrayType(node->right, type);
        if (node->left->var_type == TYPE_ARRAY && node->right->var_type == TYPE_ARRAY) pascalMakeConcat(node, array);
    } else if (pascalIsCallTo(node, "concat") && node->var_type != TYPE_ARRAY && node->child_count > 0) {
        for (int i = 0; i < node->child_count; i++) pascalGiveArrayType(node->children[i], type);
        if (node->children[0]->var_type == TYPE_ARRAY) {
            node->var_type = TYPE_ARRAY;
            node->type_def = array;
        }
    }
}

/* T.Create(a, b, c) with T a dynamic array type is that array, as [a, b, c] is. */
static void pascalArrayCreate(AST* node) {
    if ((node->type != AST_PROCEDURE_CALL && node->type != AST_FIELD_ACCESS) || !node->left ||
        node->left->type != AST_VARIABLE || !node->left->token || !node->left->token->value || !node->token ||
        !node->token->value || strcasecmp(node->token->value, "create") != 0) return;
    AST* named = lookupType(node->left->token->value);
    AST* type = named ? pascalDynamicArrayType(named) : NULL;
    if (!type) return;
    freeAST(node->left);
    node->left = NULL;
    pascalRenameCall(node, "__pas_array");
    node->var_type = TYPE_ARRAY;
    node->type_def = type;
}

/* The calls whose arguments or result are arrays: Concat, and Insert(x, a, i), whose x is one element or an array. */
static void pascalArrayCall(AST* node) {
    if (pascalIsCallTo(node, "concat")) {
        for (int i = 0; i < node->child_count; i++) {
            AST* arg = node->children[i];
            AST* type = arg && arg->var_type == TYPE_ARRAY ? pascalDynamicArrayType(arg->type_def) : NULL;
            if (!type) continue;
            for (int k = 0; k < node->child_count; k++) pascalGiveArrayType(node->children[k], type);
            node->var_type = TYPE_ARRAY;
            node->type_def = type;
            return;
        }
    } else if (pascalIsCallTo(node, "insert") && node->child_count == 3 && node->children[0] && node->children[1]) {
        AST* what = node->children[0];
        AST* type = node->children[1]->var_type == TYPE_ARRAY ? pascalDynamicArrayType(node->children[1]->type_def) : NULL;
        if (!type) return;
        AST* element = resolveTypeAlias(type->right);
        bool list = what->type == AST_SET || pascalIsCallTo(what, "__pas_array");
        if (what->type == AST_SET && element && (element->var_type == TYPE_SET || pascalDynamicArrayType(element))) {
            /* [a, b] into an array of sets or of arrays is one of those, [[a], [b]] two of them. */
            list = what->child_count > 0;
            for (int i = 0; i < what->child_count; i++) {
                VarType t = what->children[i] ? what->children[i]->var_type : TYPE_VOID;
                if (t != TYPE_SET && t != TYPE_ARRAY) list = false;
            }
        }
        pascalGiveArrayType(what, list ? type : NULL);
        if (!list && what->type == AST_BINARY_OP) pascalGiveArrayType(what, type);
        if (what->var_type == TYPE_ARRAY &&
            (list || (!what->type_def && !pascalDynamicArrayType(type->right)) ||
             pascalDynamicArrayDepth(what->type_def) == pascalDynamicArrayDepth(type))) return;
        AST* one = newASTNode(AST_PROCEDURE_CALL, NULL);
        one->parent = node;
        node->children[0] = one;
        addChild(one, what);
        pascalRenameCall(one, "__pas_array");
        one->token->line = phLine(what);
        one->var_type = TYPE_ARRAY;
        one->type_def = type;
        pascalGiveArrayType(what, type->right);
    }
}

/* What an array of Pascal counts its elements by when that isn't a number: Char, Boolean or an enumeration. */
static AST* pascalOrdinalIndexType(AST* array) {
    AST* index = frontendIsPascal() && array->child_count > 0 ? array->children[0] : NULL;
    for (int hops = 0; index && hops < 16; hops++) {
        AST* next = index->type == AST_SUBRANGE ? index->left : resolveTypeAlias(index);
        if (!next || next == index) break;
        index = next;
    }
    return index && (index->var_type == TYPE_CHAR || index->var_type == TYPE_BOOLEAN || index->var_type == TYPE_ENUM) ? index : NULL;
}

void annotateTypes(AST *node, AST *currentScopeNode, AST *globalProgramNode) {
    /* Nor a tree with a part left out: that compile has failed. */
    if (!node || gTooDeepLine || astNoRoomFor(node)) return;

    AST *childScopeNode = currentScopeNode;
    if (node->type == AST_PROCEDURE_DECL || node->type == AST_FUNCTION_DECL) {
        childScopeNode = node;
    }

    if (node->left && frontendIsPascal()) pascalArrayCreate(node);

    if (node->type == AST_BLOCK) {
        // Preserve is_global_scope as set during parsing; do not override here.
    }

    if (node->left) annotateTypes(astOwnLeft(node), childScopeNode, globalProgramNode);
    if (node->right) annotateTypes(node->right, childScopeNode, globalProgramNode);
    if (node->extra) annotateTypes(node->extra, childScopeNode, globalProgramNode);
    for (int i = 0; i < node->child_count; ++i) {
         if(node->children && node->children[i]) {
              annotateTypes(node->children[i], childScopeNode, globalProgramNode);
         }
    }

    /* Where a value is wanted, a parameterless function variable or field
     * is called, as in Free Pascal: `while it.hasNext do`, `writeln(f)`,
     * `not done`. */
    if (frontendIsPascal()) {
        switch (node->type) {
            case AST_IF:
            case AST_WHILE:
            case AST_UNARY_OP:
                pascalAutoCallProcVar(node->left);
                break;
            case AST_REPEAT:
                pascalAutoCallProcVar(node->right);
                break;
            case AST_WRITE:
            case AST_WRITELN:
                for (int i = 0; i < node->child_count; ++i) {
                    pascalAutoCallProcVar(node->children[i]);
                }
                break;
            default:
                break;
        }
    }

    if (frontendIsPascal() && node->type == AST_PROCEDURE_CALL)
        pascalRewriteProcFieldCall(node, currentScopeNode, globalProgramNode);
    if (frontendIsPascal() && (node->type == AST_FIELD_ACCESS || node->type == AST_PROCEDURE_CALL)) {
        if (pascalRewriteTypeHelper(node, currentScopeNode, globalProgramNode) &&
            node->type == AST_PROCEDURE_CALL) {
            phApplyDefaults(node);
            for (int i = 0; i < node->child_count; ++i) {
                AST* c = node->children[i];
                if (c && (c->var_type == TYPE_VOID || c->var_type == TYPE_UNKNOWN))
                    annotateTypes(c, childScopeNode, globalProgramNode);
            }
        }
        if (node->type == AST_PROCEDURE_CALL) pascalRewriteFormatSettings(node, currentScopeNode, globalProgramNode);
        if (node->type == AST_PROCEDURE_CALL) pascalRewriteRealOverload(node);
        if (node->type == AST_PROCEDURE_CALL) pascalRewriteIntToHex64(node);
        if (node->type == AST_PROCEDURE_CALL) pascalRewriteSwapFunction(node, currentScopeNode, globalProgramNode);
        if (node->type == AST_PROCEDURE_CALL) {
            pascalRewriteTypInfo(node);
            if (node->token && node->token->value && node->token->value[0] == '_' &&
                strncmp(node->token->value, "_tienum", 7) == 0) {
                for (int i = 0; i < node->child_count; ++i) {
                    AST* c = node->children[i];
                    if (c && (c->var_type == TYPE_VOID || c->var_type == TYPE_UNKNOWN))
                        annotateTypes(c, childScopeNode, globalProgramNode);
                }
            }
        }
        if (node->type == AST_PROCEDURE_CALL) pascalWrapArrayOfConst(node, currentScopeNode, globalProgramNode);
    }

    if (node->var_type == TYPE_VOID || node->var_type == TYPE_UNKNOWN) {
        switch(node->type) {
            case AST_ADDR_OF: {
                node->var_type = TYPE_POINTER;
                if (!node->left) {
                    fprintf(stderr, "Compiler Error: '@' missing operand.\n");
                    pascal_semantic_error_count++;
                    break;
                }

                bool operand_is_procedure = false;
                if (node->left->type == AST_VARIABLE && node->left->token && node->left->token->value) {
                    const char* name = node->left->token->value;
                    Symbol* procSym = resolveProcedureSymbolInScope(name, node, globalProgramNode);
                    if (procSym) {
                        operand_is_procedure = true;
                    }
                }

                if (!operand_is_procedure) {
                    AST* baseType = node->left->type_def ? resolveTypeAlias(node->left->type_def) : NULL;
                    if (!baseType) {
                        const char* builtinName = NULL;
                        switch (node->left->var_type) {
                            case TYPE_INT32:
                                builtinName = "integer";
                                break;
                            case TYPE_INT64:
                                builtinName = "int64";
                                break;
                            case TYPE_CURRENCY:
                                builtinName = "currency";
                                break;
                            case TYPE_UINT64:
                                builtinName = "uint64";
                                break;
                            case TYPE_UINT32:
                                builtinName = "uint32";
                                break;
                            case TYPE_DOUBLE:
                            case TYPE_FLOAT:
                            case TYPE_LONG_DOUBLE:
                                builtinName = "real";
                                break;
                            case TYPE_BOOLEAN:
                                builtinName = "boolean";
                                break;
                            case TYPE_CHAR:
                                builtinName = "char";
                                break;
                            case TYPE_STRING:
                                builtinName = "string";
                                break;
                            case TYPE_BYTE:
                                builtinName = "byte";
                                break;
                            case TYPE_WORD:
                                builtinName = "word";
                                break;
                            default:
                                break;
                        }
                        if (builtinName) {
                            AST* looked = lookupType(builtinName);
                            if (looked) {
                                baseType = looked;
                            }
                        }
                    }

                    if (baseType) {
                        AST* ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
                        if (ptrNode) {
                            setTypeAST(ptrNode, TYPE_POINTER);
                            setRight(ptrNode, baseType);
                            node->type_def = ptrNode;
                        }
                    }
                }
                break;
            }
            case AST_TYPE_ASSERT: {
                AST *targetNode = node->right;
                AST *resolvedTarget = NULL;
                if (targetNode) {
                    if (targetNode->type_def) {
                        resolvedTarget = resolveTypeAlias(targetNode->type_def);
                    } else if (targetNode->right) {
                        resolvedTarget = resolveTypeAlias(targetNode->right);
                    }
                }
                if (!resolvedTarget) {
                    resolvedTarget = targetNode;
                }
                if (resolvedTarget) {
                    node->var_type = resolvedTarget->var_type;
                    node->type_def = resolvedTarget;
                }
                break;
            }
            case AST_VARIABLE: {
                if (node->parent && node->parent->type == AST_VAR_DECL) {
                    node->var_type = node->parent->var_type;
                    node->type_def = node->parent->right;
                    break;
                }
                const char* varName = node->token ? node->token->value : NULL;
                if (!varName) { node->var_type = TYPE_VOID; break; }

                // Rea: inside a class method, 'myself' refers to the implicit
                // receiver pointer. Type it as a POINTER so method calls that
                // expect a receiver of pointer type type-check correctly.
                if (strcasecmp(varName, "myself") == 0) {
                    node->var_type = TYPE_POINTER;
                    // Try to infer the class type from the current scope's name: Class.Method
                    AST* clsType = NULL;
                    if (childScopeNode && childScopeNode->token && childScopeNode->token->value) {
                        const char* fn = childScopeNode->token->value;
                        const char* dot = strchr(fn, '.');
                        if (dot && dot != fn) {
                            size_t len = (size_t)(dot - fn);
                            char cname[MAX_SYMBOL_LENGTH];
                            if (len >= sizeof(cname)) len = sizeof(cname) - 1;
                            memcpy(cname, fn, len);
                            cname[len] = '\0';
                            clsType = lookupType(cname);
                        }
                    }
                    // Build a pointer type node that points at the class record type if we found it.
                    if (clsType) {
                        AST* ptrNode = newASTNode(AST_POINTER_TYPE, NULL);
                        if (ptrNode) {
                            setTypeAST(ptrNode, TYPE_POINTER);
                            setRight(ptrNode, clsType);
                            node->type_def = ptrNode;
                        }
                    }
                    break;
                }

                // First, consult the global symbol table.  This handles variables
                // and constants imported from units via linkUnit.
                Symbol* sym = lookupGlobalSymbol(varName);
                /* Pascal: a program's own variable named Input, Output or
                 * ErrOutput hides the standard file of that name. */
                if (sym && sym->type == TYPE_FILE && frontendIsPascal() &&
                    (strcasecmp(varName, "input") == 0 || strcasecmp(varName, "output") == 0 ||
                     strcasecmp(varName, "erroutput") == 0 || strcasecmp(varName, "stderr") == 0)) {
                    AST* own = findStaticDeclarationInASTWithRef(varName, childScopeNode, node, globalProgramNode);
                    /* A parameter or local of an enclosing routine, then the program's. */
                    for (AST* up = node->parent; !own && up; up = up->parent) {
                        if (up->type != AST_PROCEDURE_DECL && up->type != AST_FUNCTION_DECL) continue;
                        for (int pi = 0; !own && pi < up->child_count; pi++) {
                            AST* pd = up->children[pi];
                            if (!pd || pd->type != AST_VAR_DECL) continue;
                            for (int pj = 0; pj < pd->child_count; pj++) {
                                AST* pv = pd->children[pj];
                                if (pv && pv->token && pv->token->value && strcasecmp(pv->token->value, varName) == 0) {
                                    own = pd;
                                    break;
                                }
                            }
                        }
                        if (!own && up->extra) own = pascalFindProgramVarDecl(up->extra, varName, 0);
                        if (!own && up->right && up->right->type == AST_BLOCK) own = pascalFindProgramVarDecl(up->right, varName, 0);
                    }
                    if (!own) own = pascalFindProgramVarDecl(globalProgramNode, varName, 0);
                    if (own && (own->type == AST_VAR_DECL || own->type == AST_CONST_DECL)) {
                        node->var_type = own->var_type;
                        node->type_def = own->right;
                        break;
                    }
                }
                /* Free Pascal's Pi, written without parentheses. */
                if (!sym && frontendIsPascal() && strcasecmp(varName, "pi") == 0 &&
                    !findStaticDeclarationInASTWithRef(varName, childScopeNode, node, globalProgramNode)) {
                    node->var_type = TYPE_DOUBLE;
                    node->type_def = NULL;
                    break;
                }
                if (sym) {
                    node->var_type = sym->type;
                    node->type_def = sym->type_def;
                } else {
                    AST* declNode = findStaticDeclarationInASTWithRef(varName, childScopeNode, node, globalProgramNode);
                    if (declNode) {
                        if (declNode->type == AST_ENUM_TYPE) {
                            node->var_type = TYPE_ENUM;
                            node->type_def = declNode;
                        } else if (declNode->type == AST_VAR_DECL) {
                            node->var_type = declNode->var_type;
                            node->type_def = declNode->right;
                        } else if (declNode->type == AST_CONST_DECL) {
                            node->var_type = declNode->var_type;
                            if (node->var_type == TYPE_VOID && declNode->left) {
                                node->var_type = declNode->left->var_type;
                            }
                            node->type_def = declNode->right;
                        } else if (declNode->type == AST_FUNCTION_DECL) {
                            if (declNode->right) node->var_type = declNode->right->var_type;
                            else node->var_type = TYPE_VOID;
                            /* A parameterless call by bare name (`First^.v`):
                             * its value has the result type. */
                            node->type_def = declNode->right;
                        } else {
                            node->var_type = TYPE_VOID;
                        }
                    } else {
                        // Attempt to resolve as a field of the enclosing class
                        AST* scope = childScopeNode;
                        while (scope && scope->type != AST_FUNCTION_DECL && scope->type != AST_PROCEDURE_DECL) {
                            scope = scope->parent;
                        }
                        const char* clsName = NULL;
                        if (scope && scope->token && scope->token->value) {
                            const char* fn = scope->token->value;
                            const char* dot = strchr(fn, '.');
                            if (dot) {
                                size_t len = (size_t)(dot - fn);
                                char tmp[MAX_SYMBOL_LENGTH];
                                if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
                                memcpy(tmp, fn, len);
                                tmp[len] = '\0';
                                clsName = tmp;
                                AST* ctype = lookupType(clsName);
                                ctype = resolveTypeAlias(ctype);
                                if (ctype && ctype->type == AST_RECORD_TYPE) {
                                    for (int i = 0; i < ctype->child_count; i++) {
                                        AST* f = ctype->children[i];
                                        if (!f || f->type != AST_VAR_DECL) continue;
                                        for (int j = 0; j < f->child_count; j++) {
                                            AST* v = f->children[j];
                                            if (v && v->token && strcasecmp(v->token->value, varName) == 0) {
                                                node->var_type = f->var_type;
                                                node->type_def = f->right;
                                                goto resolved_field;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        {
                            AST* typeDef = lookupType(varName);
                            if (typeDef) {
                                node->var_type = typeDef->var_type;
                                node->type_def = typeDef;
                                #ifdef DEBUG
                                fprintf(stderr, "[Annotate Warning] Type identifier '%s' used directly in expression?\n", pscalPlainName(varName));
                                #endif
                            } else {
                                #ifdef DEBUG
                                if (currentScopeNode != globalProgramNode || (globalProgramNode && globalProgramNode->left != node)) {
                                    fprintf(stderr, "[Annotate Warning] Undeclared identifier '%s' used in expression.\n", pscalPlainName(varName));
                                }
                                #endif
                                node->var_type = TYPE_VOID;
                            }
                        }
resolved_field: ;
                    }
                }
                /* Inside a unit, the unit's own variables (interface or
                 * implementation): a record's type was not found before, so
                 * `G.A := ...` in the unit's routines had no fields. */
                if (frontendIsPascal() &&
                    (node->var_type == TYPE_VOID || node->var_type == TYPE_UNKNOWN ||
                     ((node->var_type == TYPE_RECORD || node->var_type == TYPE_POINTER || node->var_type == TYPE_ARRAY) && !node->type_def))) {
                    for (AST* up = node->parent; up; up = up->parent) {
                        if (up->type != AST_UNIT) continue;
                        AST* d = pascalFindProgramVarDecl(up->left, varName, 0);
                        if (!d) d = pascalFindProgramVarDecl(up->extra, varName, 0);
                        if (d && d->type == AST_VAR_DECL) {
                            node->var_type = d->var_type;
                            node->type_def = d->right;
                        } else if (d) {   /* a constant of the unit's */
                            node->var_type = d->var_type != TYPE_VOID || !d->left ? d->var_type : d->left->var_type;
                            if (!node->type_def) node->type_def = d->right;
                        }
                        break;
                    }
                }
                if (strcasecmp(varName, "result") == 0 && !frontendIsAether() &&
                    childScopeNode && childScopeNode->type == AST_FUNCTION_DECL) {
                    if (childScopeNode->right) {
                        node->var_type = childScopeNode->right->var_type;
                        /* Result.Field passed by reference needs the record's
                         * definition for the field's type. */
                        if (!node->type_def) node->type_def = childScopeNode->right;
                    } else {
                        node->var_type = TYPE_VOID;
                    }
                }
                break;
            }
            case AST_BINARY_OP: {
                if (frontendIsPascal() && node->left && node->right) {
                    /* `next * 2`, `gen <= 5`: a parameterless function
                     * variable is called, as in Free Pascal, unless it is
                     * compared with nil or another procedure value. */
                    bool leftProc = pascalIsProcValueExpr(node->left);
                    bool rightProc = pascalIsProcValueExpr(node->right);
                    bool nilSide = node->left->type == AST_NIL || node->right->type == AST_NIL;
                    bool equality = node->token &&
                        (node->token->type == TOKEN_EQUAL || node->token->type == TOKEN_NOT_EQUAL);
                    if (!nilSide && !(equality && leftProc && rightProc)) {
                        pascalAutoCallProcVar(node->left);
                        pascalAutoCallProcVar(node->right);
                    }
                }
                VarType leftType = node->left ? node->left->var_type : TYPE_VOID;
                VarType rightType = node->right ? node->right->var_type : TYPE_VOID;
                TokenType op = node->token ? node->token->type : TOKEN_UNKNOWN;

                if (op == TOKEN_PLUS && frontendIsPascal() && (leftType == TYPE_ARRAY || rightType == TYPE_ARRAY)) {
                    AST* side = leftType == TYPE_ARRAY ? node->left : node->right;
                    if (pascalDynamicArrayType(side->type_def)) {
                        pascalGiveArrayType(node, side->type_def);
                        if (node->type == AST_PROCEDURE_CALL) break;
                    }
                }
                if (op == TOKEN_EQUAL || op == TOKEN_NOT_EQUAL || op == TOKEN_LESS ||
                    op == TOKEN_LESS_EQUAL || op == TOKEN_GREATER || op == TOKEN_GREATER_EQUAL ||
                    op == TOKEN_IN) {
                    node->var_type = TYPE_BOOLEAN;
                }
                else if (op == TOKEN_AND || op == TOKEN_OR ) {
                    if (leftType == TYPE_INTEGER && rightType == TYPE_INTEGER) {
                        node->var_type = TYPE_INTEGER;
                    } else if (frontendIsPascal() && isIntegerFamilyType(leftType) &&
                               isIntegerFamilyType(rightType)) {
                        /* Pascal: and/or on any integers (Byte, Word, Int64...)
                         * is bitwise; it was taken as Boolean, `b and 15` TRUE. */
                        bool wide = leftType == TYPE_INT64 || rightType == TYPE_INT64 ||
                                    leftType == TYPE_UINT64 || rightType == TYPE_UINT64;
                        node->var_type = (leftType == rightType) ? leftType
                                       : (wide ? TYPE_INT64 : TYPE_INTEGER);
                    } else {
                        node->var_type = TYPE_BOOLEAN; // Default to boolean for mixed or boolean types
                    }
                }
                else if (op == TOKEN_SLASH) {
                    if (leftType == TYPE_LONG_DOUBLE || rightType == TYPE_LONG_DOUBLE) {
                        node->var_type = TYPE_LONG_DOUBLE;
                    } else if (leftType == TYPE_DOUBLE || rightType == TYPE_DOUBLE) {
                        node->var_type = TYPE_DOUBLE;
                    } else if (leftType == TYPE_FLOAT || rightType == TYPE_FLOAT) {
                        node->var_type = TYPE_FLOAT;
                    } else {
                        node->var_type = TYPE_DOUBLE; // Default for integer / integer
                    }
                }
                else if (isRealType(leftType) || isRealType(rightType)) {
                    if (leftType == TYPE_LONG_DOUBLE || rightType == TYPE_LONG_DOUBLE) {
                        node->var_type = TYPE_LONG_DOUBLE;
                    } else if (leftType == TYPE_DOUBLE || rightType == TYPE_DOUBLE) {
                        node->var_type = TYPE_DOUBLE;
                    } else {
                        node->var_type = TYPE_FLOAT;
                    }
                }
                else if (op == TOKEN_PLUS &&
                         (isPascalStringType(leftType) || isPascalStringType(rightType) ||
                          isPascalCharType(leftType) || isPascalCharType(rightType))) {
                    node->var_type = inferBinaryOpType(leftType, rightType);
                }
                else if (op == TOKEN_PLUS && pascalIsCharArrayValue(node->left) && pascalIsCharArrayValue(node->right)) {
                    node->var_type = TYPE_STRING; /* chars + chars */
                }
                else if (leftType == TYPE_INTEGER && rightType == TYPE_INTEGER) {
                    node->var_type = TYPE_INTEGER;
                }
                else if (frontendIsPascal() && isIntegerFamilyType(leftType) &&
                         isIntegerFamilyType(rightType)) {
                    /* Byte shr 4, Word + 1...: an integer (it was left untyped,
                     * which made `(b shr 4) or 1` a Boolean or). */
                    bool wide = leftType == TYPE_INT64 || rightType == TYPE_INT64 ||
                                leftType == TYPE_UINT64 || rightType == TYPE_UINT64;
                    node->var_type = (leftType == rightType && wide) ? leftType
                                   : (wide ? TYPE_INT64 : TYPE_INTEGER);
                }
                else if (frontendIsPascal() && (leftType == TYPE_SET || rightType == TYPE_SET) &&
                         (op == TOKEN_PLUS || op == TOKEN_MINUS || op == TOKEN_MUL)) {
                    /* `Weekend + [Mon]` as an argument: a set (untyped, a
                     * set parameter refused it). */
                    node->var_type = TYPE_SET;
                    AST* setSide = leftType == TYPE_SET ? node->left : node->right;
                    if (!node->type_def && setSide && setSide->type_def) node->type_def = setSide->type_def;
                }
                else if (frontendIsPascal() && (op == TOKEN_PLUS || op == TOKEN_MINUS) &&
                         leftType == TYPE_POINTER && isIntegerFamilyType(rightType)) {
                    /* p + n, p - n: a pointer of p's type (a PChar stays a
                     * PChar), as Free Pascal types pointer arithmetic. */
                    node->var_type = TYPE_POINTER;
                    if (!node->type_def && node->left) node->type_def = node->left->type_def;
                }
                else if (frontendIsPascal() && op == TOKEN_PLUS &&
                         rightType == TYPE_POINTER && isIntegerFamilyType(leftType)) {
                    node->var_type = TYPE_POINTER;
                    if (!node->type_def && node->right) node->type_def = node->right->type_def;
                }
                else {
                    node->var_type = TYPE_VOID;
                }
                break;
            }
            case AST_SEQUENCE:
                if (node->left) {
                    node->var_type = node->left->var_type;
                    if (!node->type_def) node->type_def = node->left->type_def;
                }
                break;
            case AST_TERNARY: {
                VarType thenType = node->right ? node->right->var_type : TYPE_UNKNOWN;
                VarType elseType = node->extra ? node->extra->var_type : TYPE_UNKNOWN;

                if (thenType == TYPE_POINTER || elseType == TYPE_POINTER) {
                    node->var_type = TYPE_POINTER;
                } else if (isRealType(thenType) && isIntlikeType(elseType)) {
                    node->var_type = thenType;
                } else if (isRealType(elseType) && isIntlikeType(thenType)) {
                    node->var_type = elseType;
                } else if (isRealType(thenType) && isRealType(elseType)) {
                    if (thenType == TYPE_LONG_DOUBLE || elseType == TYPE_LONG_DOUBLE) node->var_type = TYPE_LONG_DOUBLE;
                    else if (thenType == TYPE_DOUBLE || elseType == TYPE_DOUBLE) node->var_type = TYPE_DOUBLE;
                    else node->var_type = TYPE_FLOAT;
                } else if (isPascalStringType(thenType) || isPascalStringType(elseType) ||
                           isPascalCharType(thenType) || isPascalCharType(elseType)) {
                    node->var_type = inferBinaryOpType(thenType, elseType);
                } else if (thenType == TYPE_BOOLEAN && elseType == TYPE_BOOLEAN) {
                    node->var_type = TYPE_BOOLEAN;
                } else if (thenType != TYPE_UNKNOWN && thenType != TYPE_VOID) {
                    node->var_type = thenType;
                } else {
                    node->var_type = elseType;
                }

                AST *preferredTypeDef = NULL;
                if (node->var_type == TYPE_POINTER) {
                    AST *thenDef = (node->right && node->right->var_type == TYPE_POINTER) ? node->right->type_def : NULL;
                    AST *elseDef = (node->extra && node->extra->var_type == TYPE_POINTER) ? node->extra->type_def : NULL;
                    if (thenDef && elseDef) {
                        AST *resolvedThen = resolveTypeAlias(thenDef);
                        AST *resolvedElse = resolveTypeAlias(elseDef);
                        if (resolvedThen && resolvedElse && resolvedThen->type == resolvedElse->type) {
                            if (resolvedThen->type == AST_POINTER_TYPE) {
                                AST *thenTarget = resolveTypeAlias(resolvedThen->right);
                                AST *elseTarget = resolveTypeAlias(resolvedElse->right);
                                if (thenTarget == elseTarget || !elseTarget) {
                                    preferredTypeDef = thenDef;
                                } else if (!thenTarget) {
                                    preferredTypeDef = elseDef;
                                } else {
                                    preferredTypeDef = thenDef;
                                }
                            } else {
                                preferredTypeDef = thenDef;
                            }
                        } else {
                            preferredTypeDef = thenDef;
                        }
                    } else {
                        preferredTypeDef = thenDef ? thenDef : elseDef;
                    }
                } else {
                    if (node->right && node->right->type_def && node->right->var_type == node->var_type) {
                        preferredTypeDef = node->right->type_def;
                    }
                    if ((!preferredTypeDef || preferredTypeDef == NULL) && node->extra && node->extra->type_def && node->extra->var_type == node->var_type) {
                        preferredTypeDef = node->extra->type_def;
                    }
                }

                if (preferredTypeDef) {
                    node->type_def = preferredTypeDef;
                }
                break;
            }
            case AST_UNARY_OP:
                node->var_type = (node->token && node->token->type == TOKEN_NOT) ? TYPE_BOOLEAN : (node->left ? node->left->var_type : TYPE_VOID);
                /* Pascal's not of an integer is bitwise and keeps its type;
                 * typed Boolean, `x and not m` compiled as a logical and (1). */
                if (frontendIsPascal() && node->token && node->token->type == TOKEN_NOT && node->left &&
                    isIntegerFamilyType(node->left->var_type)) {
                    node->var_type = node->left->var_type;
                    if (node->left->type_def) node->type_def = node->left->type_def;
                }
                break;
            case AST_PROCEDURE_CALL: {
                 if (frontendIsPascal()) {
                     if (pascalIsCallTo(node, "__pas_array")) break;   /* has its type */
                     if (node->child_count == 1 && childScopeNode && childScopeNode->type == AST_FUNCTION_DECL &&
                         pascalIsCallTo(node, "exit")) {
                         pascalGiveArrayType(node->children[0], childScopeNode->right);
                     }
                     if (node->right && pascalIsCallTo(node, "default")) {
                         AST* of = resolveTypeAlias(node->right);
                         node->type_def = node->right;
                         node->var_type = of ? of->var_type : node->right->var_type;
                         break;
                     }
                     pascalApplyProcTypeDefaults(node, childScopeNode, globalProgramNode);
                 }
                 Symbol *procSymbol = node->token ? resolveProcedureSymbolInScope(node->token->value, node, globalProgramNode) : NULL;
                AST *calleeType = (!node->token && node->left && node->left->type_def)
                                      ? resolveTypeAlias(node->left->type_def) : NULL;
                if (calleeType && calleeType->type == AST_PROC_PTR_TYPE) {
                    /* Ops[i](a, b): the routine's result type. */
                    AST *ret = calleeType->right ? resolveTypeAlias(calleeType->right) : NULL;
                    node->var_type = ret ? ret->var_type : TYPE_VOID;
                    node->type_def = calleeType->right;
                    break;
                }
                /* box.Add(1) on a record or interface: the method's result
                 * type, so box.Add(1).Add(2) and box.Add(1).Total resolve. */
                if (frontendIsPascal() && node->token && node->token->value && node->left &&
                    (node->left->var_type == TYPE_RECORD || node->left->var_type == TYPE_INTERFACE) &&
                    (node->var_type == TYPE_VOID || node->var_type == TYPE_UNKNOWN)) {
                    AST *m = pascalFindMethodInTypeEx(node->left->type_def, node->token->value, 0, true);
                    if (m && m->right) {
                        AST *ret = pascalFollowTypeRef(m->right);
                        node->var_type = ret ? ret->var_type : m->right->var_type;
                        node->type_def = m->right;
                        break;
                    }
                    if (!m && pascal_semantic_pass_active && node->left->var_type == TYPE_INTERFACE &&
                        pascalInterfaceDeclares(node->left->type_def, node->token->value, 0) == 0) {
                        fprintf(stderr, "%s: Compiler error: the interface has no method '%s'.\n",
                                pscalLineName(phLine(node)), pscalPlainName(node->token->value));
                        pascal_semantic_error_count++;
                    }
                }
                /* f2(0) through a procedure variable is of the routine's
                 * result type, so f2(0)(1) and f2(0) + 1 resolve. */
                if (frontendIsPascal() && node->token && node->token->value && !node->left) {
                    AST *vdecl = findStaticDeclarationInASTWithRef(node->token->value, childScopeNode, node, globalProgramNode);
                    AST *vt = NULL;
                    if (vdecl && vdecl->type == AST_VAR_DECL) {
                        vt = vdecl->right;
                    } else if (!procSymbol) {
                        vt = vdecl; /* a unit's variable is found as its type */
                    }
                    vt = vt ? resolveTypeAlias(vt) : NULL;
                    if (vt && vt->type == AST_PROC_PTR_TYPE && vt->right) {
                        AST *ret = resolveTypeAlias(vt->right);
                        node->var_type = ret ? ret->var_type : vt->right->var_type;
                        node->type_def = vt->right;
                        break;
                    }
                }
                if (procSymbol) {
                    node->var_type = procSymbol->type;
                    /* A pointer result keeps its type, so F(x)^.Field resolves. */
                    if (frontendIsPascal() && !node->type_def &&
                        (procSymbol->type == TYPE_POINTER || procSymbol->type == TYPE_RECORD ||
                         procSymbol->type == TYPE_ARRAY) &&
                        procSymbol->type_def && procSymbol->type_def->type == AST_FUNCTION_DECL &&
                        procSymbol->type_def->right) {
                        node->type_def = procSymbol->type_def->right;
                    }
                } else {
                    AST *castType = (node->token && node->child_count == 1 && !isBuiltin(node->token->value))
                                        ? resolveTypeAlias(lookupType(node->token->value)) : NULL;
                    if (castType && castType->type == AST_ENUM_TYPE) {
                        // An enum cast `T(k)` is a T (the compiler converts it).
                        node->var_type = TYPE_ENUM;
                        node->type_def = castType;
                    } else if (castType && castType->type == AST_POINTER_TYPE && frontendIsPascal()) {
                        // PNode(x) is a PNode.
                        node->var_type = TYPE_POINTER;
                        node->type_def = castType;
                    } else if (node->token && node->child_count == 1 && frontendIsPascal() &&
                               pascalIsStringCastName(node->token->value)) {
                        // string(c) is a string.
                        node->var_type = TYPE_STRING;
                    } else if (node->token && node->child_count == 1 && frontendIsPascal() &&
                               !isBuiltin(node->token->value) &&
                               pascalCastTargetType(node->token->value) != TYPE_VOID) {
                        // A value typecast to a standard type, `Integer(c)`, is of that type.
                        node->var_type = pascalCastTargetType(node->token->value);
                    } else if (node->token) {
                         node->var_type = getBuiltinReturnType(node->token->value);
                         /* Byte(x), Word(x) and the like are also builtins:
                          * when the builtin's table gives no result type the
                          * cast's type stands, so `Byte(a) and $0F` is a
                          * bitwise and rather than a Boolean one. */
                         if (node->var_type == TYPE_VOID && frontendIsPascal() &&
                             node->child_count == 1 &&
                             pascalCastTargetType(node->token->value) != TYPE_VOID) {
                             node->var_type = pascalCastTargetType(node->token->value);
                         }
                         /* Free Pascal's UpCase of a string is the string in
                          * capitals (its char form is a char). */
                         if (frontendIsPascal() && node->child_count == 1 && node->children[0] &&
                             isPascalStringType(node->children[0]->var_type) &&
                             strcasecmp(node->token->value, "upcase") == 0) {
                             node->var_type = TYPE_STRING;
                         }
                         if (frontendIsPascal() && !procSymbol) pascalArrayCall(node);
                         /* Copy of a dynamic array is an array of its type. */
                         if (frontendIsPascal() && node->child_count >= 1 && node->children[0] &&
                             node->children[0]->var_type == TYPE_ARRAY &&
                             strcasecmp(node->token->value, "copy") == 0) {
                             node->var_type = TYPE_ARRAY;
                             node->type_def = node->children[0]->type_def;
                         }
                          if (node->var_type == TYPE_VOID && isBuiltin(node->token->value)) {
                              // Known built-in procedure
                          } else if (node->var_type == TYPE_VOID) {
                               #ifdef DEBUG
                               fprintf(stderr, "[Annotate Warning] Call to undeclared procedure/function '%s'.\n", pscalPlainName(node->token->value));
                               #endif
                          }
                     } else {
                          node->var_type = TYPE_VOID;
                     }
                 }
                // Apply record-literal typing for call arguments here. Procedure-
                // pointer compatibility diagnostics only run during the main
                // Pascal semantic pass to avoid duplicate first/second-pass errors.
                 if (procSymbol && procSymbol->type_def && node->child_count > 0) {
                     AST* decl = procSymbol->type_def; // PROCEDURE_DECL or FUNCTION_DECL
                     int expected = decl->child_count;
                     int given = node->child_count;
                     for (int i = 0; i < expected && i < given; ++i) {
                         AST *formal = decl->children[i];
                         AST *actual = node->children[i];
                         if (frontendIsPascal() && formal && formal->type == AST_VAR_DECL && !formal->by_ref) {
                             pascalGiveArrayType(actual, formal->right);
                         }
                         if (formal && actual && actual->type == AST_RECORD_LITERAL) {
                             AST *formalType = formal->right ? resolveTypeAlias(formal->right) : NULL;
                             if (formalType && formalType->type == AST_RECORD_TYPE) {
                                 applyRecordLiteralType(actual, formal->right);
                             }
                         }
                     }
                     /* Delphi and MacPas modes: Apply(Square, 3) passes the
                      * routine Square, as Apply(@Square, 3) does. */
                     if (frontendIsPascal() && pscalLexerBareRoutineValues()) {
                         for (int i = 0; i < expected && i < given; ++i) {
                             AST* formal = decl->children[i];
                             AST* actual = node->children[i];
                             if (!formal || !actual || !actual->token || !actual->token->value || actual->left ||
                                 actual->child_count != 0 ||
                                 (actual->type != AST_PROCEDURE_CALL && actual->type != AST_VARIABLE)) continue;
                             AST* ftype = resolveTypeAlias(formal->right);
                             if (!ftype || ftype->type != AST_PROC_PTR_TYPE) continue;
                             AST* at = actual->type_def ? resolveTypeAlias(actual->type_def) : NULL;
                             if (at && at->type == AST_PROC_PTR_TYPE) continue;   /* a routine variable */
                             Symbol* rs = resolveProcedureSymbolInScope(actual->token->value, actual, globalProgramNode);
                             AST* rdecl = rs ? rs->type_def : NULL;
                             if (!rdecl || (rdecl->type != AST_PROCEDURE_DECL && rdecl->type != AST_FUNCTION_DECL)) continue;
                             AST* addr = newASTNode(AST_ADDR_OF, NULL);
                             AST* name = newASTNode(AST_VARIABLE, actual->token);
                             setLeft(addr, name);
                             addr->parent = node;
                             node->children[i] = addr;
                             freeAST(actual);
                             annotateTypes(addr, currentScopeNode, globalProgramNode);
                         }
                     }
                     if (pascal_semantic_pass_active && given >= expected) {
                         for (int i = 0; i < expected; ++i) {
                             AST* formal = decl->children[i];
                             AST* actual = node->children[i];
                             if (!formal || !actual) continue;
                             AST* ftype = resolveTypeAlias(formal->right);
                             if (ftype && ftype->type == AST_PROC_PTR_TYPE) {
                                 const char* aname = NULL;
                                 if (actual->type == AST_ADDR_OF && actual->left && actual->left->token) {
                                     aname = actual->left->token->value;
                                 } else if (actual->type == AST_PROCEDURE_CALL &&
                                            actual->child_count == 0 &&
                                            actual->token && actual->token->value &&
                                            actual->type_def &&
                                            resolveTypeAlias(actual->type_def) &&
                                            resolveTypeAlias(actual->type_def)->type == AST_PROC_PTR_TYPE) {
                                     aname = actual->token->value;
                                 }

                                 if (aname && actual->type == AST_PROCEDURE_CALL &&
                                     resolveTypeAlias(actual->type_def) != ftype &&
                                     !procPtrTypesHaveSameShape(resolveTypeAlias(actual->type_def), ftype)) {
                                     fprintf(stderr, "Type error: argument %d's procedure type does not match the parameter's.\n", i + 1);
                                     pascal_semantic_error_count++;
                                 } else if (aname) {
                                     Symbol* as = resolveProcedureSymbolInScope(aname, node, globalProgramNode);
                                     if (as && as->type_def && actual->type == AST_PROCEDURE_CALL &&
                                         !verifyProcPointerAgainstDecl(ftype, as->type_def, aname, false)) {
                                         /* MakeAcc or MakeAcc() for a function that returns
                                          * a routine of the parameter's type: it is called,
                                          * as in Free Pascal. */
                                     } else if (as && as->type_def) {
                                         verifyProcPointerAgainstDecl(ftype, as->type_def, aname, true);
                                     } else {
                                         fprintf(stderr, "Type error: '@%s' does not name a known procedure or function.\n", pscalPlainName(aname));
                                         pascal_semantic_error_count++;
                                     }
                                 } else if (actual->type == AST_NIL) {
                                     /* nil passes as it is. */
                                 } else if (actual->type_def && resolveTypeAlias(actual->type_def) &&
                                            resolveTypeAlias(actual->type_def)->type == AST_PROC_PTR_TYPE) {
                                     /* A variable, field or element that holds a routine
                                      * of a procedure type (Funcs[i].F) passes as it is,
                                      * when its type has the parameter's shape. */
                                     AST* atype = resolveTypeAlias(actual->type_def);
                                     if (atype != ftype && !procPtrTypesHaveSameShape(atype, ftype)) {
                                         fprintf(stderr, "Type error: argument %d's procedure type does not match the parameter's.\n", i + 1);
                                         pascal_semantic_error_count++;
                                     }
                                 } else if (actual->type == AST_PROCEDURE_CALL && actual->child_count == 0 &&
                                            !actual->left && actual->token && actual->token->value &&
                                            pascalFunctionReturnsRoutineFor(actual, ftype, globalProgramNode)) {
                                     /* MakeAcc: called, as in Free Pascal. */
                                 } else {
                                     fprintf(stderr, "Type error: expected '@proc' or anonymous routine literal for procedure pointer argument.\n");
                                     pascal_semantic_error_count++;
                                 }
                             }
                         }
                     }
                 }
                // Note: language-specific frontends may handle receiver typing separately.
                /*
                 * Some builtins (e.g., succ/pred) return the same type as
                 * their first argument.  If no explicit return type was
                 * resolved above, infer it from the argument so enum literals
                 * retain their declared type.
                 */
                if (node->token && node->child_count > 0 && node->children[0]) {
                    const char* builtin_name = node->token->value;
                    if (strcasecmp(builtin_name, "succ") == 0 ||
                        strcasecmp(builtin_name, "pred") == 0 ||
                        strcasecmp(builtin_name, "low")  == 0 ||
                        strcasecmp(builtin_name, "high") == 0) {
                        AST* arg = node->children[0];
                        /* What the program calls by a type's name is not the type. */
                        bool names_type = arg->token && arg->token->value && !arg->left && arg->child_count == 0 &&
                                          !findStaticDeclarationInAST(arg->token->value, arg, globalProgramNode);
                        AST* resolved = names_type ? lookupType(arg->token->value) : NULL;
                        if (!resolved) {
                            resolved = arg->type_def;
                        }
                        resolved = resolveTypeAlias(resolved);
                        if ((strcasecmp(builtin_name, "low") == 0 ||
                             strcasecmp(builtin_name, "high") == 0) &&
                            (arg->var_type == TYPE_STRING ||
                             (resolved && resolved->type == AST_ARRAY_TYPE))) {
                            node->var_type = TYPE_INTEGER;
                            node->type_def = lookupType("integer");
                            AST* index = resolved && resolved->type == AST_ARRAY_TYPE ? pascalOrdinalIndexType(resolved) : NULL;
                            if (index) {
                                node->var_type = index->var_type;
                                node->type_def = index;
                            }
                        } else if (resolved) {
                            node->var_type = resolved->var_type;
                            node->type_def = resolved;
                        } else if (names_type) {
                            const char* tn = arg->token->value;
                            if      (strcasecmp(tn, "integer") == 0) node->var_type = TYPE_INTEGER;
                            else if (strcasecmp(tn, "char")    == 0) node->var_type = TYPE_CHAR;
                            else if (strcasecmp(tn, "boolean") == 0) node->var_type = TYPE_BOOLEAN;
                            else if (strcasecmp(tn, "byte")    == 0) node->var_type = TYPE_BYTE;
                            else if (strcasecmp(tn, "word")    == 0) node->var_type = TYPE_WORD;
                            else if (strcasecmp(tn, "int64")   == 0) node->var_type = TYPE_INT64;
                            else if (strcasecmp(tn, "qword") == 0 || strcasecmp(tn, "uint64") == 0)
                                node->var_type = TYPE_UINT64;
                            else if (strcasecmp(tn, "longint") == 0 || strcasecmp(tn, "int32") == 0)
                                node->var_type = TYPE_INT32;
                            else if (strcasecmp(tn, "cardinal") == 0 || strcasecmp(tn, "longword") == 0 ||
                                     strcasecmp(tn, "dword") == 0 || strcasecmp(tn, "uint32") == 0)
                                node->var_type = TYPE_UINT32;
                            else if (strcasecmp(tn, "smallint") == 0 || strcasecmp(tn, "int16") == 0)
                                node->var_type = TYPE_INT16;
                            else if (strcasecmp(tn, "shortint") == 0 || strcasecmp(tn, "int8") == 0)
                                node->var_type = TYPE_INT8;
                            else {
                                node->var_type = arg->var_type;
                                node->type_def = arg->type_def;
                            }
                        } else {
                            node->var_type = arg->var_type;
                            node->type_def = arg->type_def;
                        }
                    } else if (strcasecmp(builtin_name, "ifthen") == 0 && frontendIsPascal() &&
                               node->child_count >= 2 && node->children[1]) {
                        /* The type its values share (vmBuiltinPascalIfThen). */
                        VarType ta = node->children[1]->var_type;
                        VarType tb = node->child_count > 2 && node->children[2] ? node->children[2]->var_type : ta;
                        if (ta == TYPE_STRING || ta == TYPE_CHAR || tb == TYPE_STRING || tb == TYPE_CHAR)
                            node->var_type = TYPE_STRING;
                        else if (isRealType(ta) || isRealType(tb))
                            node->var_type = TYPE_DOUBLE;
                        else if (ta == TYPE_INT64 || ta == TYPE_UINT64 || tb == TYPE_INT64 || tb == TYPE_UINT64)
                            node->var_type = TYPE_INT64;
                        else
                            node->var_type = TYPE_INT32;
                        node->type_def = NULL;
                    } else if (frontendIsPascal() && node->var_type == TYPE_REAL &&
                               (strcasecmp(builtin_name, "max") == 0 || strcasecmp(builtin_name, "min") == 0 ||
                                strcasecmp(builtin_name, "clamp") == 0)) {
                        /* Whole numbers only: a whole number. */
                        bool whole = true, wide = false;
                        for (int i = 0; whole && i < node->child_count; i++) {
                            VarType t = node->children[i] ? node->children[i]->var_type : TYPE_VOID;
                            whole = isIntegerFamilyType(t);
                            wide = wide || t == TYPE_INT64 || t == TYPE_UINT64 || t == TYPE_UINT32;
                        }
                        if (whole) node->var_type = wide ? TYPE_INT64 : TYPE_INTEGER;
                    } else if (strcasecmp(builtin_name, "abs") == 0) {
                        AST* arg = node->children[0];
                        node->var_type = arg->var_type;
                        node->type_def = arg->type_def;
                    }
                }
                break;
            }
            case AST_RECORD_LITERAL:
                if (node->type_def) {
                    applyRecordLiteralType(node, node->type_def);
                } else {
                    node->var_type = TYPE_RECORD;
                }
                break;
            case AST_FIELD_ACCESS: {
                node->var_type = TYPE_VOID;
                /* F.Field: a call the parser typed as a record still needs its record type. */
                if (frontendIsPascal() && node->left && node->left->type == AST_PROCEDURE_CALL &&
                    node->left->var_type == TYPE_RECORD && !node->left->type_def && node->left->token) {
                    Symbol* fs = resolveProcedureSymbolInScope(node->left->token->value, node->left, globalProgramNode);
                    if (fs && fs->type_def && fs->type_def->type == AST_FUNCTION_DECL && fs->type_def->right)
                        node->left->type_def = fs->type_def->right;
                }
                if (node->left && node->left->var_type == TYPE_RECORD && node->left->type_def) {
                    AST* record_definition_node = node->left->type_def;
                    if (record_definition_node->type == AST_TYPE_REFERENCE && record_definition_node->right) {
                        record_definition_node = record_definition_node->right;
                    }
                    while (record_definition_node && record_definition_node->type == AST_TYPE_REFERENCE && record_definition_node->right) {
                        record_definition_node = record_definition_node->right;
                    }
                    if (record_definition_node && record_definition_node->type != AST_RECORD_TYPE) {
                        AST* resolved = resolveTypeAlias(record_definition_node);
                        if (resolved && resolved->type == AST_RECORD_TYPE) record_definition_node = resolved;
                    }
                    while (record_definition_node && record_definition_node->type == AST_RECORD_TYPE) {
                        const char* field_to_find = node->token ? node->token->value : NULL;
                        if (field_to_find) {
                            for (int i = 0; i < record_definition_node->child_count; i++) {
                                AST* field_decl_group = record_definition_node->children[i];
                                if (field_decl_group && field_decl_group->type == AST_VAR_DECL) {
                                    for (int j = 0; j < field_decl_group->child_count; j++) {
                                        AST* field_name_node = field_decl_group->children[j];
                                        if (field_name_node && field_name_node->token &&
                                            strcasecmp(field_name_node->token->value, field_to_find) == 0) {
                                            node->var_type = field_decl_group->var_type;
                                            node->type_def = field_decl_group->right;
                                            goto field_found_annotate;
                                        }
                                    }
                                }
                            }
                            // If not found, follow parent via record_definition_node->extra (TYPE_REFERENCE to parent)
                            AST* parent = record_definition_node->extra;
                            if (parent) {
                                // Resolve parent reference to actual type definition
                                AST* pref = parent;
                                if (pref->type == AST_TYPE_REFERENCE && pref->token && pref->token->value) {
                                    AST* looked = lookupType(pref->token->value);
                                    if (looked) {
                                        record_definition_node = looked;
                                        if (record_definition_node->type == AST_TYPE_REFERENCE && record_definition_node->right)
                                            record_definition_node = record_definition_node->right;
                                        // Continue while-loop to search parent
                                        continue;
                                    }
                                }
                            }
                            #ifdef DEBUG
                            fprintf(stderr, "[Annotate Warning] Field '%s' not found in record type '%s'.\n",
                                    pscalPlainName(field_to_find),
                                    pscalPlainName(node->left->token ? node->left->token->value : "UNKNOWN_RECORD"));
                            #endif
                        }
                        // If we got here without continue, break out of while
                        break;
                    }
                } else if (node->left) { /* ... debug warnings ... */ }
                /* `obj.Name`, `p^.Next`, `iface.Count` with no field of that
                 * name: a parameterless function method, called, as in Free
                 * Pascal (the parser gives `obj.Name()` this same shape). */
                if (frontendIsPascal() && node->left && node->token && node->token->value) {
                    AST* method = pascalFindParameterlessMethod(node->left, node->token->value);
                    if (method) {
                        AST* res = resolveTypeAlias(method->right);
                        node->type = AST_PROCEDURE_CALL;
                        node->type_def = method->right;
                        node->var_type = res ? res->var_type : method->var_type;
                    } else if (pascal_semantic_pass_active && node->left->var_type == TYPE_INTERFACE &&
                               pascalInterfaceDeclares(node->left->type_def, node->token->value, 0) == 0) {
                        fprintf(stderr, "%s: Compiler error: the interface has no method '%s'.\n",
                                pscalLineName(phLine(node)), pscalPlainName(node->token->value));
                        pascal_semantic_error_count++;
                    }
                }
                field_found_annotate:;
                break;
            }
            case AST_DEREFERENCE: {
                node->var_type = TYPE_VOID;
                node->type_def = NULL;
                if (node->left && node->left->type_def) {
                    AST *ptrType = resolveTypeAlias(node->left->type_def);
                    if (ptrType && ptrType->type == AST_POINTER_TYPE && ptrType->right) {
                        AST *baseType = resolveTypeAlias(ptrType->right);
                        if (baseType && baseType->type == AST_VARIABLE && baseType->token && baseType->token->value) {
                            AST *looked = lookupType(baseType->token->value);
                            if (looked) baseType = looked;
                        }
                        if (baseType) {
                            VarType derefType = TYPE_VOID;
                            if (baseType->var_type == TYPE_VOID && baseType->token && baseType->token->value) {
                                const char* tn = baseType->token->value;
                                if      (strcasecmp(tn, "integer") == 0) baseType->var_type = TYPE_INTEGER;
                                else if (strcasecmp(tn, "real")    == 0) baseType->var_type = TYPE_REAL;
                                else if (strcasecmp(tn, "string")  == 0) baseType->var_type = TYPE_STRING;
                                else if (strcasecmp(tn, "char")    == 0) baseType->var_type = TYPE_CHAR;
                                else if (strcasecmp(tn, "boolean") == 0) baseType->var_type = TYPE_BOOLEAN;
                                else if (strcasecmp(tn, "byte")    == 0) baseType->var_type = TYPE_BYTE;
                                else if (strcasecmp(tn, "word")    == 0) baseType->var_type = TYPE_WORD;
                                else {
                                    /* LongInt, Int64, NativeInt, Cardinal, Double ...:
                                     * without a type here `p^ or q^` over
                                     * ^LongInt compiled as a Boolean `or`. */
                                    VarType vt = lookupBuiltinPascalTypeName(tn);
                                    if (vt == TYPE_VOID) vt = phBuiltinTypeName(tn);
                                    derefType = vt; /* this node only: the type node is shared */
                                }
                            }
                            node->var_type = derefType != TYPE_VOID ? derefType : baseType->var_type;
                            node->type_def = baseType;
                        }
                    }
                }
                break;
            }
            case AST_ARRAY_ACCESS: {
                node->var_type = TYPE_VOID;
                node->type_def = NULL;
                /* board[i][j] over array[1..3, 1..3]: Free Pascal reads it as
                 * board[i, j]. Fold the inner access's indexes into this one
                 * while it names fewer than the array's dimensions. */
                if (frontendIsPascal() && node->left && node->left->type == AST_ARRAY_ACCESS &&
                    node->left->left && node->left->child_count > 0) {
                    AST *inner = node->left;
                    AST *at = resolveTypeAlias(inner->left->type_def);
                    if (at && at->type == AST_ARRAY_TYPE && at->child_count > inner->child_count) {
                        int outerCount = node->child_count;
                        AST **outerKids = node->children;
                        node->children = NULL;
                        node->child_count = 0;
                        node->child_capacity = 0;
                        for (int k = 0; k < outerCount; k++) {
                            if (outerKids[k]) addChild(inner, outerKids[k]);
                        }
                        free(outerKids);
                        AST *base = inner->left;
                        inner->left = NULL;
                        node->children = inner->children;
                        node->child_count = inner->child_count;
                        node->child_capacity = inner->child_capacity;
                        inner->children = NULL;
                        inner->child_count = 0;
                        inner->child_capacity = 0;
                        for (int k = 0; k < node->child_count; k++) {
                            if (node->children[k]) node->children[k]->parent = node;
                        }
                        node->left = NULL;
                        freeAST(inner);
                        setLeft(node, base);
                    }
                }
                if (node->left) {
                    AST *arrayType = resolveTypeAlias(node->left->type_def);
                    if (arrayType && arrayType->type == AST_ARRAY_TYPE) {
                        // A single AST_ARRAY_ACCESS node may carry more index
                        // children than the current array level has dimensions
                        // (e.g. a chained `arr[i][j]` over an array-of-arrays /
                        // jagged value, where each bracket peels one level).
                        // Peel one array level per group of consumed indices so
                        // the access resolves to the true scalar element type
                        // instead of an intermediate array/row type.  A flat
                        // multi-dim level (`array[1..3,1..3]`) consumes all of
                        // its dimensions at once and is unaffected.
                        AST *levelType = arrayType;
                        int remaining = node->child_count > 0 ? node->child_count : 1;
                        AST *elemType = resolveTypeAlias(levelType->right);
                        while (levelType && levelType->type == AST_ARRAY_TYPE && remaining > 0) {
                            int level_dims = levelType->child_count > 0 ? levelType->child_count : 1;
                            remaining -= level_dims;
                            elemType = resolveTypeAlias(levelType->right);
                            if (remaining > 0 && elemType && elemType->type == AST_ARRAY_TYPE) {
                                levelType = elemType;
                            } else {
                                break;
                            }
                        }
                        if (remaining < 0 && frontendIsPascal() && levelType->type == AST_ARRAY_TYPE &&
                            levelType->var_type != TYPE_SET) {
                            elemType = pascalRowType(levelType, levelType->child_count + remaining);
                        }
                        if (elemType) {
                            node->type_def = elemType;
                            if (elemType->type == AST_POINTER_TYPE) {
                                node->var_type = TYPE_POINTER;
                            } else {
                                node->var_type = elemType->var_type;
                            }
                        }
                    } else if (node->left->var_type == TYPE_STRING) {
                        // Special case: indexing into a byte string yields a char
                        node->var_type = TYPE_CHAR;
                        node->type_def = lookupType("char");
                    } else if (node->left->var_type == TYPE_UNICODE_STRING) {
                        // Indexing into a Unicode string yields a widechar
                        node->var_type = TYPE_WIDECHAR;
                        node->type_def = lookupType("widechar");
                    }
                }
                break;
            }
            // Adding types for literals if not set by parser (though parser usually does)
            case AST_NUMBER:
                node->var_type = (node->token && node->token->type == TOKEN_REAL_CONST) ? TYPE_REAL : TYPE_INTEGER;
                break;
            case AST_STRING:
                /* A node the frontend parser already typed is kept as-is; only an
                 * untyped literal is inferred below. Including TYPE_STRING here is
                 * what lets a double-quoted single char (rea/aether's "x", typed
                 * STRING by the parser) stay a 1-char string instead of being
                 * demoted to Char. Pascal/clike char literals are TYPE_CHAR, so they
                 * are unaffected. */
                if (node->var_type == TYPE_CHAR || node->var_type == TYPE_WIDECHAR ||
                    node->var_type == TYPE_UNICODE_STRING || node->var_type == TYPE_STRING) {
                    break;
                }
                if (node->token && node->token->value) {
                    size_t literal_len = (node->i_val > 0) ? (size_t)node->i_val
                                                : strlen(node->token->value);
                    if (literal_len == 1) {
                        node->var_type = TYPE_CHAR;
                        node->type_def = lookupType("char");
                        break;
                    } else {
                        uint32_t codepoint = 0;
                        size_t advance = 0;
                        if (decodeUtf8Codepoint(node->token->value, literal_len, &codepoint, &advance) &&
                            advance == literal_len) {
                            node->var_type = TYPE_WIDECHAR;
                            node->type_def = lookupType("widechar");
                            break;
                        }
                    }
                }
                node->var_type = TYPE_STRING;
                break;
            case AST_BOOLEAN:
                node->var_type = TYPE_BOOLEAN;
                break;
            case AST_NIL:
                node->var_type = TYPE_NIL; // Or TYPE_POINTER if nil is a generic pointer type
                break;
            case AST_ASSIGN: {
                if (node->left && node->right) {
                    AST* lhs = node->left;
                    AST* rhs = node->right;
                    AST* lhsType = resolveTypeAlias(lhs->type_def);
                    /* `b := next` with b an Integer: Free Pascal calls a
                     * parameterless function variable here. */
                    if (frontendIsPascal() && lhs->var_type != TYPE_POINTER && lhs->var_type != TYPE_UNKNOWN &&
                        lhs->var_type != TYPE_VOID && !(lhsType && lhsType->type == AST_PROC_PTR_TYPE)) {
                        pascalAutoCallProcVar(rhs);
                    }
                    if (rhs->type == AST_RECORD_LITERAL && lhsType && lhsType->type == AST_RECORD_TYPE) {
                        applyRecordLiteralType(rhs, lhs->type_def ? lhs->type_def : lhsType);
                    }
                    if (frontendIsPascal()) pascalGiveArrayType(rhs, lhs->type_def);
                    node->var_type = lhs->var_type;
                    node->type_def = lhs->type_def;

                    // Minimal semantic check: procedure-pointer assignment
                    if (!lhsType && lhs->token && lhs->token->value) {
                        Symbol *lhsProc = resolveProcedureSymbolInScope(lhs->token->value, node, globalProgramNode);
                        if (lhsProc && lhsProc->type_def) {
                            AST *retType = lhsProc->type_def->right;
                            lhsType = resolveTypeAlias(retType);
                        }
                    }
                    if (lhsType && lhsType->type == AST_PROC_PTR_TYPE) {
                        bool rhsIsProcPointer = false;
                        if (rhs->type == AST_ADDR_OF && rhs->left && rhs->left->token) {
                            const char* pname = rhs->left->token->value;
                            Symbol* psym = resolveProcedureSymbolInScope(pname, node, globalProgramNode);
                            if (psym && psym->type_def) {
                                rhsIsProcPointer = true;
                                verifyProcPointerAgainstDecl(lhsType, psym->type_def, pname, true);
                            } else {
                                fprintf(stderr, "Type error: '@%s' does not name a known procedure or function.\n", pscalPlainName(pname));
                                pascal_semantic_error_count++;
                            }
                        } else {
                            // `f := MakeFn` with MakeFn a parameterless
                            // function whose result is a procedure value:
                            // a call, as in Free Pascal, not MakeFn's address.
                            if (rhs->type == AST_VARIABLE && rhs->token && rhs->token->value &&
                                !lookupGlobalSymbol(rhs->token->value)) {
                                AST* decl = findStaticDeclarationInASTWithRef(rhs->token->value, childScopeNode,
                                                                              rhs, globalProgramNode);
                                Symbol* fsym = (decl && decl->type == AST_VAR_DECL) ? NULL :
                                    resolveProcedureSymbolInScope(rhs->token->value, node, globalProgramNode);
                                AST* fdecl = fsym ? fsym->type_def : NULL;
                                bool noParams = fdecl && fdecl->type == AST_FUNCTION_DECL;
                                for (int pi = 0; noParams && pi < fdecl->child_count; pi++) {
                                    if (fdecl->children[pi] && fdecl->children[pi]->type == AST_VAR_DECL) {
                                        noParams = false;
                                    }
                                }
                                AST* fres = noParams ? resolveTypeAlias(fdecl->right) : NULL;
                                if (fres && fres->type == AST_PROC_PTR_TYPE) {
                                    rhs->type = AST_PROCEDURE_CALL;
                                    rhs->var_type = TYPE_POINTER;
                                    rhs->type_def = fres;
                                }
                            }
                            AST* rhsType = resolveTypeAlias(rhs->type_def);
                            if (!rhsType && rhs->type == AST_VARIABLE && rhs->token && rhs->token->value) {
                                /* Not lookupSymbol, which ends the program: inside a
                                 * routine literal a sibling local (`r.st := b`) is
                                 * found only in the enclosing declarations. */
                                AST* rdecl = findStaticDeclarationInASTWithRef(rhs->token->value, childScopeNode,
                                                                               rhs, globalProgramNode);
                                if (rdecl && rdecl->type == AST_VAR_DECL && rdecl->right) {
                                    rhsType = resolveTypeAlias(rdecl->right);
                                } else {
                                    Symbol* rhsSym = lookupGlobalSymbol(rhs->token->value);
                                    if (rhsSym && rhsSym->type_def) {
                                        rhsType = resolveTypeAlias(rhsSym->type_def);
                                    }
                                }
                            }

                            if (!rhsType && rhs->token && rhs->token->value && rhs->type == AST_PROCEDURE_CALL && rhs->child_count == 0) {
                                const char *callName = rhs->token->value;
                                Symbol* rhsProc = resolveProcedureSymbolInScope(callName, node, globalProgramNode);
                                if (rhsProc && rhsProc->type_def) {
                                    AST *resolvedProcType = resolveTypeAlias(rhsProc->type_def);
                                    AST *resolvedReturnType = resolvedProcType ?
                                            resolveTypeAlias(resolvedProcType->right) : NULL;

                                    bool returnIsProcPointer = resolvedReturnType &&
                                            resolvedReturnType->type == AST_PROC_PTR_TYPE;

                                    if (!returnIsProcPointer) {
                                        verifyProcPointerAgainstDecl(lhsType, rhsProc->type_def, callName, true);
                                    }

                                    if (returnIsProcPointer) {
                                        rhsIsProcPointer = true;
                                        rhs->var_type = TYPE_POINTER;
                                        rhs->type_def = resolvedReturnType;
                                        verifyProcPointerTypesCompatible(lhsType, resolvedReturnType);
                                    } else {
                                        rhsIsProcPointer = true;
                                        AST *designator = newASTNode(AST_VARIABLE, rhs->token);
                                        if (rhs->token) {
                                            freeToken(rhs->token);
                                            rhs->token = NULL;
                                        }
                                        rhs->type = AST_ADDR_OF;
                                        rhs->var_type = TYPE_POINTER;
                                        rhs->type_def = lhsType;
                                        setLeft(rhs, designator);
                                    }
                                }
                            }

                            // A call, with arguments or through a procedure
                            // variable, whose result is a procedure value:
                            // `l2 := l1(2)`, `f := Compose(g, h)`.
                            if (!rhsIsProcPointer && !rhsType && rhs->type == AST_PROCEDURE_CALL &&
                                rhs->token && rhs->token->value) {
                                AST *calleeType = NULL;
                                Symbol* rhsProc = resolveProcedureSymbolInScope(rhs->token->value, node, globalProgramNode);
                                if (rhsProc && rhsProc->type_def) {
                                    calleeType = resolveTypeAlias(rhsProc->type_def);
                                } else {
                                    Symbol* rhsVar = lookupGlobalSymbol(rhs->token->value);
                                    if (rhsVar && rhsVar->type_def) {
                                        calleeType = resolveTypeAlias(rhsVar->type_def);
                                    } else {
                                        AST* decl = findStaticDeclarationInASTWithRef(rhs->token->value, childScopeNode,
                                                                                      rhs, globalProgramNode);
                                        if (decl && decl->type == AST_VAR_DECL) {
                                            calleeType = resolveTypeAlias(decl->right);
                                        }
                                    }
                                }
                                AST *calleeResult = calleeType ? resolveTypeAlias(calleeType->right) : NULL;
                                if (calleeResult && calleeResult->type == AST_PROC_PTR_TYPE) {
                                    rhsIsProcPointer = true;
                                    if (!rhs->type_def) {
                                        rhs->type_def = calleeResult;
                                    }
                                    verifyProcPointerTypesCompatible(lhsType, calleeResult);
                                }
                            }

                            if (!rhsIsProcPointer) {
                                if (rhsType && rhsType->type == AST_PROC_PTR_TYPE) {
                                    rhsIsProcPointer = true;
                                    verifyProcPointerTypesCompatible(lhsType, rhsType);
                                } else if (rhs->var_type == TYPE_POINTER) {
                                    rhsIsProcPointer = true;
                                } else if (rhs->type == AST_NIL || rhs->var_type == TYPE_NIL) {
                                    /* `cb := nil` clears a procedure variable, as in Pascal. */
                                    rhsIsProcPointer = true;
                                }
                            }
                        }

                        // Only a value of a known other type is an error: an
                        // element, a field, a method result or a recursive
                        // call can be a procedure value this pass can't type.
                        if (!rhsIsProcPointer) {
                            switch (rhs->var_type) {
                                case TYPE_UNKNOWN:
                                case TYPE_VOID:
                                case TYPE_POINTER:
                                case TYPE_NIL:
                                    break;
                                default:
                                    fprintf(stderr, "%s: Type error: expected '@proc' on right-hand side of proc pointer assignment.\n",
                                            pscalLineName(lhs->token ? lhs->token->line : 0));
                                    pascal_semantic_error_count++;
                                    break;
                            }
                        }
                    }
                }
                break;
            }
            default:
                 break;
        }
    }

    if (LDBL_MANT_DIG > DBL_MANT_DIG && (frontendIsPascal() || frontendIsRea())) {
        numbersBecomeExtended(node, childScopeNode, globalProgramNode);
    }
}

VarType getBuiltinReturnType(const char* name) {
    if (!name) return TYPE_VOID;

    /*
     * This function is used as a fallback when a built-in routine was not
     * explicitly registered in the procedure table (for example, when running
     * the front-end tools directly).  Previously it only recognised a couple
     * of routines which meant many math functions defaulted to TYPE_VOID and
     * produced "UNKNOWN_VAR_TYPE" compile errors.  Populate the mapping with
     * the common built-ins so their return types can be inferred.
     */

    /* What the units SysUtils and Dos call */
    if (strcasecmp(name, "__pas_find_names") == 0) return TYPE_STRING;
    if (strcasecmp(name, "__pas_file_info") == 0 || strcasecmp(name, "__pas_local_seconds") == 0) return TYPE_INT64;

    /* Character and ordinal helpers */
    if (strcasecmp(name, "chr")  == 0) return TYPE_CHAR;
    if (strcasecmp(name, "ord")  == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "odd")  == 0) return TYPE_BOOLEAN;
    if (strcasecmp(name, "pollkey") == 0) return TYPE_INTEGER;

    /* CLike-style cast helpers */
    if (strcasecmp(name, "int") == 0 || strcasecmp(name, "toint") == 0) return TYPE_INT64;
    if (strcasecmp(name, "double") == 0 || strcasecmp(name, "todouble") == 0) return TYPE_DOUBLE;
    if (strcasecmp(name, "float") == 0 || strcasecmp(name, "tofloat") == 0) return TYPE_FLOAT;
    if (strcasecmp(name, "char") == 0 || strcasecmp(name, "tochar") == 0) return TYPE_CHAR;
    if (strcasecmp(name, "bool") == 0 || strcasecmp(name, "tobool") == 0) return TYPE_BOOLEAN;

    if (strcasecmp(name, "realtimeclock") == 0) return TYPE_DOUBLE;

    /* Math routines returning REAL */
    if (strcasecmp(name, "cos")   == 0 ||
        strcasecmp(name, "sin")   == 0 ||
        strcasecmp(name, "tan")   == 0 ||
        strcasecmp(name, "sqrt")  == 0 ||
        strcasecmp(name, "ln")    == 0 ||
        strcasecmp(name, "exp")   == 0 ||
        strcasecmp(name, "real")  == 0 ||
        strcasecmp(name, "arctan") == 0 ||
        strcasecmp(name, "arctan2") == 0 ||
        strcasecmp(name, "atan2")  == 0 ||
        strcasecmp(name, "arcsin") == 0 ||
        strcasecmp(name, "arccos") == 0 ||
        strcasecmp(name, "cotan")  == 0 ||
        strcasecmp(name, "power")  == 0 ||
        strcasecmp(name, "pow")    == 0 ||
        strcasecmp(name, "log10")  == 0 ||
        strcasecmp(name, "sinh")   == 0 ||
        strcasecmp(name, "cosh")   == 0 ||
        strcasecmp(name, "tanh")   == 0 ||
        strcasecmp(name, "max")    == 0 ||
        strcasecmp(name, "min")    == 0 ||
        strcasecmp(name, "clamp")  == 0 ||
        strcasecmp(name, "frac")   == 0) {
        return TYPE_REAL;
    }

    /* Math routines returning INTEGER */
    /*
     * `abs` is intentionally omitted here because it returns the same
     * type as its argument.  Its return type is inferred during AST
     * annotation based on the provided parameter.
     */
    if (strcasecmp(name, "round")     == 0 ||
        strcasecmp(name, "trunc")     == 0 ||
        strcasecmp(name, "random")    == 0 ||
        strcasecmp(name, "ioresult")  == 0 ||
        strcasecmp(name, "getfattr")  == 0 ||
        strcasecmp(name, "__remove")  == 0 ||
        strcasecmp(name, "__rename")  == 0 ||
        strcasecmp(name, "filesize")  == 0 ||
        strcasecmp(name, "filepos")   == 0 ||
        strcasecmp(name, "paramcount")== 0 ||
        strcasecmp(name, "length")    == 0 ||
        strcasecmp(name, "pos")       == 0 ||
        strcasecmp(name, "sizeof")    == 0 ||
        strcasecmp(name, "screencols")== 0 ||
        strcasecmp(name, "screenrows")== 0 ||
        strcasecmp(name, "wherex")    == 0 ||
        strcasecmp(name, "wherey")    == 0 ||
        strcasecmp(name, "getmaxx")   == 0 ||
        strcasecmp(name, "getmaxy")   == 0 ||
        strcasecmp(name, "mutex")     == 0 ||
        strcasecmp(name, "rcmutex")   == 0 ||
        strcasecmp(name, "floor")     == 0 ||
        strcasecmp(name, "ceil")      == 0 ||
        strcasecmp(name, "lo")        == 0 ||
        strcasecmp(name, "hi")        == 0) {
        return TYPE_INTEGER;
    }

    /* Pascal's thread, atomic and bit routines */
    static const struct { const char *name; VarType type; } kBitRoutines[] = {
        {"__pas_to_pointer", TYPE_POINTER},
        {"__pas_pointer_value", TYPE_UINT64},
        /* Free Pascal's PChar routines (Strings, SysUtils) */
        {"__cl_alloc", TYPE_POINTER},
        {"__cl_typed", TYPE_POINTER},
        {"__cl_realloc", TYPE_POINTER},
        {"__cl_memcpy", TYPE_POINTER},
        {"__cl_memset", TYPE_POINTER},
        {"__cl_element", TYPE_POINTER},
        {"__cl_memcmp", TYPE_INT32},
        {"__cl_sprintf", TYPE_INT32},
        {"__cl_scan", TYPE_INT32},
        {"__rea_caught", TYPE_BOOLEAN},
        {"__rea_index_first", TYPE_INT64},
        {"__rea_index_last", TYPE_INT64},
        {"__cl_errno", TYPE_INT32},
        {"__cl_file", TYPE_INT32},
        {"__cl_text", TYPE_INT64},
        {"__cl_fgets", TYPE_INT64},
        {"__cl_fread", TYPE_INT64},
        {"__cl_fwrite", TYPE_INT64},
        {"__cl_number", TYPE_INT64},
        {"__cl_clock", TYPE_INT64},
        {"__cl_real", TYPE_DOUBLE},
        {"__cl_math", TYPE_DOUBLE},
        {"__cl_fopen", TYPE_FILE},
        {"__pas_to_pchar", TYPE_POINTER},   {"__pas_pchar_to_string", TYPE_STRING},
        {"strpas", TYPE_STRING},            {"strlen", TYPE_INT64},
        {"comparetext", TYPE_INTEGER},      {"comparestr", TYPE_INTEGER},
        {"ansicomparetext", TYPE_INTEGER},  {"ansicomparestr", TYPE_INTEGER},
        {"syserrormessage", TYPE_STRING},
        {"__pas_view_pointer", TYPE_POINTER},
        {"__pas_float_to_str_f", TYPE_STRING},
        {"__pas_shift", TYPE_INT64},
        {"__pas_randseed", TYPE_UINT32},   {"__pas_mt_random", TYPE_INT64},
        {"__pas_mt_random_real", TYPE_REAL},
        {"__pas_fmt_settings", TYPE_STRING},
        {"strcopy", TYPE_POINTER},          {"strpcopy", TYPE_POINTER},
        {"strlcopy", TYPE_POINTER},         {"strplcopy", TYPE_POINTER},
        {"strcat", TYPE_POINTER},           {"strend", TYPE_POINTER},
        {"strscan", TYPE_POINTER},          {"strpos", TYPE_POINTER},
        {"strupper", TYPE_POINTER},         {"strlower", TYPE_POINTER},
        {"strnew", TYPE_POINTER},           {"stralloc", TYPE_POINTER},
        {"strcomp", TYPE_INTEGER},          {"stricomp", TYPE_INTEGER},
        {"strlcomp", TYPE_INTEGER},         {"strlicomp", TYPE_INTEGER},
        {"beginthread", TYPE_UINT64},
        {"getcurrentthreadid", TYPE_UINT64},
        {"waitforthreadterminate", TYPE_UINT32},
        {"closethread", TYPE_UINT32},
        {"interlockedincrement", TYPE_INTEGER},
        {"interlockeddecrement", TYPE_INTEGER},
        {"interlockedexchange", TYPE_INTEGER},
        {"interlockedexchangeadd", TYPE_INTEGER},
        {"interlockedcompareexchange", TYPE_INTEGER},
        {"interlockedincrement64", TYPE_INT64},
        {"interlockeddecrement64", TYPE_INT64},
        {"interlockedexchange64", TYPE_INT64},
        {"interlockedexchangeadd64", TYPE_INT64},
        {"interlockedcompareexchange64", TYPE_INT64},
        {"bsfbyte", TYPE_INTEGER},
        {"bsfword", TYPE_INTEGER},
        {"bsfdword", TYPE_INTEGER},
        {"bsfqword", TYPE_INTEGER},
        {"bsrbyte", TYPE_INTEGER},
        {"bsrword", TYPE_INTEGER},
        {"bsrdword", TYPE_INTEGER},
        {"bsrqword", TYPE_INTEGER},
        {"rolbyte", TYPE_BYTE},
        {"rolword", TYPE_WORD},
        {"roldword", TYPE_UINT32},
        {"rolqword", TYPE_UINT64},
        {"rorbyte", TYPE_BYTE},
        {"rorword", TYPE_WORD},
        {"rordword", TYPE_UINT32},
        {"rorqword", TYPE_UINT64},
        {"sarshortint", TYPE_INT8},
        {"sarsmallint", TYPE_INT16},
        {"sarlongint", TYPE_INT32},
        {"sarint64", TYPE_INT64},
        {"popcnt", TYPE_INTEGER},
        {"indexbyte", TYPE_INT64}, {"indexchar", TYPE_INT64}, {"indexchar0", TYPE_INT64},
        {"indexword", TYPE_INT64}, {"indexdword", TYPE_INT64}, {"indexqword", TYPE_INT64},
        {"comparebyte", TYPE_INT64}, {"comparechar", TYPE_INT64}, {"comparechar0", TYPE_INT64},
        {"compareword", TYPE_INT64}, {"comparedword", TYPE_INT64},
    };
    for (size_t i = 0; i < sizeof(kBitRoutines) / sizeof(kBitRoutines[0]); i++) {
        if (strcasecmp(name, kBitRoutines[i].name) == 0) return kBitRoutines[i].type;
    }

    /* String producing helpers */
    if (strcasecmp(name, "formatfloat") == 0 ||
        strcasecmp(name, "format")    == 0 ||
        strcasecmp(name, "inttostr")  == 0 ||
        strcasecmp(name, "realtostr") == 0 ||
        strcasecmp(name, "paramstr")  == 0 ||
        strcasecmp(name, "copy")      == 0 ||
        strcasecmp(name, "trim")      == 0 ||
        strcasecmp(name, "stringofchar") == 0 ||
        strcasecmp(name, "hexstr")    == 0 ||
        strcasecmp(name, "concat")    == 0 ||
        strcasecmp(name, "binstr")    == 0 ||
        strcasecmp(name, "mstreambuffer") == 0 ||
        strcasecmp(name, "systeminfo") == 0) {
        return TYPE_STRING;
    }

    /* The standard-library helpers of ext_builtins/strings/stdlib.c, by their
     * engine names (Aether's front end aliases `upper` to `aether_upper`). */
    if (strcasecmp(name, "aether_upper") == 0 || strcasecmp(name, "aether_lower") == 0 ||
        strcasecmp(name, "aether_replace") == 0 || strcasecmp(name, "aether_repeat") == 0 ||
        strcasecmp(name, "aether_join") == 0 || strcasecmp(name, "aether_read_file") == 0 ||
        strcasecmp(name, "aether_try_read_file_text") == 0 ||
        strcasecmp(name, "aether_read_line") == 0 || strcasecmp(name, "aether_read_all_stdin") == 0 ||
        strcasecmp(name, "aether_now_text") == 0 || strcasecmp(name, "aether_json_escape") == 0 ||
        strcasecmp(name, "aether_int_to_hex") == 0 || strcasecmp(name, "aether_int_to_bin") == 0 ||
        strcasecmp(name, "aether_toon_encode") == 0) {
        return TYPE_STRING;
    }
    if (strcasecmp(name, "aether_contains") == 0 || strcasecmp(name, "aether_starts_with") == 0 ||
        strcasecmp(name, "aether_ends_with") == 0 || strcasecmp(name, "aether_delete_file") == 0 ||
        strcasecmp(name, "aether_rename_file") == 0 || strcasecmp(name, "aetherparseintok") == 0 ||
        strcasecmp(name, "aetherparserealok") == 0 ||
        strcasecmp(name, "aether_is_digit") == 0 || strcasecmp(name, "aether_is_alpha") == 0 ||
        strcasecmp(name, "aether_is_alnum") == 0 || strcasecmp(name, "aether_is_space") == 0 ||
        strcasecmp(name, "aether_is_upper") == 0 || strcasecmp(name, "aether_is_lower") == 0 ||
        strcasecmp(name, "aether_same") == 0 || strcasecmp(name, "aether_last_io_ok") == 0 ||
        strcasecmp(name, "aether_try_write_file") == 0 || strcasecmp(name, "aether_try_append_file") == 0 ||
        strcasecmp(name, "aether_try_mstream_save") == 0) {
        return TYPE_BOOLEAN;
    }
    if (strcasecmp(name, "aether_index_of") == 0 || strcasecmp(name, "aether_count") == 0 ||
        strcasecmp(name, "aether_clock_ms") == 0 || strcasecmp(name, "aether_mstream_length") == 0 ||
        strcasecmp(name, "aether_monotonic_ms") == 0 || strcasecmp(name, "aether_bit_count") == 0 ||
        strcasecmp(name, "aetherparseintvalue") == 0 ||
        strcasecmp(name, "aether_try_sqlite_exec") == 0 ||
        strcasecmp(name, "aether_try_sqlite_prepare") == 0 ||
        strcasecmp(name, "aether_mstream_byte_at") == 0 || strcasecmp(name, "aether_binary_search") == 0 ||
        strcasecmp(name, "aether_lower_bound") == 0 || strcasecmp(name, "aether_cpu_count") == 0) {
        return TYPE_INT64;
    }
    if (strcasecmp(name, "aether_round_to") == 0 || strcasecmp(name, "aetherparserealvalue") == 0) {
        return TYPE_DOUBLE;
    }
    if (strcasecmp(name, "aether_mstream_load") == 0) return TYPE_MEMORYSTREAM;
    if (strcasecmp(name, "aether_mstream_bytes") == 0 || strcasecmp(name, "aether_unique") == 0 ||
        strcasecmp(name, "yyjsongetkeys") == 0) return TYPE_ARRAY;
    /* Maps (D68). aether_map_get/aether_map_get_or are generic: the Aether
     * front end types the call node with the map's value type. */
    if (strcasecmp(name, "aether_map_has") == 0) return TYPE_BOOLEAN;
    if (strcasecmp(name, "aether_map_length") == 0) return TYPE_INT64;
    if (strcasecmp(name, "aether_map_keys") == 0 || strcasecmp(name, "aether_map_values") == 0)
        return TYPE_ARRAY;
    if (strcasecmp(name, "aether_map_of") == 0) return TYPE_MAP;

    /* Memory stream helpers */
    if (strcasecmp(name, "mstreamcreate") == 0) return TYPE_MEMORYSTREAM;
    if (strcasecmp(name, "mstreamloadfromfile") == 0) return TYPE_BOOLEAN;

    /* Threading helpers (new API) */
    if (strcasecmp(name, "createthread") == 0) return TYPE_THREAD;
    if (strcasecmp(name, "waitforthread") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "threadsetname") == 0) return TYPE_BOOLEAN;
    if (strcasecmp(name, "threadlookup") == 0) return TYPE_INTEGER;

    /* HTTP session helpers */
    if (strcasecmp(name, "httpsession") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httprequest") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httprequesttofile") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httprequestasync") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httprequestasynctofile") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httpisdone") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httptryawait") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httpcancel") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httpgetasyncprogress") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httpgetasynctotal") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httpawait") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "httperrorcode") == 0) return TYPE_INTEGER;
    if (strcasecmp(name, "strinsert") == 0 || strcasecmp(name, "strdelete") == 0) return TYPE_STRING;
    if (strcasecmp(name, "httpgetheader") == 0) return TYPE_STRING;
    if (strcasecmp(name, "httpgetlastheaders") == 0) return TYPE_STRING;
    if (strcasecmp(name, "httplasterror") == 0) return TYPE_STRING;

    /* yyjson value getters. Without these a getter passed straight to a user
     * procedure annotated as VOID and failed the exact argument check. The
     * handle and integer getters stay unlisted: a VOID argument already
     * matches an integer parameter. */
    if (strcasecmp(name, "yyjsongetstring") == 0 ||
        strcasecmp(name, "yyjsongetstringor") == 0 ||
        strcasecmp(name, "yyjsongettype") == 0) {
        return TYPE_STRING;
    }
    if (strcasecmp(name, "yyjsongetnumber") == 0 ||
        strcasecmp(name, "yyjsongetnumberor") == 0) {
        return TYPE_REAL;
    }
    if (strcasecmp(name, "yyjsongetbool") == 0 ||
        strcasecmp(name, "yyjsongetboolor") == 0 ||
        strcasecmp(name, "yyjsonhaskey") == 0 ||
        strcasecmp(name, "yyjsonhasindex") == 0 ||
        strcasecmp(name, "yyjsonisnull") == 0) {
        return TYPE_BOOLEAN;
    }

    /* ReadKey and UpCase return a single character */
    if (strcasecmp(name, "readkey") == 0 ||
        strcasecmp(name, "upcase")  == 0) {
        return TYPE_CHAR;
    }

    return TYPE_VOID;
}

typedef struct {
    AST *original;
    AST *copy;
} ASTCopyPair;

/* The nodes copied so far, by the address of the original: a node that is reached twice, as a call's
 * receiver is, gets one copy. An open hash table that is at most half full; most copies are of a type
 * with a few nodes, and stay in `few`. */
typedef struct {
    ASTCopyPair few[32];
    ASTCopyPair *slots;
    size_t count;
    size_t capacity; /* a power of two */
} ASTCopyContext;

static ASTCopyPair *copiedNodeSlot(ASTCopyPair *slots, size_t capacity, const AST *original) {
    size_t at = (size_t)(((uint64_t)(uintptr_t)original * UINT64_C(0x9E3779B97F4A7C15)) >> 32) & (capacity - 1);
    while (slots[at].original && slots[at].original != original) at = (at + 1) & (capacity - 1);
    return &slots[at];
}

static AST *lookupCopiedNode(ASTCopyContext *ctx, AST *original) {
    return original ? copiedNodeSlot(ctx->slots, ctx->capacity, original)->copy : NULL;
}

static bool registerCopiedNode(ASTCopyContext *ctx, AST *original, AST *copy) {
    if (ctx->count * 2 >= ctx->capacity) {
        size_t capacity = ctx->capacity * 4;
        ASTCopyPair *slots = calloc(capacity, sizeof(ASTCopyPair));
        if (!slots) return false;
        for (size_t i = 0; i < ctx->capacity; i++) {
            if (ctx->slots[i].original) *copiedNodeSlot(slots, capacity, ctx->slots[i].original) = ctx->slots[i];
        }
        if (ctx->slots != ctx->few) free(ctx->slots);
        ctx->slots = slots;
        ctx->capacity = capacity;
    }
    ASTCopyPair *slot = copiedNodeSlot(ctx->slots, ctx->capacity, original);
    slot->original = original;
    slot->copy = copy;
    ctx->count++;
    return true;
}

static AST *copyASTRecursive(AST *node, ASTCopyContext *ctx) {
    if (!node || astNoRoomFor(node)) return NULL;

    AST *memo = lookupCopiedNode(ctx, node);
    if (memo) {
        return memo;
    }

    AST *newNode = newASTNode(node->type, node->token);
    if (!newNode) {
        return NULL;
    }
    newNode->freed = false;

    newNode->var_type = node->var_type;
    newNode->by_ref = node->by_ref;
    newNode->is_const_param = node->is_const_param;
    newNode->is_global_scope = node->is_global_scope;
    newNode->is_inline = node->is_inline;
    newNode->is_forward_decl = node->is_forward_decl;
    newNode->open_arrays_rebased = node->open_arrays_rebased;
    newNode->untyped_param = node->untyped_param;
    newNode->bare_name = node->bare_name;
    newNode->is_absolute = node->is_absolute;
    newNode->pas_checks = node->pas_checks;
    newNode->depth = node->depth;
    newNode->is_virtual = node->is_virtual;
    newNode->i_val = node->i_val;
    if (node->type == AST_USES_CLAUSE && node->unit_list) { // each frees its own
        newNode->unit_list = createList();
        for (ListNode *unit = node->unit_list->head; unit; unit = unit->next) listAppend(newNode->unit_list, unit->value);
    }
    newNode->symbol_table = node->symbol_table;
    newNode->type_def = NULL;

    if (!registerCopiedNode(ctx, node, newNode)) {
        freeAST(newNode);
        EXIT_FAILURE_HANDLER();
        return NULL;
    }

    AST *copiedLeft = copyASTRecursive(astOwnLeft(node), ctx);
    AST *copiedExtra = copyASTRecursive(node->extra, ctx);
    AST *copiedRight = NULL;

    if (node->type == AST_TYPE_REFERENCE) {
        copiedRight = node->right;
    } else {
        copiedRight = copyASTRecursive(node->right, ctx);
    }

    if (astOwnLeft(node) && !copiedLeft) {
        freeAST(newNode);
        return NULL;
    }
    if (node->extra && !copiedExtra) {
        freeAST(newNode);
        return NULL;
    }
    if (node->right && node->type != AST_TYPE_REFERENCE && !copiedRight) {
        freeAST(newNode);
        return NULL;
    }

    newNode->left = copiedLeft;
    if (newNode->left) newNode->left->parent = newNode;

    newNode->right = copiedRight;
    if (newNode->right && node->type != AST_TYPE_REFERENCE) {
        newNode->right->parent = newNode;
    }

    newNode->extra = copiedExtra;
    if (newNode->extra) newNode->extra->parent = newNode;

    if (node->type_def) {
        if (node->type_def == node->right) {
            newNode->type_def = newNode->right;
        } else {
            AST *resolved = lookupCopiedNode(ctx, node->type_def);
            newNode->type_def = resolved ? resolved : node->type_def;
        }
    }

    if (node->child_count > 0 && node->children) {
        newNode->child_capacity = node->child_count;
        newNode->child_count = node->child_count;
        newNode->children = malloc(sizeof(AST*) * newNode->child_capacity);
        if (!newNode->children) {
            freeAST(newNode);
            EXIT_FAILURE_HANDLER();
            return NULL;
        }
        for (int i = 0; i < newNode->child_count; i++) {
            newNode->children[i] = NULL;
        }
        for (int i = 0; i < node->child_count; i++) {
            AST *childCopy = copyASTRecursive(node->children[i], ctx);
            if (node->children[i] && !childCopy) {
                for (int j = 0; j <= i; j++) {
                    if (newNode->children[j]) freeAST(newNode->children[j]);
                }
                free(newNode->children);
                newNode->children = NULL;
                newNode->child_count = 0;
                newNode->child_capacity = 0;
                freeAST(newNode);
                return NULL;
            }
            newNode->children[i] = childCopy;
            if (newNode->children[i]) newNode->children[i]->parent = newNode;
        }
    } else {
        newNode->children = NULL;
        newNode->child_count = 0;
        newNode->child_capacity = 0;
    }

    return newNode;
}

AST *copyAST(AST *node) {
    if (!node) return NULL;
    ASTCopyContext ctx;
    memset(ctx.few, 0, sizeof(ctx.few));
    ctx.slots = ctx.few;
    ctx.count = 0;
    ctx.capacity = sizeof(ctx.few) / sizeof(ctx.few[0]);
    AST *result = copyASTRecursive(node, &ctx);
    if (ctx.slots != ctx.few) free(ctx.slots);
    return result;
}

bool verifyASTLinks(AST *node, AST *expectedParent) {
     if (!node || astNoRoomFor(node)) return true;
     bool links_ok = true;
     #ifdef DEBUG
     fprintf(stderr, "[VERIFY_CHECK] Node %p (Type: %s, Token: '%s'), Actual Parent: %p, Expected Parent Param: %p\n",
             (void*)node, astTypeToString(node->type),
             pscalPlainName((node->token && node->token->value) ? node->token->value : "NULL"),
             (void*)node->parent, (void*)expectedParent);
     #endif
     if (node->parent != expectedParent) {
         fprintf(stderr, "AST Link Error: Node %p (Type: %s, Token: '%s') has parent %p, but expected %p\n",
                 (void*)node, astTypeToString(node->type),
                 pscalPlainName((node->token && node->token->value) ? node->token->value : "NULL"),
                 (void*)node->parent, (void*)expectedParent);
         links_ok = false;
     }
     if (!verifyASTLinks(astOwnLeft(node), node)) links_ok = false;
     if (!verifyASTLinks(node->right, node)) links_ok = false;
     if (!verifyASTLinks(node->extra, node)) links_ok = false;
     if (node->children) {
         for (int i = 0; i < node->child_count; i++) {
             if (node->children[i]) {
                  #ifdef DEBUG
                  fprintf(stderr, "[VERIFY_RECURSE] Calling verify for Child %d of Node %p. Child Node: %p, Passing Expected Parent: %p\n",
                          i, (void*)node, (void*)node->children[i], (void*)node);
                  #endif
                  if (!verifyASTLinks(node->children[i], node)) links_ok = false;
             }
         }
     }
     return links_ok;
}

void freeTypeTableASTNodes(void) {
     TypeEntry *entry = type_table;
     pscalNoteTypeTablesChanged(); // lookupTypeCached results may name these nodes
     #ifdef DEBUG
     fprintf(stderr, "[DEBUG] freeTypeTableASTNodes: Starting cleanup of type definition ASTs.\n");
     #endif
     while (entry) {
         if (entry->typeAST) {
             #ifdef DEBUG
             fprintf(stderr, "[DEBUG]  - Freeing AST for type '%s' at %p\n",
                     entry->name ? entry->name : "?", (void*)entry->typeAST);
             #endif
             /* Unlink BEFORE freeing. freeAST() refuses to release any node
              * still reachable from type_table, so clearing the entry first is
              * what lets the free actually happen -- freeing first and clearing
              * afterwards (as this did) tripped that guard on every entry and
              * released nothing.
              *
              * Deliberately per-entry rather than NULLing every entry up front:
              * the guard keeps protecting the entries not yet reached, so if
              * this subtree aliases another entry's still-linked root it bails
              * out there and that root is freed on its own iteration instead of
              * being freed twice. */
             AST *typeAST = entry->typeAST;
             typeEntryTakes(entry, NULL);
             freeAST(typeAST);
         }
         entry = entry->next;
     }
     #ifdef DEBUG
     fprintf(stderr, "[DEBUG] freeTypeTableASTNodes: Finished cleanup.\n");
     #endif
}

// --- JSON DUMPING FUNCTIONS ---

// Helper to escape strings for JSON
static void escapeJSONText(FILE *out, const char *str, size_t length) {
    fputc('"', out);
    for (const char *end = str + length; str < end; str++) {
        switch (*str) {
            case '"':  fprintf(out, "\\\""); break;
            case '\\': fprintf(out, "\\\\"); break;
            case '\b': fprintf(out, "\\b");  break;
            case '\f': fprintf(out, "\\f");  break;
            case '\n': fprintf(out, "\\n");  break;
            case '\r': fprintf(out, "\\r");  break;
            case '\t': fprintf(out, "\\t");  break;
            default:
                if ((unsigned char)*str < 32 || *str == 127) { // Control characters or DEL
                    fprintf(out, "\\u%04x", (unsigned char)*str);
                } else {
                    fputc(*str, out);
                }
                break;
        }
    }
    fputc('"', out);
}

static void escapeJSONString(FILE *out, const char *str) {
    if (str) escapeJSONText(out, str, strlen(str));
    else fprintf(out, "null");
}

// Forward declaration for the recursive helper
static void dumpASTJSONRecursive(AST *node, FILE *outFile, int indentLevel, bool isLastChildInList);

static void printJSONIndent(FILE *outFile, int indentLevel) {
    for (int i = 0; i < indentLevel; ++i) {
        fprintf(outFile, "  ");
    }
}

// Public function to initiate JSON dump
void dumpASTJSON(AST *node, FILE *outFile) {
    if (!node || !outFile) {
        if (outFile) fprintf(outFile, "null");
        return;
    }
    dumpASTJSONRecursive(node, outFile, 0, true);
    fprintf(outFile, "\n"); // Ensure a final newline
}

static void dumpASTJSONRecursive(AST *node, FILE *outFile, int indentLevel, bool isLastChildInList) {
    if (!node || astNoRoomFor(node)) {
        printJSONIndent(outFile, indentLevel);
        fprintf(outFile, "null");
        if (!isLastChildInList) fprintf(outFile, ",");
        fprintf(outFile, "\n");
        return;
    }

    printJSONIndent(outFile, indentLevel);
    fprintf(outFile, "{\n");

    int nextIndent = indentLevel + 1;
    bool first_field_has_been_printed = false;

    #define PRINT_JSON_FIELD_SEPARATOR() \
        if (first_field_has_been_printed) { fprintf(outFile, ",\n"); } \
        else { fprintf(outFile, "\n"); first_field_has_been_printed = true; }

    // --- 1. Common Node Attributes ---
    PRINT_JSON_FIELD_SEPARATOR();
    printJSONIndent(outFile, nextIndent);
    fprintf(outFile, "\"node_type\": \"%s\"", astTypeToString(node->type));

    if (node->token) {
        PRINT_JSON_FIELD_SEPARATOR();
        printJSONIndent(outFile, nextIndent);
        fprintf(outFile, "\"token\": {\n");
        printJSONIndent(outFile, nextIndent + 1);
        fprintf(outFile, "  \"type\": \"%s\",\n", tokenTypeToString(node->token->type));
        printJSONIndent(outFile, nextIndent + 1);
        fprintf(outFile, "  \"value\": ");
        if (node->type == AST_STRING && node->token->value) { // it may have a NUL in it
            size_t length = strlen(node->token->value);
            escapeJSONText(outFile, node->token->value, node->token->length > length ? node->token->length : length);
        } else {
            escapeJSONString(outFile, node->token->value);
        }
        if (node->token->display) {
            fprintf(outFile, ",\n");
            printJSONIndent(outFile, nextIndent + 1);
            fprintf(outFile, "  \"display\": ");
            escapeJSONString(outFile, node->token->display);
        }
        if (node->token->line > 0) {
            fprintf(outFile, ",\n");
            printJSONIndent(outFile, nextIndent + 1);
            fprintf(outFile, "  \"line\": %d", pscalPlainLine(node->token->line));
        }
        fprintf(outFile, "\n");
        printJSONIndent(outFile, nextIndent);
        fprintf(outFile, "}");
    }

    #define PRINT_JSON_FIELD(...) \
        do { \
            PRINT_JSON_FIELD_SEPARATOR(); \
            printJSONIndent(outFile, nextIndent); \
            fprintf(outFile, __VA_ARGS__); \
        } while (0)

    PRINT_JSON_FIELD("\"var_type_annotated\": \"%s\"", varTypeToString(node->var_type));
    if (node->var_type == TYPE_FLOAT || node->var_type == TYPE_DOUBLE) { // They share a name
        PRINT_JSON_FIELD("\"var_type_id\": %d", (int)node->var_type);
    }

    bool is_routine = node->type == AST_PROCEDURE_DECL || node->type == AST_FUNCTION_DECL;
    bool is_parameter = node->type == AST_VAR_DECL && node->parent &&
                        (node->parent->type == AST_PROCEDURE_DECL || node->parent->type == AST_FUNCTION_DECL);
    if (is_parameter || node->by_ref) PRINT_JSON_FIELD("\"by_ref\": %s", node->by_ref ? "true" : "false");
    if (node->is_const_param) PRINT_JSON_FIELD("\"is_const_param\": true");
    if (node->type == AST_ENUM_VALUE || node->type == AST_NUMBER || node->i_val) {
        PRINT_JSON_FIELD("\"i_val\": %d", node->i_val);
    }
    if (is_routine) PRINT_JSON_FIELD("\"is_inline\": %s", node->is_inline ? "true" : "false");
    if (node->is_virtual) PRINT_JSON_FIELD("\"is_virtual\": true");
    if (node->is_forward_decl) PRINT_JSON_FIELD("\"is_forward_decl\": true");
    if (node->pas_checks) PRINT_JSON_FIELD("\"pas_checks\": %d", node->pas_checks);
    // --- End Common Node Attributes ---


    // --- 2. Child Nodes & Specific Structures ---
    if (node->type == AST_PROGRAM) {
        if (node->left) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"program_name_node\": \n");
            dumpASTJSONRecursive(node->left, outFile, nextIndent, true);
        }
        if (node->right) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"main_block\": \n");
            dumpASTJSONRecursive(node->right, outFile, nextIndent, true);
        }
        if (node->child_count > 0 && node->children) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"uses_clauses\": [\n");
            for (int i = 0; i < node->child_count; i++) {
                dumpASTJSONRecursive(node->children[i], outFile, nextIndent + 1, (i == node->child_count - 1));
            }
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "]");
        }
    } else if (node->type == AST_BLOCK) {
        PRINT_JSON_FIELD("\"is_global_scope\": %s", node->is_global_scope ? "true" : "false");

        PRINT_JSON_FIELD_SEPARATOR();
        printJSONIndent(outFile, nextIndent);
        fprintf(outFile, "\"declarations\": ");
        if (node->child_count > 0 && node->children[0]) {
            fprintf(outFile, "\n");
            dumpASTJSONRecursive(node->children[0], outFile, nextIndent, true);
        } else {
            fprintf(outFile, "null");
        }

        PRINT_JSON_FIELD_SEPARATOR();
        printJSONIndent(outFile, nextIndent);
        fprintf(outFile, "\"body\": ");
        if (node->child_count > 1 && node->children[1]) {
            fprintf(outFile, "\n");
            dumpASTJSONRecursive(node->children[1], outFile, nextIndent, true);
        } else {
            fprintf(outFile, "null");
        }
    } else if (node->type == AST_USES_CLAUSE) {
        if (node->unit_list && node->unit_list->size > 0) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"unit_list\": [\n");
            ListNode *current_unit = node->unit_list->head;
            bool first_in_array = true;
            while(current_unit) {
                if (!first_in_array) { fprintf(outFile, ",\n"); } else { fprintf(outFile, "\n"); }
                printJSONIndent(outFile, nextIndent + 1);
                escapeJSONString(outFile, current_unit->value);
                first_in_array = false;
                current_unit = current_unit->next;
            }
            fprintf(outFile, "\n");
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "]");
        }
    } else {
        if (node->left) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"left\": \n");
            dumpASTJSONRecursive(node->left, outFile, nextIndent, true);
        }
        // A method call's receiver, which is also its first child, is written once.
        int first = astOwnLeft(node) == node->left ? 0 : 1;
        if (first) PRINT_JSON_FIELD("\"left_is_first_child\": true");
        // A named type is written where it is declared, not again wherever it is used.
        if (node->right && !(node->type == AST_TYPE_REFERENCE && node->token)) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"right\": \n");
            dumpASTJSONRecursive(node->right, outFile, nextIndent, true);
        }
        if (node->extra) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"extra\": \n");
            dumpASTJSONRecursive(node->extra, outFile, nextIndent, true);
        }
        
        if (node->child_count > first && node->children) {
            PRINT_JSON_FIELD_SEPARATOR();
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "\"children\": [\n");
            for (int i = first; i < node->child_count; i++) {
                dumpASTJSONRecursive(node->children[i], outFile, nextIndent + 1, (i == node->child_count - 1));
            }
            printJSONIndent(outFile, nextIndent);
            fprintf(outFile, "]");
        }
    }
    // --- End Child Nodes & Specific Structures ---

    fprintf(outFile, "\n");
    printJSONIndent(outFile, indentLevel);
    fprintf(outFile, "}");

    if (!isLastChildInList) {
        fprintf(outFile, ",");
    }
    fprintf(outFile, "\n");
}
