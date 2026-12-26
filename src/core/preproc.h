#ifndef CORE_PREPROC_H
#define CORE_PREPROC_H

#include <stdbool.h>

char *preprocessConditionals(const char *source, const char **defines, int define_count);

/* Whether `#ifdef <arg>` holds: a defined name, or `extended <category> [<function>]`. */
bool preprocConditionHolds(const char *arg, const char **defines, int define_count);

/* Free Pascal's conditional compilation, {$IFDEF}, {$IFNDEF}, {$IF},
 * {$ELSEIF}, {$ELSE}, {$ENDIF}/{$IFEND}, {$DEFINE}, {$UNDEF} and {$IFOPT}
 * (also written (*$...*)): text in an inactive branch becomes blanks, its
 * line breaks kept so line numbers do not move, and the conditional
 * directives themselves become blanks. Other directives ({$mode}, {$C+})
 * stay for the lexer. Free Pascal's own symbols are predefined (FPC,
 * VER3_2, FPC_FULLVERSION and the like). Returns malloc'd text. */
char *preprocessPascalDirectives(const char *source);

/* Free Pascal's {$I file} / {$INCLUDE file}: the directive is replaced by the
 * file's text, found relative to base_dir (as written, then with .inc, .pas
 * and .pp added). {$I+}, {$I-} and {$I %NAME%} are left for the lexer, as is
 * a file that cannot be found. Nested includes are expanded up to 16 deep.
 * Returns malloc'd text, or NULL when there was nothing to include. Each
 * file read is passed to on_file (may be NULL), so the caller can count it
 * in the bytecode cache key. */
char *expandPascalIncludes(const char *source, const char *base_dir,
                           void (*on_file)(const char *path, void *ctx), void *ctx);

#endif /* CORE_PREPROC_H */
