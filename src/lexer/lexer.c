// src/lexer/lexer.c

#include "lexer/lexer.h"
#include "core/utils.h"
#include "core/globals.h"
#include <errno.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdlib.h>
#include <limits.h>

static PSCAL_THREAD_LOCAL bool sLexerOverflowChecks = false;
// The same, but not cleared by the compiler's take: see
// pscalLexerOverflowChecksSeen.
static PSCAL_THREAD_LOCAL bool sLexerOverflowChecksSeen = false;

/* The current lexer's {$Q}/{$R} switches (Lexer.pas_checks), copied as each
 * token is read so nodes made by the parser can take them; only while a
 * Pascal front end is parsing. */
static PSCAL_THREAD_LOCAL unsigned char sLexerCurChecks = 0;
static PSCAL_THREAD_LOCAL bool sLexerNodeChecksActive = false;

unsigned char pscalLexerNodeChecks(void) {
    return sLexerNodeChecksActive ? sLexerCurChecks : 0;
}

void pscalLexerSetNodeChecksActive(bool active) {
    sLexerNodeChecksActive = active;
    sLexerCurChecks = 0;
}

static void lexerSetCheck(Lexer *lexer, unsigned char bit, bool on) {
    if (on) lexer->pas_checks |= bit;
    else lexer->pas_checks &= (unsigned char)~bit;
    sLexerCurChecks = lexer->pas_checks | (lexer->long_strings ? PSCAL_LEXER_LONG_STRINGS : 0);
}

bool pscalLexerTakeOverflowChecks(void) {
    bool on = sLexerOverflowChecks;
    sLexerOverflowChecks = false;
    return on;
}

/* {$mode delphi} (or {$packset 1}): a set takes only the bytes its
 * elements need, as Delphi's do, for SizeOf; other modes give 4 bytes for
 * elements up to 31 and 32 beyond. */
static PSCAL_THREAD_LOCAL bool sLexerPackedSets = false;
/* {$packrecords N} / {$A N}: a record's largest field alignment, 0 for the
 * natural one. {$packenum N} / {$Z N}: an enumeration's least size in
 * bytes, 4 unless Delphi mode (1). */
static PSCAL_THREAD_LOCAL int sLexerPackRecords = 0;
static PSCAL_THREAD_LOCAL int sLexerPackEnum = 4;
/* {$mode delphi} and {$mode macpas}: a routine's bare name passed where a
 * routine type is expected is the routine itself (other modes want @). */
static PSCAL_THREAD_LOCAL bool sLexerBareRoutineValues = false;

bool pscalLexerBareRoutineValues(void) {
    return sLexerBareRoutineValues;
}

bool pscalLexerPackedSets(void) {
    return sLexerPackedSets;
}

void pscalLexerResetPackedSets(void) {
    sLexerPackedSets = false;
    sLexerPackRecords = 0;
    sLexerPackEnum = 4;
    sLexerBareRoutineValues = false;
}

PascalSwitches pscalLexerDefaultSwitches(void) {
    return (PascalSwitches){.pack_enum = 4};
}

PascalSwitches pscalLexerExchangeSwitches(PascalSwitches now) {
    PascalSwitches before = {sLexerPackedSets, sLexerBareRoutineValues, sLexerPackRecords, sLexerPackEnum, sLexerCurChecks};
    sLexerPackedSets = now.packed_sets;
    sLexerBareRoutineValues = now.bare_routine_values;
    sLexerPackRecords = now.pack_records;
    sLexerPackEnum = now.pack_enum;
    sLexerCurChecks = now.checks;
    return before;
}

/* A loaded chunk's record of the two switches SizeOf reads at run time
 * (cache.c, the PSB3 header flags). */
void pscalLexerSetRuntimeLayout(bool packedSets, int packEnum) {
    sLexerPackedSets = packedSets;
    sLexerPackEnum = packEnum;
}

int pscalLexerPackRecords(void) {
    return sLexerPackRecords;
}

int pscalLexerPackEnum(void) {
    return sLexerPackEnum;
}

/* The number after a {$packrecords}, {$align}, {$packenum} or {$minenumsize}
 * switch: 0 for C, DEFAULT, NORMAL or ON (the natural layout). */
static int lexerLayoutSwitchValue(const char *arg) {
    while (*arg == ' ' || *arg == '\t') arg++;
    if (isdigit((unsigned char)arg[0])) return atoi(arg);
    if (strncmp(arg, "off", 3) == 0) return 1;
    return 0;
}

bool pscalLexerOverflowChecksSeen(void) {
    return sLexerOverflowChecksSeen;
}

void pscalLexerResetOverflowChecksSeen(void) {
    sLexerOverflowChecksSeen = false;
}

