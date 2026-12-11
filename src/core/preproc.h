#ifndef CORE_PREPROC_H
#define CORE_PREPROC_H

char *preprocessConditionals(const char *source, const char **defines, int define_count);

/* Free Pascal's conditional compilation, {$IFDEF}, {$IFNDEF}, {$IF},
 * {$ELSEIF}, {$ELSE}, {$ENDIF}/{$IFEND}, {$DEFINE}, {$UNDEF} and {$IFOPT}
 * (also written (*$...*)): text in an inactive branch becomes blanks, its
 * line breaks kept so line numbers do not move, and the conditional
 * directives themselves become blanks. Other directives ({$mode}, {$C+})
 * stay for the lexer. Free Pascal's own symbols are predefined (FPC,
 * VER3_2, FPC_FULLVERSION and the like). Returns malloc'd text. */
char *preprocessPascalDirectives(const char *source);

#endif /* CORE_PREPROC_H */
