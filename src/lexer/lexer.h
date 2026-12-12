#ifndef LEXER_H
#define LEXER_H

#include "core/types.h"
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
} Lexer;

/* Set when a Pascal source turns on {$Q+} / {$OVERFLOWCHECKS ON} anywhere;
 * the compiler reads and clears it (integer overflow is then an error for
 * the whole program instead of wrapping). Per thread: iOS tabs compile at
 * once. */
bool pscalLexerTakeOverflowChecks(void);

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

#endif // LEXER_H