static inline bool isIdentifierStartChar(unsigned char c) {
    return (c == '_') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static inline bool isIdentifierChar(unsigned char c) {
    return isIdentifierStartChar(c) || (c >= '0' && c <= '9');
}

static void clearBuiltinOverrideDirective(Lexer *lexer) {
    if (!lexer) {
        return;
    }
    if (lexer->pending_builtin_override_names) {
        free(lexer->pending_builtin_override_names);
        lexer->pending_builtin_override_names = NULL;
    }
    lexer->has_pending_builtin_override = false;
}

static void recordBuiltinOverrideDirective(Lexer *lexer, const char *name, size_t length) {
    if (!lexer) {
        return;
    }

    clearBuiltinOverrideDirective(lexer);

    lexer->has_pending_builtin_override = true;

    if (!name || length == 0) {
        return;
    }

    char *copy = malloc(length + 1);
    if (!copy) {
        fprintf(stderr, "Memory allocation failed while recording builtin override directive.\n");
        pascalParseStop();
    }

    for (size_t i = 0; i < length; i++) {
        copy[i] = (char)tolower((unsigned char)name[i]);
    }
    copy[length] = '\0';
    lexer->pending_builtin_override_names = copy;
}

static void handleCommentDirective(Lexer *lexer, const char *comment_text, size_t length) {
    if (!lexer || !comment_text || length == 0) {
        return;
    }

    char *buffer = malloc(length + 1);
    if (!buffer) {
        fprintf(stderr, "Memory allocation failed while processing comment directive.\n");
        pascalParseStop();
    }
    memcpy(buffer, comment_text, length);
    buffer[length] = '\0';

    size_t start = 0;
    while (start < length && isspace((unsigned char)buffer[start])) {
        start++;
    }

    size_t end = length;
    while (end > start && isspace((unsigned char)buffer[end - 1])) {
        end--;
    }

    if (end <= start) {
        free(buffer);
        return;
    }

    size_t trimmed_len = end - start;
    char *normalized = malloc(trimmed_len + 1);
    if (!normalized) {
        free(buffer);
        fprintf(stderr, "Memory allocation failed while normalizing comment directive.\n");
        pascalParseStop();
    }

    for (size_t i = 0; i < trimmed_len; i++) {
        normalized[i] = (char)tolower((unsigned char)buffer[start + i]);
    }
    normalized[trimmed_len] = '\0';

    /* Free Pascal's assertion switch: {$C+} / {$C-} (also in a list such as
     * {$C+,R-}) and {$ASSERTIONS ON} / {$ASSERTIONS OFF}. */
    if (normalized[0] == '$') {
        const char *sw = normalized + 1;
        if (strncmp(sw, "longstrings", 11) == 0 && (sw[11] == ' ' || sw[11] == '\t')) {
            const char *arg = sw + 11;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, "on", 2) == 0 || arg[0] == '+') lexer->long_strings = true;
            else if (strncmp(arg, "off", 3) == 0 || arg[0] == '-') lexer->long_strings = false;
        } else if (strncmp(sw, "minfpconstprec", 14) == 0 && (sw[14] == ' ' || sw[14] == '\t')) {
            const char *arg = sw + 14;
            while (*arg == ' ' || *arg == '\t') arg++;
            lexer->min_fp_const_double = (strncmp(arg, "64", 2) == 0 || strncmp(arg, "80", 2) == 0);
        } else if (strncmp(sw, "mode", 4) == 0 && (sw[4] == ' ' || sw[4] == '\t')) {
            /* Delphi mode turns long strings on; every other mode (fpc,
             * objfpc, tp, macpas) leaves `string` a ShortString. */
            const char *arg = sw + 4;
            while (*arg == ' ' || *arg == '\t') arg++;
            lexer->long_strings = (strncmp(arg, "delphi", 6) == 0);
            sLexerBareRoutineValues = lexer->long_strings || strncmp(arg, "macpas", 6) == 0;
            sLexerPackedSets = lexer->long_strings;
            sLexerPackEnum = lexer->long_strings ? 1 : 4;
        } else if (strncmp(sw, "packrecords", 11) == 0 && (sw[11] == ' ' || sw[11] == '\t')) {
            sLexerPackRecords = lexerLayoutSwitchValue(sw + 11);
        } else if (strncmp(sw, "align", 5) == 0 && (sw[5] == ' ' || sw[5] == '\t')) {
            sLexerPackRecords = lexerLayoutSwitchValue(sw + 5);
        } else if ((strncmp(sw, "packenum", 8) == 0 && (sw[8] == ' ' || sw[8] == '\t')) ||
                   (strncmp(sw, "minenumsize", 11) == 0 && (sw[11] == ' ' || sw[11] == '\t'))) {
            int n = lexerLayoutSwitchValue(sw + (sw[1] == 'a' ? 8 : 11));
            sLexerPackEnum = (n == 1 || n == 2 || n == 4) ? n : 4;
        } else if ((sw[0] == 'a' || sw[0] == 'z') && isdigit((unsigned char)sw[1]) &&
                   (sw[2] == '\0' || sw[2] == ' ' || sw[2] == '}')) {
            /* {$A4} (record alignment), {$Z1} (enumeration size) */
            int n = sw[1] - '0';
            if (sw[0] == 'a') sLexerPackRecords = n;
            else sLexerPackEnum = (n == 1 || n == 2 || n == 4) ? n : 4;
        } else if (strncmp(sw, "packset", 7) == 0 && (sw[7] == ' ' || sw[7] == '\t')) {
            const char *arg = sw + 7;
            while (*arg == ' ' || *arg == '\t') arg++;
            sLexerPackedSets = (arg[0] == '1' && !isdigit((unsigned char)arg[1]));
        } else if (strncmp(sw, "overflowchecks", 14) == 0 && (sw[14] == ' ' || sw[14] == '\t')) {
            const char *arg = sw + 14;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, "on", 2) == 0 || arg[0] == '+') {
                sLexerOverflowChecksSeen = true;
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_OVERFLOW, true);
            } else if (strncmp(arg, "off", 3) == 0 || arg[0] == '-') {
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_OVERFLOW, false);
            }
        } else if (strncmp(sw, "rangechecks", 11) == 0 && (sw[11] == ' ' || sw[11] == '\t')) {
            const char *arg = sw + 11;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, "on", 2) == 0 || arg[0] == '+') {
                sLexerOverflowChecksSeen = true;
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_RANGE, true);
            } else if (strncmp(arg, "off", 3) == 0 || arg[0] == '-') {
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_RANGE, false);
            }
        } else if (strncmp(sw, "iochecks", 8) == 0 && (sw[8] == ' ' || sw[8] == '\t')) {
            const char *arg = sw + 8;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, "on", 2) == 0 || arg[0] == '+') {
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_IO, true);
            } else if (strncmp(arg, "off", 3) == 0 || arg[0] == '-') {
                lexerSetCheck(lexer, PSCAL_LEXER_CHECK_IO, false);
            }
        } else if (strncmp(sw, "assertions", 10) == 0 && (sw[10] == ' ' || sw[10] == '\t')) {
            const char *arg = sw + 10;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, "on", 2) == 0 || arg[0] == '+') lexer->assertions_enabled = true;
            else if (strncmp(arg, "off", 3) == 0 || arg[0] == '-') lexer->assertions_enabled = false;
        } else {
            for (const char *q = sw; *q; ) {
                while (*q == ' ' || *q == ',') q++;
                if (q[0] == 'c' && (q[1] == '+' || q[1] == '-') &&
                    (q[2] == '\0' || q[2] == ',' || q[2] == ' ')) {
                    lexer->assertions_enabled = (q[1] == '+');
                }
                if ((q[0] == 'q' || q[0] == 'r') && (q[1] == '+' || q[1] == '-') &&
                    (q[2] == '\0' || q[2] == ',' || q[2] == ' ')) {
                    if (q[1] == '+') sLexerOverflowChecksSeen = true;
                    lexerSetCheck(lexer, q[0] == 'q' ? PSCAL_LEXER_CHECK_OVERFLOW : PSCAL_LEXER_CHECK_RANGE,
                                  q[1] == '+');
                }
                if (q[0] == 'i' && (q[1] == '+' || q[1] == '-') &&
                    (q[2] == '\0' || q[2] == ',' || q[2] == ' ')) {
                    lexerSetCheck(lexer, PSCAL_LEXER_CHECK_IO, q[1] == '+');
                }
                if (q[0] == 'h' && (q[1] == '+' || q[1] == '-') &&
                    (q[2] == '\0' || q[2] == ',' || q[2] == ' ')) {
                    lexer->long_strings = (q[1] == '+');
                }
                if (q[0] == 'a' && (q[1] == '+' || q[1] == '-') &&
                    (q[2] == '\0' || q[2] == ',' || q[2] == ' ')) {
                    sLexerPackRecords = (q[1] == '+') ? 0 : 1;   /* {$A-}: records packed */
                }
                if (q[0] == '\0' || !isalpha((unsigned char)q[0]) ||
                    !(q[1] == '+' || q[1] == '-')) {
                    break; /* not a switch list: {$mode objfpc}, {$I file} */
                }
                q += 2;
            }
        }
        free(normalized);
        free(buffer);
        return;
    }

    const char *directive = "override builtin";
    size_t directive_len = strlen(directive);

    if (trimmed_len >= directive_len && strncmp(normalized, directive, directive_len) == 0) {
        if (trimmed_len == directive_len ||
            normalized[directive_len] == '\0' ||
            isspace((unsigned char)normalized[directive_len]) ||
            normalized[directive_len] == ':' ||
            normalized[directive_len] == '=') {

            size_t offset = directive_len;
            const char *original = buffer + start;

            while (offset < trimmed_len && isspace((unsigned char)original[offset])) {
                offset++;
            }

            if (offset < trimmed_len && (original[offset] == ':' || original[offset] == '=')) {
                offset++;
                while (offset < trimmed_len && isspace((unsigned char)original[offset])) {
                    offset++;
                }
            }

            if (offset >= trimmed_len) {
                recordBuiltinOverrideDirective(lexer, NULL, 0);
            } else {
                size_t name_start = offset;
                while (offset < trimmed_len &&
                       !isspace((unsigned char)original[offset]) &&
                       original[offset] != ',' &&
                       original[offset] != ';') {
                    offset++;
                }
                size_t name_len = offset - name_start;
                recordBuiltinOverrideDirective(lexer, original + name_start, name_len);
            }
        }
    }

    free(normalized);
    free(buffer);
}

