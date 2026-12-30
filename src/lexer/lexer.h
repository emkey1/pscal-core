#ifndef LEXER_H
#define LEXER_H

#include "core/types.h"
#include <setjmp.h>
#include <stdbool.h>

typedef struct {
    const char *text;
    size_t pos;
    char current_char;
    int line;
    int column;
    size_t text_len;
    bool has_pending_builtin_override;
    char *pending_builtin_override_names;
    /* Free Pascal's {$C+} / {$ASSERTIONS ON}: Assert is checked. */
    bool assertions_enabled;
    /* Free Pascal's {$H+} / {$LONGSTRINGS ON} / {$mode delphi}: `string` has
     * no length limit. Off by default, as in fpc: `string` is string[255]. */
    bool long_strings;
    /* Free Pascal's {$MINFPCONSTPREC 64}: a real literal is at least a Double
     * even when a Single holds it exactly. */
    bool min_fp_const_double;
    /* Free Pascal's {$Q+} / {$OVERFLOWCHECKS ON} and {$R+} / {$RANGECHECKS
     * ON} where the lexer is now: PSCAL_LEXER_CHECK_* bits. A switch holds
     * from where it is written to the next one or the end of the file. */
    unsigned char pas_checks;
} Lexer;

#define PSCAL_LEXER_CHECK_OVERFLOW 0x1
#define PSCAL_LEXER_CHECK_RANGE    0x2
/* {$I+} / {$IOCHECKS ON}, on unless switched off as in Free Pascal: an I/O
 * routine's error ends the program (or raises EInOutError in a try) instead
 * of waiting in IOResult. */
#define PSCAL_LEXER_CHECK_IO       0x4
/* {$H+} / {$LONGSTRINGS ON} (or {$mode delphi}): `string` is an AnsiString,
 * whose characters run from 1 to its length. Not a check: carried with the
 * others so a node knows it (with {$R+}, s[0] is a range error). */
#define PSCAL_LEXER_LONG_STRINGS   0x8

/* The PSCAL_LEXER_CHECK_* bits a node made now takes (AST.pas_checks): the
 * switches where the Pascal parser's lexer last read a token, or 0 outside a
 * Pascal parse. Per thread. */
unsigned char pscalLexerNodeChecks(void);
/* A Pascal front end turns this on for its parse and off after it, so nodes
 * the later passes make carry no checks. */
void pscalLexerSetNodeChecksActive(bool active);

/* No longer set: {$Q+} once made every overflow in the program an error.
 * The switches now hold by region (Lexer.pas_checks, AST.pas_checks). Kept
 * for callers; always false. */
bool pscalLexerTakeOverflowChecks(void);
/* True once any source of this compile turned overflow checks on, whether or
 * not the compiler has taken the flag yet; cleared only by the reset, which a
 * front end calls before it parses. The compiler's -O shortcuts that would
 * check differently under {$Q+} stay off when it is set. */
bool pscalLexerOverflowChecksSeen(void);
bool pscalLexerPackedSets(void);
void pscalLexerResetPackedSets(void);
/* What {$packrecords}, {$packenum}, {$packset} and {$mode} have set in the file being read. A Pascal unit starts with
 * the defaults, and the file that uses it goes on with its own. */
typedef struct {
    bool packed_sets;
    bool bare_routine_values;
    int pack_records;
    int pack_enum;
    unsigned char checks;
} PascalSwitches;
PascalSwitches pscalLexerDefaultSwitches(void);
PascalSwitches pscalLexerExchangeSwitches(PascalSwitches now); /* returns those that were in force */
bool pscalLexerBareRoutineValues(void);
void pscalLexerSetRuntimeLayout(bool packedSets, int packEnum);
int pscalLexerPackRecords(void);
int pscalLexerPackEnum(void);
void pscalLexerResetOverflowChecksSeen(void);

/* Keyword mapping */
typedef struct {
    const char *keyword;
    TokenType token_type;
} Keyword;

void initLexer(Lexer *lexer, const char *text);
void advance(Lexer *lexer);
void skipWhitespace(Lexer *lexer);
Token *number(Lexer *lexer);
Token *identifier(Lexer *lexer);
Token *stringLiteral(Lexer *lexer);
Token *getNextToken(Lexer *lexer);
void lexerError(Lexer *lexer, const char *msg);
bool lexerConsumeOverrideBuiltinDirective(Lexer *lexer, const char *procedure_name);

/* A Pascal program's first error ends its parse: the lexer and the parser report it and call
 * pascalParseStop(), which goes back to the place that pascalParseStopAt() named and exits where
 * there is none. In the app exit() may not be called here, and a parser that went on after an
 * error printed thousands more. */
void pascalParseStopAt(jmp_buf *where);
void pascalParseStop(void);

#endif // LEXER_H
