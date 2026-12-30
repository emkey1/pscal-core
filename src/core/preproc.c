#include "core/preproc.h"
#include "ast/ast.h"
#include "backend_ast/builtin.h"
#include "common/frontend_kind.h"
#include "core/globals.h"
#include "core/utils.h"
#include "ext_builtins/registry.h"
#include <ctype.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    bool outer_active;
    bool branch_taken;
    bool seen_else;
    int line; /* of the directive that opened it */
    const char *opened_by;
} IfState;

/* The #ifs around the line being read. Out of memory, one of them would go unnoticed. */
typedef struct {
    IfState *levels;
    int depth;
    int capacity;
} IfStack;

static void pushIf(IfStack *stack, bool outer_active, bool taken, int line, const char *opened_by) {
    if (stack->depth == stack->capacity) {
        int capacity = stack->capacity ? stack->capacity * 2 : 16;
        IfState *grown = (IfState *)realloc(stack->levels, sizeof(IfState) * (size_t)capacity);
        if (!grown) return;
        stack->levels = grown;
        stack->capacity = capacity;
    }
    stack->levels[stack->depth++] = (IfState){outer_active, taken, false, line, opened_by};
}

static bool isDefinedSimple(const char *name, const char **defines, int count) {
    if (!name || !*name || !defines) {
        return false;
    }
    for (int i = 0; i < count; ++i) {
        if (defines[i] && strcmp(defines[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static bool evaluateExtendedCondition(const char *arg, bool *handled) {
    if (handled) {
        *handled = false;
    }
    if (!arg) {
        return false;
    }

    const char *p = arg;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (strncasecmp(p, "extended", 8) != 0 || (p[8] && !isspace((unsigned char)p[8]))) {
        return false;
    }
    p += 8;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (handled) {
        *handled = true;
    }
    if (!*p) {
        return false;
    }

    const char *cat_start = p;
    while (*p && !isspace((unsigned char)*p)) {
        p++;
    }
    size_t cat_len = (size_t)(p - cat_start);
    if (cat_len == 0) {
        return false;
    }
    char *category = (char *)malloc(cat_len + 1);
    if (!category) {
        return false;
    }
    memcpy(category, cat_start, cat_len);
    category[cat_len] = '\0';

    while (*p && isspace((unsigned char)*p)) {
        p++;
    }

    char *function = NULL;
    if (*p && !(p[0] == '/' && (p[1] == '/' || p[1] == '*'))) {
        const char *fn_start = p;
        while (*p && !isspace((unsigned char)*p)) {
            p++;
        }
        size_t fn_len = (size_t)(p - fn_start);
        if (fn_len > 0) {
            function = (char *)malloc(fn_len + 1);
            if (!function) {
                free(category);
                return false;
            }
            memcpy(function, fn_start, fn_len);
            function[fn_len] = '\0';
        }
    }

    registerExtendedBuiltins();

    bool present = extBuiltinHasCategory(category) &&
                   !extBuiltinCategoryHiddenFromFrontend(category);
    if (present && function) {
        present = extBuiltinHasFunction(category, function);
    }

    free(category);
    if (function) {
        free(function);
    }
    return present;
}

bool preprocConditionHolds(const char *arg, const char **defines, int define_count) {
    if (!arg) {
        return false;
    }

    bool handled = false;
    bool extended_result = evaluateExtendedCondition(arg, &handled);
    if (handled) {
        return extended_result;
    }

    const char *p = arg;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (!*p) {
        return false;
    }
    const char *name_start = p;
    while (*p && !isspace((unsigned char)*p)) {
        p++;
    }
    size_t name_len = (size_t)(p - name_start);
    if (name_len == 0) {
        return false;
    }
    char *name = (char *)malloc(name_len + 1);
    if (!name) {
        return false;
    }
    memcpy(name, name_start, name_len);
    name[name_len] = '\0';
    bool defined = isDefinedSimple(name, defines, define_count);
    free(name);
    return defined;
}

/* The next word of a condition, or NULL at its end or at a comment behind it. */
static const char *conditionWord(const char **at, size_t *length) {
    const char *p = *at;
    while (isspace((unsigned char)*p)) p++;
    if (!*p || *p == '{' || strncmp(p, "//", 2) == 0 || strncmp(p, "/*", 2) == 0 || strncmp(p, "(*", 2) == 0) return NULL;
    const char *word = p;
    while (*p && !isspace((unsigned char)*p)) p++;
    *length = (size_t)(p - word);
    *at = p;
    return word;
}

bool preprocConditionIsWrong(const char *directive, const char *arg, char *text, size_t size) {
    size_t length = 0;
    const char *at = arg ? arg : "";
    const char *word = conditionWord(&at, &length);
    if (word && length == 8 && strncasecmp(word, "extended", 8) == 0) {
        word = conditionWord(&at, &length);
        if (word) conditionWord(&at, &length); /* the function, which may be left out */
        if (!word) {
            snprintf(text, size, "#%s extended needs the name of a group of built-ins, as in '#%s extended math'",
                     directive, directive);
            return true;
        }
    }
    if (!word) {
        snprintf(text, size, "#%s needs a name to look for", directive);
        return true;
    }
    word = conditionWord(&at, &length);
    if (!word) return false;
    snprintf(text, size, "'%.*s' is too much here: #%s takes one name, or 'extended', a group and a routine",
             (int)(length > 40 ? 40 : length), word, directive);
    return true;
}

/* The comment a line leaves open: kind 0 for none, '*' for C's, '{' or '(' for Pascal's, which nest. */
typedef struct {
    char kind;
    int level;
} OpenComment;

static void scanComments(const char *at, const char *end, OpenComment *open) {
    bool pascal = frontendIsPascal();
    while (at < end) {
        char next = at + 1 < end ? at[1] : '\0';
        if (open->kind == '{' || open->kind == '(') {
            bool closes = open->kind == '{' ? *at == '}' : *at == '*' && next == ')';
            bool opens = open->kind == '{' ? *at == '{' : *at == '(' && next == '*';
            at += open->kind == '(' && (closes || opens) ? 2 : 1;
            if (opens) open->level++;
            if (closes && --open->level == 0) open->kind = 0;
        } else if (open->kind) {
            bool closes = *at == '*' && next == '/';
            at += closes ? 2 : 1;
            if (closes) open->kind = 0;
        } else if (*at == '/' && next == '/') {
            return;
        } else if (*at == '\'' || (*at == '"' && !pascal)) {
            char quote = *at++;
            while (at < end && *at != quote) at += *at == '\\' && !pascal ? 2 : 1;
            at++;
        } else if (pascal ? *at == '{' || (*at == '(' && next == '*') : *at == '/' && next == '*') {
            *open = (OpenComment){*at == '/' ? '*' : *at, 1};
            at += *at == '{' ? 1 : 2;
        } else {
            at++;
        }
    }
}

static void noteFault(PreprocFault *fault, int line, const char *format, const char *word) {
    if (!fault || fault->line > 0) return;
    fault->line = line;
    snprintf(fault->text, sizeof(fault->text), format, word);
}

char *preprocessConditionals(const char *source, const char **defines, int define_count, PreprocFault *fault) {
    if (fault) *fault = (PreprocFault){0};
    if (!source) {
        return NULL;
    }
    size_t len = strlen(source);
    char *out = (char *)malloc(len + 1);
    if (!out) {
        return NULL;
    }
    size_t out_pos = 0;

    IfStack ifs = {0};
    OpenComment comment = {0, 0};
    bool emit = true;
    int line = 0;

    const char *p = source;
    while (*p) {
        const char *line_start = p;
        while (*p && *p != '\n') {
            p++;
        }
        const char *line_end = p;
        line++;

        bool keep = emit;
        const char *trim = line_start;
        while (trim < line_end && (*trim == ' ' || *trim == '\t')) {
            trim++;
        }

        if (trim < line_end && *trim == '#' && !comment.kind) {
            trim++;
            while (trim < line_end && isspace((unsigned char)*trim)) {
                trim++;
            }
            const char *word_start = trim;
            while (trim < line_end && isalpha((unsigned char)*trim)) {
                trim++;
            }
            static const char *const words[] = {"ifdef", "ifndef", "if", "elif", "elseif", "else", "endif", NULL};
            const char *directive = NULL; /* NULL: `#import`, or a character of Pascal's such as #13 */
            for (int i = 0; words[i] && !directive; i++) {
                if (strlen(words[i]) == (size_t)(trim - word_start) &&
                    strncmp(words[i], word_start, (size_t)(trim - word_start)) == 0) directive = words[i];
            }

            char *arg = directive ? (char *)malloc((size_t)(line_end - trim) + 1) : NULL;
            if (arg) {
                memcpy(arg, trim, (size_t)(line_end - trim));
                arg[line_end - trim] = '\0';
                keep = false;
                bool opens = directive[0] == 'i';
                bool tests = opens || strcmp(directive, "elif") == 0 || strcmp(directive, "elseif") == 0;
                IfState *st = !opens && ifs.depth > 0 ? &ifs.levels[ifs.depth - 1] : NULL;
                char why[sizeof(fault->text)];
                if (strcmp(directive, "if") == 0) {
                    noteFault(fault, line, "#%s is not supported: use #ifdef or #ifndef", directive);
                } else if (tests && preprocConditionIsWrong(directive, arg, why, sizeof(why))) {
                    noteFault(fault, line, "%s", why);
                }
                if (opens) {
                    bool cond = emit && preprocConditionHolds(arg, defines, define_count) == (directive[2] == 'd');
                    pushIf(&ifs, emit, cond, line, directive);
                    emit = cond;
                } else if (!st) {
                    noteFault(fault, line, "no #ifdef for this #%s", directive);
                } else if (strcmp(directive, "endif") == 0) {
                    emit = st->outer_active;
                    ifs.depth--;
                } else {
                    if (st->seen_else) noteFault(fault, line, "a second #else, or a branch after it: #%s", directive);
                    st->seen_else = !tests;
                    emit = st->outer_active && !st->branch_taken &&
                           (!tests || preprocConditionHolds(arg, defines, define_count));
                    if (emit) st->branch_taken = true;
                }
                free(arg);
            }
        }
        if (keep) {
            size_t copy_len = (size_t)(line_end - line_start);
            memcpy(out + out_pos, line_start, copy_len);
            out_pos += copy_len;
        }
        scanComments(line_start, line_end, &comment);
        if (*p == '\n') {
            out[out_pos++] = '\n';
            p++;
        }
    }
    if (ifs.depth > 0) {
        const IfState *st = &ifs.levels[ifs.depth - 1];
        noteFault(fault, st->line, "this #%s has no #endif", st->opened_by);
    }

    out[out_pos] = '\0';
    free(ifs.levels);
    return out;
}

/* ---- Free Pascal conditional compilation ---- */

typedef struct {
    char name[64];
    char value[64];
} PasMacro;

typedef struct {
    PasMacro *macros;
    int count;
    int cap;
    /* `Name = <integer>` constants seen in active text, for {$IF Name > 1}. */
    PasMacro *consts;
    int const_count;
    int const_cap;
} PasDefs;

static void pasLower(char *dst, const char *src, size_t n, size_t cap) {
    size_t i = 0;
    for (; i < n && i + 1 < cap; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

static PasMacro *pasFind(PasMacro *list, int count, const char *lname) {
    for (int i = 0; i < count; i++) {
        if (strcmp(list[i].name, lname) == 0) return &list[i];
    }
    return NULL;
}

static void pasSet(PasMacro **list, int *count, int *cap, const char *name, size_t nlen,
                   const char *value) {
    char lname[64];
    pasLower(lname, name, nlen, sizeof(lname));
    PasMacro *m = pasFind(*list, *count, lname);
    if (!m) {
        if (*count == *cap) {
            int ncap = *cap ? *cap * 2 : 32;
            PasMacro *grown = (PasMacro *)realloc(*list, (size_t)ncap * sizeof(PasMacro));
            if (!grown) return;
            *list = grown;
            *cap = ncap;
        }
        m = &(*list)[(*count)++];
        snprintf(m->name, sizeof(m->name), "%s", lname);
    }
    snprintf(m->value, sizeof(m->value), "%s", value ? value : "");
}

static void pasUnset(PasDefs *d, const char *name, size_t nlen) {
    char lname[64];
    pasLower(lname, name, nlen, sizeof(lname));
    for (int i = 0; i < d->count; i++) {
        if (strcmp(d->macros[i].name, lname) == 0) {
            d->macros[i] = d->macros[--d->count];
            return;
        }
    }
}

/* ---- {$IF} expressions: Free Pascal's operators over integers, with
 * defined(), undefined(), declared() and names (a macro's value, or an
 * integer constant the program declared). ---- */

typedef struct {
    const char *p;
    PasDefs *defs;
    bool ok;
    bool too_deep;
} PasExpr;

static void pasSkipWs(PasExpr *e) {
    while (*e->p && isspace((unsigned char)*e->p)) e->p++;
}

static bool pasWord(PasExpr *e, const char *w) {
    pasSkipWs(e);
    size_t n = strlen(w);
    if (strncasecmp(e->p, w, n) == 0 && !isalnum((unsigned char)e->p[n]) && e->p[n] != '_') {
        e->p += n;
        return true;
    }
    return false;
}

static bool pasSym(PasExpr *e, const char *sym) {
    pasSkipWs(e);
    size_t n = strlen(sym);
    if (strncmp(e->p, sym, n) == 0) {
        e->p += n;
        return true;
    }
    return false;
}

static size_t pasIdent(PasExpr *e, const char **start) {
    pasSkipWs(e);
    const char *s = e->p;
    if (!(isalpha((unsigned char)*s) || *s == '_')) return 0;
    while (isalnum((unsigned char)*e->p) || *e->p == '_') e->p++;
    *start = s;
    return (size_t)(e->p - s);
}

static long long pasExprOr(PasExpr *e);

static long long pasValueOfName(PasExpr *e, const char *name, size_t n) {
    char lname[64];
    pasLower(lname, name, n, sizeof(lname));
    if (strcmp(lname, "true") == 0) return 1;
    if (strcmp(lname, "false") == 0) return 0;
    PasMacro *m = pasFind(e->defs->macros, e->defs->count, lname);
    if (m && m->value[0]) return strtoll(m->value, NULL, 0);
    PasMacro *c = pasFind(e->defs->consts, e->defs->const_count, lname);
    if (c) return strtoll(c->value, NULL, 0);
    e->ok = false; /* a name Free Pascal would know and this pass does not */
    return 0;
}

static long long pasExprFactor(PasExpr *e) {
    if (pscalStackLow()) {
        e->ok = false;
        e->too_deep = true;
        e->p += strlen(e->p);
        return 0;
    }
    pasSkipWs(e);
    /* and, or, xor and not work on the bits, as in Free Pascal; a truth
     * value is 0 or 1, so `not` of one is the other. */
    if (pasWord(e, "not")) { long long x = pasExprFactor(e); return (x == 0 || x == 1) ? !x : ~x; }
    if (pasSym(e, "-")) return -pasExprFactor(e);
    if (pasSym(e, "+")) return pasExprFactor(e);
    if (pasSym(e, "(")) {
        long long v = pasExprOr(e);
        if (!pasSym(e, ")")) e->ok = false;
        return v;
    }
    if (*e->p == '$') {
        e->p++;
        return strtoll(e->p, (char **)&e->p, 16);
    }
    if (isdigit((unsigned char)*e->p)) {
        return strtoll(e->p, (char **)&e->p, 10);
    }
    const char *name = NULL;
    size_t n = pasIdent(e, &name);
    if (!n) {
        e->ok = false;
        return 0;
    }
    if (n == 6 && strncasecmp(name, "sizeof", 6) == 0) {
        /* SizeOf of a standard type, as SizeOf gives it in the program;
         * any other is left to the compiler. */
        const char *arg = NULL;
        size_t an = 0;
        if (!pasSym(e, "(") || !(an = pasIdent(e, &arg)) || !pasSym(e, ")")) {
            e->ok = false;
            return 0;
        }
        static const struct { const char *name; int size; } sizes[] = {
            {"pointer", 8}, {"codepointer", 8}, {"ptruint", 8}, {"ptrint", 8},
            {"nativeint", 8}, {"nativeuint", 8}, {"sizeint", 8}, {"sizeuint", 8},
            {"int64", 8}, {"qword", 8}, {"uint64", 8}, {"double", 8}, {"real", 8},
            {"currency", 8}, {"comp", 8}, {"pchar", 8},
            {"integer", 4}, {"longint", 4}, {"longword", 4}, {"cardinal", 4},
            {"dword", 4}, {"int32", 4}, {"uint32", 4}, {"single", 4},
            {"smallint", 2}, {"word", 2}, {"int16", 2}, {"uint16", 2}, {"widechar", 2},
            {"byte", 1}, {"shortint", 1}, {"int8", 1}, {"uint8", 1}, {"char", 1},
            {"ansichar", 1}, {"boolean", 1}, {"bytebool", 1},
        };
        char larg[64];
        pasLower(larg, arg, an, sizeof(larg));
        if (pasFind(e->defs->consts, e->defs->const_count, larg)) {
            e->ok = false; /* the program's own name */
            return 0;
        }
        for (size_t k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
            if (strcmp(larg, sizes[k].name) == 0) return sizes[k].size;
        }
        e->ok = false;
        return 0;
    }
    bool isDefined = (n == 7 && strncasecmp(name, "defined", 7) == 0);
    bool isUndefined = (n == 9 && strncasecmp(name, "undefined", 9) == 0);
    bool isDeclared = (n == 8 && strncasecmp(name, "declared", 8) == 0);
    if (isDefined || isUndefined || isDeclared) {
        if (!pasSym(e, "(")) {
            e->ok = false;
            return 0;
        }
        const char *arg = NULL;
        size_t an = pasIdent(e, &arg);
        if (!an || !pasSym(e, ")")) {
            e->ok = false;
            return 0;
        }
        char larg[64];
        pasLower(larg, arg, an, sizeof(larg));
        if (isDeclared) {
            if (pasFind(e->defs->consts, e->defs->const_count, larg)) return 1;
            e->ok = false; /* only the compiler knows the rest */
            return 0;
        }
        bool def = pasFind(e->defs->macros, e->defs->count, larg) != NULL;
        return isDefined ? def : !def;
    }
    return pasValueOfName(e, name, n);
}

static long long pasExprTerm(PasExpr *e) {
    long long v = pasExprFactor(e);
    for (;;) {
        if (pasSym(e, "*")) v *= pasExprFactor(e);
        else if (pasWord(e, "div")) { long long r = pasExprFactor(e); v = r ? v / r : 0; }
        else if (pasWord(e, "mod")) { long long r = pasExprFactor(e); v = r ? v % r : 0; }
        else if (pasWord(e, "shl")) { long long r = pasExprFactor(e); v = (r >= 0 && r < 64) ? (long long)((unsigned long long)v << r) : 0; }
        else if (pasWord(e, "shr")) { long long r = pasExprFactor(e); v = (r >= 0 && r < 64) ? (long long)((unsigned long long)v >> r) : 0; }
        else if (pasWord(e, "and")) { long long r = pasExprFactor(e); v &= r; }
        else return v;
    }
}

static long long pasExprSimple(PasExpr *e) {
    long long v = pasExprTerm(e);
    for (;;) {
        if (pasSym(e, "+")) v += pasExprTerm(e);
        else if (pasSym(e, "-")) v -= pasExprTerm(e);
        else if (pasWord(e, "or")) { long long r = pasExprTerm(e); v |= r; }
        else if (pasWord(e, "xor")) { long long r = pasExprTerm(e); v ^= r; }
        else return v;
    }
}

static long long pasExprOr(PasExpr *e) {
    long long v = pasExprSimple(e);
    pasSkipWs(e);
    if (pasSym(e, "<=")) return v <= pasExprSimple(e);
    if (pasSym(e, ">=")) return v >= pasExprSimple(e);
    if (pasSym(e, "<>")) return v != pasExprSimple(e);
    if (pasSym(e, "<")) return v < pasExprSimple(e);
    if (pasSym(e, ">")) return v > pasExprSimple(e);
    if (pasSym(e, "=")) return v == pasExprSimple(e);
    return v;
}

/* The condition of the $IF or $ELSEIF at source[at]; false when it uses something this pass
 * cannot evaluate. */
static bool pasEvalIf(const char *text, PasDefs *defs, const char *source, size_t at) {
    PasExpr e = {.p = text, .defs = defs, .ok = true};
    long long v = pasExprOr(&e);
    pasSkipWs(&e);
    if (*e.p) e.ok = false;
    if (e.too_deep) {
        int line = 1;
        for (size_t i = 0; i < at; i++) line += source[i] == '\n';
        astNoteTooDeep(line); /* the parser reports it */
    }
    return e.ok && v != 0;
}

static void pasPredefine(PasDefs *d) {
    static const char *const flags[] = {
        "FPC", "PSCAL", "VER3", "VER3_2", "VER3_2_2", "ENDIAN_LITTLE", "FPC_LITTLE_ENDIAN",
        "CPU64", "CPUINT64", "UNIX", "FPC_HAS_FEATURE_CONSOLEIO", "FPC_HAS_FEATURE_TEXTIO",
        "FPC_HAS_TYPE_DOUBLE", "FPC_HAS_TYPE_SINGLE",
        "FPC_HAS_FEATURE_ANSISTRINGS", "FPC_HAS_FEATURE_EXCEPTIONS",
        "FPC_HAS_FEATURE_DYNARRAYS", "FPC_HAS_FEATURE_FILEIO",
        /* Currency is a 64-bit count of ten-thousandths on every target, as in
         * Free Pascal on arm64. */
        "FPC_CURRENCY_IS_INT64",
#if defined(__APPLE__)
        /* Free Pascal's Darwin code is always position independent. */
        "DARWIN", "BSD", "FPC_PIC",
#elif defined(__linux__)
        "LINUX",
#endif
#if defined(__aarch64__) || defined(__arm64__)
        "CPUAARCH64", "CPUARM64",
#elif defined(__x86_64__)
        "CPUX86_64", "CPUAMD64", "CPU86_64", "FPC_HAS_TYPE_EXTENDED",
#endif
        NULL
    };
    for (int i = 0; flags[i]; i++) {
        pasSet(&d->macros, &d->count, &d->cap, flags[i], strlen(flags[i]), "");
    }
    static const char *const valued[][2] = {
        {"FPC_VERSION", "3"}, {"FPC_RELEASE", "2"}, {"FPC_PATCH", "2"},
        {"FPC_FULLVERSION", "30202"},
    };
    for (size_t i = 0; i < sizeof(valued) / sizeof(valued[0]); i++) {
        pasSet(&d->macros, &d->count, &d->cap, valued[i][0], strlen(valued[i][0]), valued[i][1]);
    }
}

/* Record `Name = 123;` (an integer constant) from active program text. */
static void pasNoteConstant(PasDefs *d, const char *text, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (isalpha((unsigned char)text[i]) || text[i] == '_') {
            size_t s = i;
            while (i < len && (isalnum((unsigned char)text[i]) || text[i] == '_')) i++;
            size_t n = i - s;
            size_t j = i;
            while (j < len && isspace((unsigned char)text[j])) j++;
            if (j < len && text[j] == '=' && (j + 1 >= len || text[j + 1] != '>')) {
                j++;
                while (j < len && isspace((unsigned char)text[j])) j++;
                bool neg = false;
                if (j < len && text[j] == '-') { neg = true; j++; }
                size_t v = j;
                while (j < len && isdigit((unsigned char)text[j])) j++;
                size_t k = j;
                while (k < len && isspace((unsigned char)text[k])) k++;
                if (j > v && k < len && text[k] == ';' && n < 63) {
                    char num[40];
                    snprintf(num, sizeof(num), "%s%.*s", neg ? "-" : "", (int)(j - v), text + v);
                    pasSet(&d->consts, &d->const_count, &d->const_cap, text + s, n, num);
                }
            }
        } else {
            i++;
        }
    }
}

/* The index of the closing brace or star of the comment opened at `open`
 * (a `{` or `(*`), or len when it is not closed. Comments nest as the lexer
 * reads them, so `{ a { b } c }` is one comment, as in Free Pascal's
 * default mode. */
static size_t pasCommentEnd(const char *source, size_t len, size_t open, bool brace) {
    int level = 1;
    size_t k = open + (brace ? 1 : 2);
    while (k < len) {
        if (brace) {
            if (source[k] == '}') { if (--level == 0) return k; }
            else if (source[k] == '{') level++;
            k++;
        } else {
            if (source[k] == '*' && k + 1 < len && source[k + 1] == ')') {
                if (--level == 0) return k;
                k += 2;
            } else if (source[k] == '(' && k + 1 < len && source[k + 1] == '*') {
                level++;
                k += 2;
            } else {
                k++;
            }
        }
    }
    return len;
}

#define PAS_MAX_INCLUDE_DEPTH 16 /* as in Free Pascal */
static PSCAL_THREAD_LOCAL bool gPasIncludesTooDeep = false;

/* The line that source[at] is on, by the marks in the text. */
static int pasLineAt(const char *source, size_t at) {
    int line = 1, column;
    for (size_t i = 0; i < at;) {
        size_t mark = pscalReadPlaceMark(source + i, &line, &column);
        if (!mark) line += source[i] == '\n';
        i += mark ? mark : 1;
    }
    return line;
}

/* A {$I file} still there when the includes have been put in, in text that is compiled. */
static void pasReportInclude(const char *file, const char *source, size_t at) {
    int len = (int)strlen(file);
    if (len >= 2 && file[0] == '\'' && file[len - 1] == '\'') {
        file++;
        len -= 2;
    }
    fprintf(stderr, "Parser error at %s: cannot include '%.*s': the file cannot be opened%s.\n",
            pscalPlaceName(pasLineAt(source, at), 0), len, file,
            gPasIncludesTooDeep ? ", or is nested more than 16 deep" : "");
    pascal_parser_error_count++;
}

/* The first conditional directive that is wrong where it stands. */
typedef struct {
    size_t at;
    const char *what; /* NULL: none so far */
} PasFault;

static void pasNoteFault(PasFault *fault, size_t at, const char *what) {
    if (!fault->what) *fault = (PasFault){at, what};
}

static void pasReportConditional(const char *source, size_t at, const char *what) {
    fprintf(stderr, "Parser error at %s: %s.\n", pscalPlaceName(pasLineAt(source, at), 0), what);
    pascal_parser_error_count++;
}

char *preprocessPascalDirectives(const char *source) {
    if (!source) return NULL;
    size_t len = strlen(source);
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, source, len + 1);

    PasDefs defs = {0};
    pasPredefine(&defs);
    IfStack ifs = {0};
    bool active = true;
    bool changed = false;
    size_t active_from = 0; /* start of the active text not yet scanned for constants */
    PasFault fault = {0};

    size_t i = 0;
    while (i < len) {
        char c = source[i];
        /* Strings and comments, so a brace inside them is not a directive. */
        if (c == '\'') {
            i++;
            while (i < len && source[i] != '\'' && source[i] != '\n') i++;
            if (i < len && source[i] == '\'') i++;
            continue;
        }
        if (c == '/' && i + 1 < len && source[i + 1] == '/') {
            while (i < len && source[i] != '\n') i++;
            continue;
        }
        bool brace = (c == '{');
        bool paren = (c == '(' && i + 1 < len && source[i + 1] == '*');
        if (!brace && !paren) {
            i++;
            continue;
        }
        size_t start = i;
        size_t body = i + (brace ? 1 : 2);
        size_t end = body;
        if (brace) {
            while (end < len && source[end] != '}') end++;
        } else {
            while (end + 1 < len && !(source[end] == '*' && source[end + 1] == ')')) end++;
        }
        if (end >= len || (paren && end + 1 >= len)) break; /* unterminated: the lexer reports it */
        size_t after = end + (brace ? 1 : 2);
        if (body >= end || source[body] != '$') {
            /* A comment, nested ones inside it included. */
            size_t cend = pasCommentEnd(source, len, start, brace);
            if (cend >= len) break;
            i = cend + (brace ? 1 : 2);
            continue;
        }

        /* A directive: its name and argument. */
        size_t np = body + 1;
        size_t ns = np;
        while (np < end && (isalpha((unsigned char)source[np]) || source[np] == '_')) np++;
        char name[16];
        pasLower(name, source + ns, np - ns, sizeof(name));
        while (np < end && isspace((unsigned char)source[np])) np++;
        size_t alen = end - np;
        char *arg = (char *)malloc(alen + 1);
        if (!arg) break;
        memcpy(arg, source + np, alen);
        arg[alen] = '\0';
        while (alen > 0 && isspace((unsigned char)arg[alen - 1])) arg[--alen] = '\0';
        size_t idlen = 0;
        while (idlen < alen && (isalnum((unsigned char)arg[idlen]) || arg[idlen] == '_')) idlen++;

        bool handled = true;
        bool was_active = active;
        if (active) pasNoteConstant(&defs, source + active_from, start - active_from);

        if (strcmp(name, "ifdef") == 0 || strcmp(name, "ifndef") == 0 ||
            strcmp(name, "if") == 0 || strcmp(name, "ifopt") == 0) {
            bool cond = false;
            if (active) {
                if (strcmp(name, "if") == 0) {
                    cond = pasEvalIf(arg, &defs, source, start);
                } else if (strcmp(name, "ifopt") == 0) {
                    cond = false;
                } else {
                    if (idlen == 0) pasNoteFault(&fault, start, "this {$IFDEF} needs a name to look for");
                    char lname[64];
                    pasLower(lname, arg, idlen, sizeof(lname));
                    bool def = pasFind(defs.macros, defs.count, lname) != NULL;
                    cond = (name[2] == 'd') ? def : !def;
                }
            }
            pushIf(&ifs, active, active && cond, 0, source + start);
            active = active && cond;
        } else if (ifs.depth == 0 && (strcmp(name, "elseif") == 0 || strcmp(name, "else") == 0 ||
                                      strcmp(name, "endif") == 0 || strcmp(name, "ifend") == 0)) {
            pasNoteFault(&fault, start, "this {$ELSE} or {$ENDIF} belongs to no {$IFDEF}");
        } else if (strcmp(name, "elseif") == 0) {
            IfState *st = &ifs.levels[ifs.depth - 1];
            if (st->seen_else) pasNoteFault(&fault, start, "this {$ELSEIF} comes after the {$ELSE}");
            if (!st->outer_active || st->branch_taken) {
                active = false;
            } else {
                active = pasEvalIf(arg, &defs, source, start);
                if (active) st->branch_taken = true;
            }
        } else if (strcmp(name, "else") == 0) {
            IfState *st = &ifs.levels[ifs.depth - 1];
            if (st->seen_else) pasNoteFault(&fault, start, "this is a second {$ELSE}");
            st->seen_else = true;
            active = st->outer_active && !st->branch_taken;
            if (active) st->branch_taken = true;
        } else if (strcmp(name, "endif") == 0 || strcmp(name, "ifend") == 0) {
            active = ifs.levels[--ifs.depth].outer_active;
        } else if (strcmp(name, "define") == 0) {
            if (active && idlen) {
                const char *val = "";
                const char *assign = strstr(arg + idlen, ":=");
                if (assign) {
                    val = assign + 2;
                    while (*val && isspace((unsigned char)*val)) val++;
                }
                pasSet(&defs.macros, &defs.count, &defs.cap, arg, idlen, val);
            }
        } else if (strcmp(name, "undef") == 0) {
            if (active && idlen) pasUnset(&defs, arg, idlen);
        } else {
            handled = false;
            if (active && alen > 0 && !strchr("+-%", arg[0]) &&
                (strcmp(name, "i") == 0 || strcmp(name, "include") == 0)) {
                pasReportInclude(arg, source, start);
            }
        }
        free(arg);

        /* Blank a conditional directive, and every directive and comment in
         * an inactive branch; keep line breaks. */
        if (handled || !was_active) {
            for (size_t k = start; k < after; k++) {
                if (out[k] != '\n') out[k] = ' ';
            }
            changed = true;
        }
        /* Inactive text up to the next directive is blanked below. */
        i = after;
        if (!active) {
            /* Skip to the next directive, blanking code but not directives. */
            size_t k = i;
            while (k < len) {
                if ((source[k] == '{' && k + 1 < len && source[k + 1] == '$') ||
                    (source[k] == '(' && k + 2 < len && source[k + 1] == '*' && source[k + 2] == '$')) {
                    break;
                }
                bool cbrace = source[k] == '{';
                if (cbrace || (source[k] == '(' && k + 1 < len && source[k + 1] == '*')) {
                    /* A skipped comment, nested ones included: a directive
                     * inside it is part of the comment, as in Free Pascal. */
                    size_t cend = pasCommentEnd(source, len, k, cbrace);
                    size_t stop = cend >= len ? len : cend + (cbrace ? 1 : 2);
                    for (; k < stop; k++) {
                        if (source[k] != '\n') out[k] = ' ';
                    }
                    continue;
                }
                if (source[k] == '/' && k + 1 < len && source[k + 1] == '/') {
                    while (k < len && source[k] != '\n') { out[k] = ' '; k++; }
                    continue;
                }
                if (source[k] == '\'') {
                    /* a string in skipped text may hold a brace */
                    out[k] = ' ';
                    k++;
                    while (k < len && source[k] != '\'' && source[k] != '\n') { out[k] = ' '; k++; }
                    if (k < len && source[k] == '\'') { out[k] = ' '; k++; }
                    continue;
                }
                if (source[k] != '\n') out[k] = ' ';
                k++;
            }
            i = k;
            changed = true;
        }
        active_from = i;
    }

    if (ifs.depth > 0) {
        pasNoteFault(&fault, (size_t)(ifs.levels[ifs.depth - 1].opened_by - source), "this {$IFDEF} has no {$ENDIF}");
    }
    if (fault.what) pasReportConditional(source, fault.at, fault.what);
    for (const char *mark = strchr(source, PSCAL_PLACE_MARK); mark; mark = strchr(mark + 1, PSCAL_PLACE_MARK)) {
        int line, column; /* A part that is left out keeps its marks */
        size_t length = pscalReadPlaceMark(mark, &line, &column);
        if (length) memcpy(out + (mark - source), mark, length);
    }
    free(ifs.levels);
    free(defs.macros);
    free(defs.consts);
    (void)changed;
    return out;
}

/* ---- {$I file}: Free Pascal's include directive. ---- */

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
} PasBuf;

static bool pasBufAdd(PasBuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + n + 1) ncap *= 2;
        char *grown = (char *)realloc(b->buf, ncap);
        if (!grown) return false;
        b->buf = grown;
        b->cap = ncap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = '\0';
    return true;
}

/* The included file's text and its path, or NULL: as written, then with .inc, .pas, .pp. */
static char *pasReadInclude(const char *name, const char *base_dir, char **found) {
    static const char *const exts[] = {"", ".inc", ".pas", ".pp"};
    for (size_t e = 0; e < sizeof(exts) / sizeof(exts[0]); e++) {
        char path[4096];
        int n;
        if (name[0] == '/' || !base_dir || !*base_dir) {
            n = snprintf(path, sizeof(path), "%s%s", name, exts[e]);
        } else {
            n = snprintf(path, sizeof(path), "%s/%s%s", base_dir, name, exts[e]);
        }
        if (n <= 0 || (size_t)n >= sizeof(path)) continue;
        char *text = pscalReadTextFile(path, NULL);
        if (text) {
            *found = strdup(path);
            return text;
        }
    }
    return NULL;
}

static char *pasDirOf(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return strdup(".");
    size_t n = (size_t)(slash - path);
    char *dir = (char *)malloc(n + 1);
    if (!dir) return NULL;
    memcpy(dir, path, n);
    dir[n] = '\0';
    return dir;
}

typedef struct {
    void (*on_file)(const char *path, void *ctx);
    void *ctx;
} PasIncludeHook;

static bool pasMarkPlace(PasBuf *out, int line, int column) {
    char mark[PSCAL_PLACE_MARK_SIZE];
    pscalPlaceMark(mark, line, column);
    return pasBufAdd(out, mark, strlen(mark));
}

/* `file` is the one that `source` is from, NULL for the program's own. */
static bool pasExpandInto(PasBuf *out, const char *source, const char *file, const char *base_dir, int depth, bool *changed,
                          const PasIncludeHook *hook) {
    size_t len = strlen(source);
    size_t i = 0;
    size_t copied = 0; /* source[copied..i) not yet in out */
    int line = pscalLineIn(file, 1), column = 1; /* of source[counted] */
    size_t counted = 0;
    while (i < len) {
        char c = source[i];
        if (c == '\'') {
            i++;
            while (i < len && source[i] != '\'' && source[i] != '\n') i++;
            if (i < len && source[i] == '\'') i++;
            continue;
        }
        if (c == '/' && i + 1 < len && source[i + 1] == '/') {
            while (i < len && source[i] != '\n') i++;
            continue;
        }
        bool brace = (c == '{');
        bool paren = (c == '(' && i + 1 < len && source[i + 1] == '*');
        if (!brace && !paren) {
            i++;
            continue;
        }
        size_t start = i;
        size_t body = i + (brace ? 1 : 2);
        size_t end = body;
        if (brace) {
            while (end < len && source[end] != '}') end++;
        } else {
            while (end + 1 < len && !(source[end] == '*' && source[end + 1] == ')')) end++;
        }
        if (end >= len || (paren && end + 1 >= len)) break;
        size_t after = end + (brace ? 1 : 2);
        i = after;
        if (body >= end || source[body] != '$') continue;
        size_t np = body + 1;
        size_t ns = np;
        while (np < end && isalpha((unsigned char)source[np])) np++;
        size_t nlen = np - ns;
        bool isInclude = (nlen == 1 && tolower((unsigned char)source[ns]) == 'i') ||
                         (nlen == 7 && strncasecmp(source + ns, "include", 7) == 0);
        if (!isInclude) continue;
        while (np < end && isspace((unsigned char)source[np])) np++;
        size_t ae = end;
        while (ae > np && isspace((unsigned char)source[ae - 1])) ae--;
        if (ae <= np) continue;
        /* {$I+} / {$I-} are the I/O check switch; {$I %DATE%} is a compiler value. */
        if (source[np] == '+' || source[np] == '-' || source[np] == '%') continue;
        if (ae - np >= 1024) continue;
        char name[1024];
        size_t an = ae - np;
        memcpy(name, source + np, an);
        name[an] = '\0';
        if (an >= 2 && name[0] == '\'' && name[an - 1] == '\'') {
            memmove(name, name + 1, an - 2);
            name[an - 2] = '\0';
        }
        char *path = NULL;
        char *text = pasReadInclude(name, base_dir, &path);
        char *inc_dir = path ? pasDirOf(path) : NULL;
        if (path && hook->on_file) hook->on_file(path, hook->ctx);
        if (!text || !inc_dir) {
            free(text);
            free(inc_dir);
            free(path);
            continue;
        }
        bool ok = pasBufAdd(out, source + copied, start - copied) && pasMarkPlace(out, pscalLineIn(path, 1), 1);
        if (ok && depth < PAS_MAX_INCLUDE_DEPTH - 1) {
            ok = pasExpandInto(out, text, path, inc_dir, depth + 1, changed, hook);
        } else if (ok) {
            gPasIncludesTooDeep = true;
            ok = pasBufAdd(out, text, strlen(text));
        }
        /* The included text ends its own line. */
        if (ok && out->len > 0 && out->buf[out->len - 1] != '\n') ok = pasBufAdd(out, "\n", 1);
        free(text);
        free(inc_dir);
        free(path);
        if (!ok) return false;
        while (counted < after) {
            size_t mark = pscalReadPlaceMark(source + counted, &line, &column);
            if (!mark && source[counted] == '\n') line++, column = 1;
            else if (!mark) column++;
            counted += mark ? mark : 1;
        }
        if (!pasMarkPlace(out, line, column)) return false;
        *changed = true;
        copied = after;
    }
    return pasBufAdd(out, source + copied, len - copied);
}

char *expandPascalIncludes(const char *source, const char *base_dir,
                           void (*on_file)(const char *path, void *ctx), void *ctx) {
    if (!source) return NULL;
    PasBuf out = {0};
    bool changed = false;
    gPasIncludesTooDeep = false;
    PasIncludeHook hook = {on_file, ctx};
    if (!pasExpandInto(&out, source, NULL, base_dir, 0, &changed, &hook) || !changed) {
        free(out.buf);
        return NULL;
    }
    return out.buf;
}