static Keyword keywords[] = {
    {"and", TOKEN_AND}, {"array", TOKEN_ARRAY}, {"as", TOKEN_AS}, {"begin", TOKEN_BEGIN},
    {"break", TOKEN_BREAK}, // Added break here alphabetically
    {"case", TOKEN_CASE}, {"const", TOKEN_CONST}, {"do", TOKEN_DO},
    {"continue", TOKEN_CONTINUE},
    {"div", TOKEN_INT_DIV}, {"downto", TOKEN_DOWNTO}, {"else", TOKEN_ELSE},
    {"end", TOKEN_END}, {"enum", TOKEN_ENUM}, // Added enum
    {"false", TOKEN_FALSE}, {"for", TOKEN_FOR},
    {"forward", TOKEN_FORWARD}, {"function", TOKEN_FUNCTION}, {"goto", TOKEN_GOTO}, {"if", TOKEN_IF}, {"implementation", TOKEN_IMPLEMENTATION},
    {"in", TOKEN_IN}, // Added IN
    {"inline", TOKEN_INLINE}, // Added inline directive keyword
    {"initialization", TOKEN_INITIALIZATION},
    {"interface", TOKEN_INTERFACE}, {"is", TOKEN_IS}, {"join", TOKEN_JOIN}, {"label", TOKEN_LABEL}, {"mod", TOKEN_MOD}, {"nil", TOKEN_NIL},
    {"not", TOKEN_NOT}, {"of", TOKEN_OF}, {"on", TOKEN_ON}, {"or", TOKEN_OR},
    {"pointer", TOKEN_POINTER},
    {"procedure", TOKEN_PROCEDURE}, {"program", TOKEN_PROGRAM},
    {"raise", TOKEN_RAISE},
    {"read", TOKEN_READ}, {"readln", TOKEN_READLN},
    {"record", TOKEN_RECORD}, {"repeat", TOKEN_REPEAT},
    {"set", TOKEN_SET}, // <--- ADD THIS LINE (alphabetical position)
    {"shl", TOKEN_SHL}, // Added SHL
    {"shr", TOKEN_SHR}, // Added SHR
    {"spawn", TOKEN_SPAWN},
    {"then", TOKEN_THEN},
    {"try", TOKEN_TRY},
    {"to", TOKEN_TO}, {"true", TOKEN_TRUE}, {"type", TOKEN_TYPE},
    {"unit", TOKEN_UNIT}, {"until", TOKEN_UNTIL}, {"uses", TOKEN_USES},
    {"var", TOKEN_VAR}, {"while", TOKEN_WHILE}, {"write", TOKEN_WRITE},
    {"with", TOKEN_WITH}, {"writeln", TOKEN_WRITELN}, {"xor", TOKEN_XOR},
    {"except", TOKEN_EXCEPT},
    {"finally", TOKEN_FINALLY}
};

#define NUM_KEYWORDS (sizeof(keywords)/sizeof(Keyword))

static void lexerErrorAt(int line, int column, const char *msg) {
    fprintf(stderr, "Lexer error at %s: %s\n", pscalPlaceName(line, column), msg);
    pascalParseStop();
}

void initLexer(Lexer *lexer, const char *text) {
    if (!lexer) {
        return;
    }

    memset(lexer, 0, sizeof(*lexer));
    lexer->pas_checks = PSCAL_LEXER_CHECK_IO; /* {$I+} is Free Pascal's default */

    lexer->text = text;
    lexer->text_len = text ? strlen(text) : 0; // Calculate length once at the start
    lexer->pos = 0;
    lexer->line = 1;
    lexer->column = 1;

    // Check for UTF-8 BOM
    if (lexer->text_len >= 3 && strncmp(lexer->text, "\xEF\xBB\xBF", 3) == 0) {
        lexer->pos = 3; // Start position after BOM
    }

    // Check for Shebang line '#!'
    if (lexer->text_len > lexer->pos + 1 && // Ensure text is long enough from current pos
        lexer->text[lexer->pos] == '#' && lexer->text[lexer->pos + 1] == '!') {
        lexer->pos += 2; // Skip '#' and '!'
        while (lexer->pos < lexer->text_len && lexer->text[lexer->pos] != '\n') {
            lexer->pos++;
        }
        if (lexer->pos < lexer->text_len && lexer->text[lexer->pos] == '\n') {
            lexer->pos++;
            lexer->line = 2;
            lexer->column = 1;
        } else {
            // Reached EOF or line without newline
            // lexer->line remains 1 (or adjust if needed)
            // lexer->column needs to be set based on final lexer->pos
            // This case might need more robust column tracking if shebang is the whole file
        }
        #ifdef DEBUG
        fprintf(stderr, "[DEBUG LEXER] Shebang line detected and skipped. Starting parse at line %d, col %d, pos %zu.\n", lexer->line, lexer->column, lexer->pos);
        #endif
    } else {
        // No shebang, reset pos to after BOM if only BOM was present
        lexer->pos = 0;
        if (lexer->text_len >= 3 && strncmp(lexer->text, "\xEF\xBB\xBF", 3) == 0) {
            lexer->pos = 3;
        }
        lexer->line = 1; // Ensure line/col start correctly if no shebang/BOM
        lexer->column = 1;
    }

    // Set current_char based on final starting position
    lexer->current_char = (lexer->pos < lexer->text_len) ? lexer->text[lexer->pos] : '\0';
}

void skipWhitespace(Lexer *lexer) {
    while (lexer->current_char != '\0' && isspace((unsigned char)lexer->current_char)) {
        advance(lexer);
    }
}

static int isHexDigit(char c) {
    return isdigit(c) ||
           (tolower(c) >= 'a' && tolower(c) <= 'f');
}

Token *number(Lexer *lexer) {
    size_t start = lexer->pos;
    bool is_hex = false;
    bool has_decimal = false;
    bool has_exponent = false;
    
    int token_line = lexer->line; // Capture line/col BEFORE advancing further if number() advances
    size_t consumed_chars = lexer->pos - start;
    int consumed_cols = (consumed_chars > (size_t)INT_MAX) ? INT_MAX : (int)consumed_chars;
    int token_column = lexer->column - consumed_cols; // Approximate start column of number
    if (token_column < 1) {
        token_column = 1;
    }


    // Move these to the top so they're visible to make_number:
    size_t len = 0;
    char *num_str = NULL;
    Token *token = NULL;

    if (lexer->current_char == '#') {
        advance(lexer);
        start++;
        is_hex = true;

        while (isHexDigit(lexer->current_char)) {
            advance(lexer);
        }
    } else {
        bool valid_number = false;

        if (isdigit((unsigned char)lexer->current_char)) {
            valid_number = true;
            do {
                advance(lexer);
            } while (isdigit((unsigned char)lexer->current_char));

            // Peek ahead for '..'
            if (lexer->current_char == '.' && lexer->text[lexer->pos + 1] == '.') {
                // Stop here to let main token scanner see the ..
                goto make_number;
            }

            /* 12.ToString: a dot and a name after an integer is a helper
             * call on it, not a fraction. */
            if (lexer->current_char == '.' && lexer->pos + 1 < lexer->text_len) {
                char n1 = lexer->text[lexer->pos + 1];
                char n2 = lexer->pos + 2 < lexer->text_len ? lexer->text[lexer->pos + 2] : '\0';
                bool exponent = (n1 == 'e' || n1 == 'E') &&
                                (isdigit((unsigned char)n2) || n2 == '+' || n2 == '-');
                if ((isalpha((unsigned char)n1) || n1 == '_') && !exponent) {
                    goto make_number;
                }
            }

            // Otherwise, check for decimal fraction
            if (lexer->current_char == '.') {
                has_decimal = true;
                advance(lexer);
                while (isdigit((unsigned char)lexer->current_char)) {
                    advance(lexer);
                }
            }

            // Exponent part (e.g., 1e-10 or 3.5E+5)
            if (lexer->current_char == 'e' || lexer->current_char == 'E') {
                has_exponent = true;
                advance(lexer);

                // Optional sign after 'e'
                if (lexer->current_char == '+' || lexer->current_char == '-') {
                    advance(lexer);
                }

                if (!isdigit((unsigned char)lexer->current_char)) {
                    lexerError(lexer, "the exponent of a number needs a digit");
                }

                while (isdigit((unsigned char)lexer->current_char)) {
                    advance(lexer);
                }
            }
        }

        if (!valid_number) {
            return NULL;
        }
    }

make_number:
    len = lexer->pos - start;
    num_str = malloc(len + 1);
    if (!num_str) {
        fprintf(stderr, "Memory allocation error in number().\n");
        pascalParseStop();
    }
    memcpy(num_str, lexer->text + start, len);
    num_str[len] = '\0';

    if (is_hex) {
        token = newToken(TOKEN_HEX_CONST, num_str, token_line, token_column);
    } else {
        /* A whole number that no integer type holds is a real, as in Free Pascal. */
        bool is_real = has_decimal || has_exponent;
        if (!is_real) {
            errno = 0;
            (void)strtoull(num_str, NULL, 10);
            is_real = errno == ERANGE;
        }
        token = newToken(is_real ? TOKEN_REAL_CONST : TOKEN_INTEGER_CONST, num_str, token_line, token_column);
    }

    free(num_str);
    return token;
}

void advance(Lexer *lexer) {
    if (lexer->current_char == '\n') {
        lexer->line = pscalNextLine(lexer->line);
        lexer->column = 0;
    }
    lexer->pos++;
    lexer->column++;
    // Use stored length
    if (lexer->pos < lexer->text_len) {
        lexer->current_char = lexer->text[lexer->pos];
    } else {
        lexer->current_char = '\0';
    }
}

Token *identifier(Lexer *lexer) {
    size_t start = lexer->pos;
    int token_line = lexer->line;
    int token_column = lexer->column;

    while (lexer->current_char && isIdentifierChar((unsigned char)lexer->current_char))
        advance(lexer);
    size_t len = lexer->pos - start;
    char *id_str = malloc(len + 1);
    memcpy(id_str, lexer->text + start, len);
    id_str[len] = '\0';

    // ADD DEBUG PRINT 1: See the raw lexeme before lowercasing
    DEBUG_PRINT("identifier: Raw lexeme formed: \"_%s_\" (len %zu)\n", id_str, len);
    // Optional: print char by char if you suspect invisible characters
    // for (size_t k_debug = 0; k_debug < len; ++k_debug) {
    //     DEBUG_PRINT("identifier: raw_char[%zu] = '%c' (ASCII: %d)\n", k_debug, id_str[k_debug], id_str[k_debug]);
    // }

    const char *display = NULL;
    for (size_t i = 0; i < len; i++) {
        if (isupper((unsigned char)id_str[i])) { display = pscalInternName(id_str); break; }
    }
    for (size_t i = 0; i < len; i++) // Convert to lowercase
        id_str[i] = tolower((unsigned char)id_str[i]);

    // ADD DEBUG PRINT 2: See the lowercase lexeme
    DEBUG_PRINT("identifier: Lowercase lexeme: \"_%s_\"\n", id_str);

    Token *token = calloc(1, sizeof(Token));
    token->display = display;
    token->type = TOKEN_IDENTIFIER; // Default to IDENTIFIER
    token->line = token_line;
    token->column = token_column;
    token->is_char_code = false;
    token->char_code_value = 0;
    for (int i = 0; i < (int)NUM_KEYWORDS; i++) {
        // ADD DEBUG PRINT 3: See the comparison being made
        // DEBUG_PRINT("identifier: Comparing \"_%s_\" with keyword \"_%s_\"\n", id_str, keywords[i].keyword);
        if (strcmp(id_str, keywords[i].keyword) == 0) {
            token->type = keywords[i].token_type;
            // ADD DEBUG PRINT 4: Confirm if a keyword was matched
            DEBUG_PRINT("identifier: Matched keyword! Lexeme: \"_%s_\", Type set to %s\n", id_str, tokenTypeToString(token->type));
            break;
        }
    }
    token->value = id_str;
    token->length = len;

#ifdef DEBUG // Your existing debug block
    if (token->type == TOKEN_USES) {
        // This existing printf uses stdout, so it should appear if hit.
        printf("Lexer: Tokenized 'uses' as TOKEN_USES (via existing printf)\n");
        fflush(stdout); // Ensure it prints immediately
    } else if (token->type == TOKEN_IDENTIFIER && strcasecmp(token->value, "uses") == 0) {
        // ADD THIS ELSE IF: To see if "uses" was tokenized as an identifier
        DEBUG_PRINT("identifier: Lexeme \"uses\" was tokenized as TOKEN_IDENTIFIER, not TOKEN_USES.\n");
    }
#endif
    return token;
}

Token *stringLiteral(Lexer *lexer) {
    advance(lexer);  // Skip opening '
    int token_line = lexer->line;
    int token_column = lexer->column;
    char *buffer = malloc(DEFAULT_STRING_CAPACITY);
    size_t buffer_pos = 0;
    size_t buffer_capacity = DEFAULT_STRING_CAPACITY;

    while (1) {
        if (lexer->current_char == '\'') {
            advance(lexer);
            if (lexer->current_char == '\'') {
                // Escaped apostrophe: add one '
                if (buffer_pos + 1 >= buffer_capacity) {
                    buffer_capacity *= 2;
                    buffer = realloc(buffer, buffer_capacity);
                    if (!buffer) {
                        fprintf(stderr, "Memory error in string literal\n");
                        pascalParseStop();
                    }
                }
                buffer[buffer_pos++] = '\'';
                advance(lexer);
            } else {
                // End of string
                break;
            }
        /* A backslash is an ordinary character, as in Free Pascal: '\n' is
         * two characters. Control characters are #10, ^J and the like. */
        } else if (lexer->current_char == '\0') {
            lexerErrorAt(token_line, token_column - 1, "the text that begins here has no end");
        } else {
            if (buffer_pos + 1 >= buffer_capacity) {
                buffer_capacity *= 2;
                buffer = realloc(buffer, buffer_capacity);
                if (!buffer) {
                    fprintf(stderr, "Memory error in string literal\n");
                    pascalParseStop();
                }
            }
            buffer[buffer_pos++] = lexer->current_char;
            advance(lexer);
        }
    }

    buffer[buffer_pos] = '\0';
    Token *token = newToken(TOKEN_STRING_CONST, buffer, token_line, token_column);
    free(buffer);
    return token;
}

#define NO_END_OF_COMMENT "the comment that begins here has no end"
#define TOO_LARGE_FOR_AN_INTEGER "the number is too large for any integer type"

/* The bytes of what counts as a blank although isspace() doesn't say so: a control character, a no-break or zero-width
 * space, the wide ones, a byte order mark. 0 for anything else. */
static size_t strayBlankLength(const char *text) {
    const unsigned char *c = (const unsigned char *)text;
    if (c[0] < ' ' || c[0] == 127) return 1;
    if (c[0] == 0xC2 && c[1] == 0xA0) return 2;
    if (c[0] == 0xE2 && c[1] == 0x80 && ((c[2] >= 0x80 && c[2] <= 0x8F) || c[2] == 0xA8 || c[2] == 0xA9 || c[2] == 0xAF)) return 3;
    if (c[0] == 0xE2 && c[1] == 0x81 && c[2] == 0x9F) return 3;
    if (c[0] == 0xE3 && c[1] == 0x80 && c[2] == 0x80) return 3;
    if (c[0] == 0xEF && c[1] == 0xBB && c[2] == 0xBF) return 3;
    return 0;
}

Token *getNextToken(Lexer *lexer) {
    sLexerCurChecks = lexer->pas_checks | (lexer->long_strings ? PSCAL_LEXER_LONG_STRINGS : 0);
    int start_line = lexer->line;
    int start_column = lexer->column;
#ifdef DEBUG
    fprintf(stderr, "LEXER_DEBUG: getNextToken\n"); fflush(stderr);
#endif
    DEBUG_PRINT("getNextToken: Entry. Current char: '%c' (ASCII: %d) at line %d, col %d\n", lexer->current_char, lexer->current_char, lexer->line, lexer->column);
    while (lexer->current_char) {
        // Skip whitespace first
        if (isspace((unsigned char)lexer->current_char)) {
            skipWhitespace(lexer);
        }
        size_t mark = pscalReadPlaceMark(lexer->text + lexer->pos, &lexer->line, &lexer->column);
        if (mark) {
            lexer->pos += mark;
            lexer->current_char = lexer->pos < lexer->text_len ? lexer->text[lexer->pos] : '\0';
            start_line = lexer->line;
            start_column = lexer->column;
            continue;
        }

        // Establish token start position AFTER skipping whitespace/comments
        start_line = lexer->line;
        start_column = lexer->column;

        // Skip single-line comments (// ...) — after skipping whitespace, reset start position
        if (lexer->current_char == '/' && lexer->pos + 1 < lexer->text_len && lexer->text[lexer->pos + 1] == '/') {
            size_t comment_start = lexer->pos + 2;
            while (lexer->current_char && lexer->current_char != '\n')
                advance(lexer);
            size_t comment_length = (lexer->pos > comment_start) ? (lexer->pos - comment_start) : 0;
            handleCommentDirective(lexer, lexer->text + comment_start, comment_length);
            if (lexer->current_char == '\n') // Consume the newline as well
                advance(lexer);
            // After skipping comment, update token start and continue scanning
            start_line = lexer->line;
            start_column = lexer->column;
            continue;
        }

        // Skip brace-delimited comments { ... }
        if (lexer->current_char == '{') {
            advance(lexer);  // Skip '{'
            size_t comment_start = lexer->pos;
            int comment_level = 1; // Handle nested comments like (* { nested } *)
            while (lexer->current_char && comment_level > 0) {
                 if (lexer->current_char == '}') {
                     comment_level--;
                     advance(lexer);
                 } else if (lexer->current_char == '{') { // Detect nested start
                      comment_level++;
                      advance(lexer);
                 } else {
                     advance(lexer);
                 }
            }
             // Check if comment was terminated
             if (comment_level > 0) lexerErrorAt(start_line, start_column, NO_END_OF_COMMENT);
            if (comment_level == 0) {
                size_t comment_end = (lexer->pos >= 1) ? lexer->pos - 1 : 0;
                size_t comment_length = (comment_end >= comment_start) ? (comment_end - comment_start) : 0;
                handleCommentDirective(lexer, lexer->text + comment_start, comment_length);
            }
            // After skipping comment, update token start and continue scanning
            start_line = lexer->line;
            start_column = lexer->column;
            continue; // Resume token search
         }
        
        DEBUG_PRINT("getNextToken: After skip WS/Comment. Current char: '%c' (ASCII: %d)\n", lexer->current_char, lexer->current_char);

         // Skip parenthesis/star comments (* ... *) - Added Nested Handling
         if (lexer->current_char == '(' && lexer->pos + 1 < lexer->text_len && lexer->text[lexer->pos + 1] == '*') {
             advance(lexer); // Skip '('
             advance(lexer); // Skip '*'
             size_t comment_start = lexer->pos;
             int comment_level = 1;
             while (lexer->current_char && comment_level > 0) {
                 if (lexer->current_char == '*' && lexer->pos + 1 < lexer->text_len && lexer->text[lexer->pos + 1] == ')') {
                      comment_level--;
                      advance(lexer); // Skip '*'
                      advance(lexer); // Skip ')'
                 } else if (lexer->current_char == '(' && lexer->pos + 1 < lexer->text_len && lexer->text[lexer->pos + 1] == '*') { // Detect nested start
                      comment_level++;
                      advance(lexer); // Skip '('
                      advance(lexer); // Skip '*'
                 } else {
                     advance(lexer);
                 }
             }
             // Check if comment was terminated
             if (comment_level > 0) lexerErrorAt(start_line, start_column, NO_END_OF_COMMENT);
             if (comment_level == 0) {
                 size_t comment_end = (lexer->pos >= 2) ? lexer->pos - 2 : 0; // account for the ')' already consumed
                 size_t comment_length = (comment_end >= comment_start) ? (comment_end - comment_start) : 0;
                 handleCommentDirective(lexer, lexer->text + comment_start, comment_length);
             }
             continue; // Resume token search
         }

        // Handle Character Code Constant (#<decimal> or #$<hex>)
        if (lexer->current_char == '#') {
            advance(lexer); // Consume '#'
            size_t start = lexer->pos;
            int base = 10;
            bool is_hex = false;
            if (lexer->current_char == '$') {
                is_hex = true;
                base = 16;
                advance(lexer);
                start = lexer->pos;
            }

            while ((base == 10 && isdigit((unsigned char)lexer->current_char)) ||
                   (base == 16 && isxdigit((unsigned char)lexer->current_char))) {
                advance(lexer);
            }
            size_t len = lexer->pos - start;
            if (len == 0) {
                lexerError(lexer, is_hex
                    ? "Character code literal must have at least one hex digit after '#$'"
                    : "Character code literal must have at least one digit after '#'");
                return newToken(TOKEN_UNKNOWN, "#", start_line, start_column);
            }
            char *num_str = malloc(len + 1);
            if (!num_str) { fprintf(stderr, "malloc failed in getNextToken for char code\n"); pascalParseStop(); }
            memcpy(num_str, lexer->text + start, len);
            num_str[len] = '\0';
            char *endptr = NULL;
            unsigned long val = strtoul(num_str, &endptr, base);
            bool parse_ok = (endptr && *endptr == '\0');
            free(num_str);
            if (!parse_ok) {
                lexerError(lexer, "Invalid character code literal");
                return newToken(TOKEN_UNKNOWN, "#", start_line, start_column);
            }

            if (val > UNICODE_MAX) {
                lexerError(lexer, "Character code value out of range (0-0x10FFFF)");
            }

            char encoded[5];
            size_t encoded_len = 0;
            if (val <= PASCAL_CHAR_MAX) {
                encoded[0] = (unsigned char)val;
                encoded[1] = '\0';
                encoded_len = 1;
            } else {
                encoded_len = encodeUtf8Codepoint((uint32_t)val, encoded);
            }

            Token *char_token = newToken(TOKEN_STRING_CONST, encoded, start_line, start_column);
            char_token->length = encoded_len;
            char_token->is_char_code = true;
            char_token->char_code_value = (uint32_t)val;
            return char_token;
        }
        
        // Handle Hex Constant ($ followed by hex digits)
        if (lexer->current_char == '$') {
            advance(lexer); // Consume '$'
            size_t start = lexer->pos;
            while (isHexDigit(lexer->current_char)) {
                advance(lexer);
            }
            size_t len = lexer->pos - start;
            if (len == 0) {
                lexerError(lexer, "Hex literal must have at least one digit after '$'");
                return newToken(TOKEN_UNKNOWN, "$", start_line, start_column);
            }
            size_t zeros = strspn(lexer->text + start, "0");
            if (len > zeros + 16) lexerErrorAt(start_line, start_column, TOO_LARGE_FOR_AN_INTEGER);
            char *hex_str = malloc(len + 1);
            if (!hex_str) { fprintf(stderr, "malloc failed in getNextToken for hex const\n"); pascalParseStop(); }
            memcpy(hex_str, lexer->text + start, len);
            hex_str[len] = '\0';
            Token* token = newToken(TOKEN_HEX_CONST, hex_str, start_line, start_column);
            free(hex_str);
            return token;
        }


        // Handle Identifiers and Keywords
        if (isIdentifierStartChar((unsigned char)lexer->current_char)) {
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return identifier)\n"); fflush(stderr);
#endif
            return identifier(lexer);
        }

        // Handle Integer or Real Constants (starting with a digit)
        if (isdigit((unsigned char)lexer->current_char)) {
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return number)\n"); fflush(stderr);
#endif
            return number(lexer);
        }

        // Handle String Literals
        if (lexer->current_char == '\'') {
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return stringLiteral)\n"); fflush(stderr);
#endif
            return stringLiteral(lexer);
        }

        // --- Operators and Punctuation ---

        // Caret (Pointer symbol)
        if (lexer->current_char == '^') { // <<< ADDED
            advance(lexer);
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_CARET)\n"); fflush(stderr);
#endif
            return newToken(TOKEN_CARET, "^", start_line, start_column);
        }

        // Colon or Assign
        if (lexer->current_char == ':') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
#ifdef DEBUG
                fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_ASSIGN)\n"); fflush(stderr);
#endif
                return newToken(TOKEN_ASSIGN, ":=", start_line, start_column);
            } else {
#ifdef DEBUG
                fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_COLON)\n"); fflush(stderr);
#endif
                return newToken(TOKEN_COLON, ":", start_line, start_column);
            }
        }

        if (lexer->current_char == '?') {
            advance(lexer);
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_QUESTION)\n"); fflush(stderr);
#endif
            return newToken(TOKEN_QUESTION, "?", start_line, start_column);
        }

        // Semicolon
        if (lexer->current_char == ';') {
            advance(lexer);
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_SEMICOLON)\n"); fflush(stderr);
#endif
            return newToken(TOKEN_SEMICOLON, ";", start_line, start_column);
        }

        // Comma
        if (lexer->current_char == ',') {
            advance(lexer);
#ifdef DEBUG
            fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_COMMA)\n"); fflush(stderr);
#endif
            return newToken(TOKEN_COMMA, ",", start_line, start_column);
        }

        // Period or DotDot
        if (lexer->current_char == '.') {
            advance(lexer);
            if (lexer->current_char == '.') {
                advance(lexer);
#ifdef DEBUG
                fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_DOTDOT)\n"); fflush(stderr);
#endif
                return newToken(TOKEN_DOTDOT, "..", start_line, start_column);
            } else {
#ifdef DEBUG
                fprintf(stderr, "LEXER_DEBUG: getNextToken(return TOKEN_PERIOD)\n"); fflush(stderr);
#endif
                return newToken(TOKEN_PERIOD, ".", start_line, start_column);
            }
        }

#ifdef DEBUG
        fprintf(stderr, "LEXER_DEBUG: getNextToken(Math Section)\n"); fflush(stderr);
#endif
        // Simple operators: +, -, *, /
        if (lexer->current_char == '+') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
                return newToken(TOKEN_PLUS_EQUAL, "+=", start_line, start_column);
            }
            return newToken(TOKEN_PLUS, "+", start_line, start_column);
        }
        if (lexer->current_char == '-') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
                return newToken(TOKEN_MINUS_EQUAL, "-=", start_line, start_column);
            }
            return newToken(TOKEN_MINUS, "-", start_line, start_column);
        }
        if (lexer->current_char == '*') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
                return newToken(TOKEN_MUL_EQUAL, "*=", start_line, start_column);
            }
            return newToken(TOKEN_MUL, "*", start_line, start_column);
        }
        if (lexer->current_char == '/') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
                return newToken(TOKEN_SLASH_EQUAL, "/=", start_line, start_column);
            }
            return newToken(TOKEN_SLASH, "/", start_line, start_column);
        }
        /* Free Pascal's %1010 (binary) and &17 (octal) literals, handed on as
         * the hex constant of the same value. */
        if ((lexer->current_char == '%' &&
             (lexer->text[lexer->pos + 1] == '0' || lexer->text[lexer->pos + 1] == '1')) ||
            (lexer->current_char == '&' &&
             lexer->text[lexer->pos + 1] >= '0' && lexer->text[lexer->pos + 1] <= '7')) {
            int base = lexer->current_char == '%' ? 2 : 8;
            advance(lexer);
            unsigned long long v = 0;
            while ((lexer->current_char >= '0' && lexer->current_char < (char)('0' + base)) ||
                   lexer->current_char == '_') {
                if (lexer->current_char != '_') {
                    unsigned long long digit = (unsigned long long)(lexer->current_char - '0');
                    if (v > (ULLONG_MAX - digit) / (unsigned long long)base) {
                        lexerErrorAt(start_line, start_column, TOO_LARGE_FOR_AN_INTEGER);
                    }
                    v = v * (unsigned long long)base + digit;
                }
                advance(lexer);
            }
            char hex_str[24];
            snprintf(hex_str, sizeof(hex_str), "%llX", v);
            return newToken(TOKEN_HEX_CONST, hex_str, start_line, start_column);
        }
        if (lexer->current_char == '%') {
            advance(lexer);
            if (lexer->current_char == '=') {
                advance(lexer);
                return newToken(TOKEN_PERCENT_EQUAL, "%=", start_line, start_column);
            }
            return newToken(TOKEN_MOD, "%", start_line, start_column);
        }

        // Parentheses and Brackets
        if (lexer->current_char == '(') { advance(lexer); return newToken(TOKEN_LPAREN, "(", start_line, start_column); }
        if (lexer->current_char == ')') { advance(lexer); return newToken(TOKEN_RPAREN, ")", start_line, start_column); }
        if (lexer->current_char == '[') { advance(lexer); return newToken(TOKEN_LBRACKET, "[", start_line, start_column); }
        if (lexer->current_char == ']') { advance(lexer); return newToken(TOKEN_RBRACKET, "]", start_line, start_column); }
        if (lexer->current_char == '@') { advance(lexer); return newToken(TOKEN_AT, "@", start_line, start_column); }

        // Relational Operators: =, <, >
        if (lexer->current_char == '=') { advance(lexer); return newToken(TOKEN_EQUAL, "=", start_line, start_column); }
        if (lexer->current_char == '<') {
            advance(lexer);
            if (lexer->current_char == '=') { advance(lexer); return newToken(TOKEN_LESS_EQUAL, "<=", start_line, start_column); }
            if (lexer->current_char == '>') { advance(lexer); return newToken(TOKEN_NOT_EQUAL, "<>", start_line, start_column); }
            return newToken(TOKEN_LESS, "<", start_line, start_column);
        }
        if (lexer->current_char == '>') {
            advance(lexer);
            if (lexer->current_char == '=') { advance(lexer); return newToken(TOKEN_GREATER_EQUAL, ">=", start_line, start_column); }
            return newToken(TOKEN_GREATER, ">", start_line, start_column);
        }
        // Handle Not Equal (!=)
        if (lexer->current_char == '!') {
            // Check if the next character is '='
            if (lexer->pos + 1 < lexer->text_len && lexer->text[lexer->pos + 1] == '=') {
                advance(lexer); // Consume '!'
                advance(lexer); // Consume '='
                return newToken(TOKEN_NOT_EQUAL, "!=", start_line, start_column); // Recognize !=
            } else {
                // If '!' is not followed by '=', it's an unrecognized character in Pascal.
                // Fall through to the generic unknown character handling below.
            }
        }

        size_t stray = strayBlankLength(lexer->text + lexer->pos);
        if (!stray) {
            size_t length = 1; // a UTF-8 character's bytes together
            while (length < 4 && ((unsigned char)lexer->text[lexer->pos + length] & 0xC0) == 0x80) length++;
            char message[48];
            snprintf(message, sizeof(message), "'%.*s' has no meaning here", (int)length, lexer->text + lexer->pos);
            lexerErrorAt(start_line, start_column, message);
        }
        while (stray--) advance(lexer);
        continue; // Resume token search

    } // End while (lexer->current_char)

    // End of input reached
    return newToken(TOKEN_EOF, "EOF", start_line, start_column);
}

static PSCAL_THREAD_LOCAL jmp_buf *gParseStop = NULL;

void pascalParseStopAt(jmp_buf *where) { gParseStop = where; }

void pascalParseStop(void) {
    jmp_buf *where = gParseStop;
    if (where) {
        gParseStop = NULL;
        longjmp(*where, 1);
    }
    EXIT_FAILURE_HANDLER();
}

void lexerError(Lexer *lexer, const char *msg) {
    lexerErrorAt(lexer->line, lexer->column, msg);
}

bool lexerConsumeOverrideBuiltinDirective(Lexer *lexer, const char *procedure_name) {
    if (!lexer || !lexer->has_pending_builtin_override) {
        return false;
    }

    bool matched = false;

    if (!lexer->pending_builtin_override_names || lexer->pending_builtin_override_names[0] == '\0') {
        matched = true;
    } else if (procedure_name) {
        size_t name_len = strlen(procedure_name);
        char *lower = malloc(name_len + 1);
        if (!lower) {
            fprintf(stderr, "Memory allocation failed while matching builtin override directive.\n");
            pascalParseStop();
        }
        for (size_t i = 0; i < name_len; i++) {
            lower[i] = (char)tolower((unsigned char)procedure_name[i]);
        }
        lower[name_len] = '\0';

        matched = (strcmp(lower, lexer->pending_builtin_override_names) == 0);
        free(lower);
    }

    if (matched) {
        clearBuiltinOverrideDirective(lexer);
    }

    return matched;
}
