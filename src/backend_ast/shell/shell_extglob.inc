/* bash's extended patterns: @(a|b) ?(a) *(a) +(a) !(a), alone or inside a longer pattern.
 *
 * One is read once, from left to right, keeping every place in the text it can have come to by then.
 * So it does not matter in how many ways it can match: trying them one after the other, *(a|aa)b
 * takes 2^n steps against a long run of a. */

/* The most of them one inside another. */
#define SHELL_EXTGLOB_MOST_LEVELS 200

/* Places in a text, a flag for each. None is set outside first..last; first > last if none is. */
typedef struct {
    bool *at;
    size_t first;
    size_t last;
} ShellPlaces;

typedef struct {
    const char *text;
    size_t len;
    int utf8; /* -1 until somebody asks */
    ShellPatternFlags flags;
    int levels;
} ShellExtglobText;

static bool shellPlacesInit(ShellPlaces *places, size_t len) {
    places->at = (bool *)calloc(len + 1, sizeof(bool));
    places->first = SIZE_MAX;
    places->last = 0;
    return places->at != NULL;
}

static bool shellPlacesNone(const ShellPlaces *places) {
    return places->first > places->last;
}

static void shellPlacesAdd(ShellPlaces *places, size_t at) {
    places->at[at] = true;
    if (at < places->first) {
        places->first = at;
    }
    if (at > places->last) {
        places->last = at;
    }
}

static void shellPlacesAddAll(ShellPlaces *places, const ShellPlaces *more) {
    for (size_t i = more->first; i <= more->last; ++i) {
        if (more->at[i]) {
            shellPlacesAdd(places, i);
        }
    }
}

static void shellPlacesClear(ShellPlaces *places) {
    if (!shellPlacesNone(places)) {
        memset(places->at + places->first, 0, places->last - places->first + 1);
    }
    places->first = SIZE_MAX;
    places->last = 0;
}

/* Past the bracket expression at `open`, or NULL if nothing closes it and `[` is only a character. */
static const char *shellPatternBracketEnd(const char *open, const char *end) {
    const char *p = open + 1;
    if (p < end && (*p == '!' || *p == '^')) {
        p++;
    }
    const char *first = p;
    for (; p < end; ++p) {
        if (*p == ']' && p != first) {
            return p + 1;
        }
        if (*p == '\\') {
            p++;
        } else if (*p == '[' && p + 1 < end && (p[1] == ':' || p[1] == '.' || p[1] == '=')) {
            /* [:space:], [.x.] and [=e=] have a ] of their own. */
            const char *close = p + 2;
            while (close + 1 < end && !(close[0] == p[1] && close[1] == ']')) {
                close++;
            }
            if (close + 1 < end) {
                p = close + 1;
            }
        }
    }
    return NULL;
}

static bool shellPatternOpensExtglob(const char *p, const char *end) {
    return p + 1 < end && p[1] == '(' && (*p == '@' || *p == '?' || *p == '*' || *p == '+' || *p == '!');
}

/* The next of these at this level, past what quotes, brackets and parentheses hold: the `)` that closes
 * a pattern, or a `|` in it. `end` if there is none. */
static const char *shellExtglobNext(const char *p, const char *end, char wanted) {
    int depth = 0;
    for (; p < end; ++p) {
        if (*p == '\\') {
            p++;
        } else if (*p == '[') {
            const char *past = shellPatternBracketEnd(p, end);
            p = past ? past - 1 : p;
        } else if (depth == 0 && *p == wanted) {
            return p;
        } else if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
        }
    }
    return end;
}

/* The first extended pattern in this one, or NULL. */
static const char *shellExtglobFind(const char *pattern) {
    if (!strchr(pattern, '(')) {
        return NULL;
    }
    const char *end = pattern + strlen(pattern);
    for (const char *p = pattern; p < end; ++p) {
        if (*p == '\\') {
            p++;
        } else if (*p == '[') {
            const char *past = shellPatternBracketEnd(p, end);
            p = past ? past - 1 : p;
        } else if (shellPatternOpensExtglob(p, end)) {
            return p;
        }
    }
    return NULL;
}

/* A pattern in which op( is only text, as it is with extglob off. Takes the one it is given. */
static char *shellPatternWithoutExtglob(char *pattern) {
    if (!pattern || !shellExtglobFind(pattern)) {
        return pattern;
    }
    const char *end = pattern + strlen(pattern);
    char *out = (char *)malloc(2 * (size_t)(end - pattern) + 1);
    if (!out) {
        return pattern;
    }
    size_t n = 0;
    for (const char *p = pattern; p < end;) {
        const char *past = *p == '[' ? shellPatternBracketEnd(p, end) : NULL;
        if (!past) {
            past = *p == '\\' && p + 1 < end ? p + 2 : p + 1;
            if (*p == '(') {
                out[n++] = '\\';
            }
        }
        memcpy(out + n, p, (size_t)(past - p));
        n += (size_t)(past - p);
        p = past;
    }
    out[n] = '\0';
    free(pattern);
    return out;
}

static bool shellExtglobMayCut(ShellExtglobText *in, size_t at) {
    if (in->utf8 < 0) {
        in->utf8 = isValidUtf8Bytes(in->text, in->len) ? 1 : 0;
    }
    return !in->utf8 || at == in->len || shellIsCharBoundary(in->text, at);
}

/* Past what stands for one character at p: itself, `?`, `\x` or a bracket expression. */
static const char *shellPatternCharEnd(const char *p, const char *end) {
    if (*p == '[') {
        const char *past = shellPatternBracketEnd(p, end);
        return past ? past : p + 1;
    }
    if (*p == '\\' && p + 1 < end) {
        p++;
    }
    uint32_t codepoint = 0;
    size_t advance = 0;
    return decodeUtf8Codepoint(p, (size_t)(end - p), &codepoint, &advance) ? p + advance : p + 1;
}

/* How many bytes the text's character at `at` has, if what stands for one in [p, end) matches it. */
static size_t shellExtglobMatchChar(const ShellExtglobText *in, const char *p, const char *end, size_t at) {
    if (at >= in->len) {
        return 0;
    }
    uint32_t codepoint = 0;
    size_t advance = 0;
    bool decoded = decodeUtf8Codepoint(in->text + at, in->len - at, &codepoint, &advance);
    if (!decoded) {
        advance = 1;
    }
    if (*p == '?') {
        return advance;
    }
    if (*p == '[' && end > p + 1) {
        size_t ignored = 0;
        int matched = decoded ? shellUtf8GlobMatchBracket(p, codepoint, &ignored, in->flags) : -1;
        if (matched < 0) {
            /* fnmatch knows more of them, and bytes that are no character. */
            char one[8] = "";
            memcpy(one, in->text + at, advance);
            char *bracket = strndup(p, (size_t)(end - p));
            int fnm_flags = 0;
#ifdef FNM_CASEFOLD
            fnm_flags = (in->flags & SHELL_PATTERN_NOCASE) ? FNM_CASEFOLD : 0;
#endif
            matched = bracket && fnmatch(bracket, one, fnm_flags) == 0;
            free(bracket);
        }
        return matched ? advance : 0;
    }
    if (*p == '\\' && p + 1 < end) {
        p++;
    }
    uint32_t wanted = 0;
    size_t wanted_len = 0;
    if (!decodeUtf8Codepoint(p, (size_t)(end - p), &wanted, &wanted_len) || !decoded) {
        return *p == in->text[at] ? 1 : 0;
    }
    return shellUtf8CodepointsEqual(codepoint, wanted, (in->flags & SHELL_PATTERN_NOCASE) != 0) ? advance : 0;
}

static void shellExtglobGroup(ShellExtglobText *in, char op, const char *p, const char *end, ShellPlaces *places);

/* From the places a pattern may start at to those where it may end. */
static void shellExtglobRun(ShellExtglobText *in, const char *p, const char *end, ShellPlaces *places) {
    while (p < end && !shellPlacesNone(places)) {
        if (shellPatternOpensExtglob(p, end)) {
            const char *close = shellExtglobNext(p + 2, end, ')');
            if (close < end) {
                shellExtglobGroup(in, *p, p + 2, close, places);
                p = close + 1;
                continue;
            }
            /* Not closed: `+(` is text then, but bash finds nothing with `*(` or `?(`. */
            if (*p == '*' || *p == '?') {
                shellPlacesClear(places);
                return;
            }
        }
        if (*p == '*') {
            for (size_t i = places->first; i <= in->len; ++i) {
                if (shellExtglobMayCut(in, i)) {
                    shellPlacesAdd(places, i);
                }
            }
            p++;
            continue;
        }
        /* One character. From the last place on: what moves only moves to where nothing is left to do. */
        const char *past = shellPatternCharEnd(p, end);
        size_t first = places->first;
        size_t i = places->last + 1;
        places->first = SIZE_MAX;
        places->last = 0;
        while (i-- > first) {
            if (places->at[i]) {
                places->at[i] = false;
                size_t advance = shellExtglobMatchChar(in, p, past, i);
                if (advance > 0) {
                    shellPlacesAdd(places, i + advance);
                }
            }
        }
        p = past;
    }
}

/* Adds to `ends` where any of the alternatives in [p, end) can end. `scratch` is empty before and after. */
static void shellExtglobAlternatives(ShellExtglobText *in, const char *p, const char *end, const ShellPlaces *from,
                                     ShellPlaces *scratch, ShellPlaces *ends) {
    while (true) {
        const char *bar = shellExtglobNext(p, end, '|');
        shellPlacesAddAll(scratch, from);
        shellExtglobRun(in, p, bar, scratch);
        shellPlacesAddAll(ends, scratch);
        shellPlacesClear(scratch);
        if (bar == end) {
            return;
        }
        p = bar + 1;
    }
}

/* shellExtglobRun for op(alternatives), with the alternatives in [p, end). */
static void shellExtglobGroup(ShellExtglobText *in, char op, const char *p, const char *end, ShellPlaces *places) {
    ShellPlaces found = {NULL, SIZE_MAX, 0};
    ShellPlaces one = {NULL, SIZE_MAX, 0};
    ShellPlaces ends = {NULL, SIZE_MAX, 0};
    ShellPlaces scratch = {NULL, SIZE_MAX, 0};
    bool too_deep = in->levels == SHELL_EXTGLOB_MOST_LEVELS || pscalStackLow();
    if (too_deep) {
        shellTextTooDeep();
    }
    if (too_deep || !shellPlacesInit(&found, in->len) || !shellPlacesInit(&one, in->len) ||
        !shellPlacesInit(&ends, in->len) || !shellPlacesInit(&scratch, in->len)) {
        shellPlacesClear(places);
        goto done;
    }
    in->levels++;
    if (op == '?' || op == '*') {
        shellPlacesAddAll(&found, places);
    }
    if (op == '@' || op == '?') {
        shellExtglobAlternatives(in, p, end, places, &scratch, &found);
    } else {
        for (size_t i = places->first; i <= places->last; ++i) {
            if (!places->at[i]) {
                continue;
            }
            shellPlacesAdd(&one, i);
            shellExtglobAlternatives(in, p, end, &one, &scratch, &ends);
            shellPlacesClear(&one);
            if (op == '!') {
                for (size_t to = i; to <= in->len; ++to) {
                    if (!ends.at[to] && shellExtglobMayCut(in, to)) {
                        shellPlacesAdd(&found, to);
                    }
                }
            } else {
                /* Any number of them: from where one ends the next may start. */
                shellPlacesAddAll(&found, &ends);
                shellPlacesAddAll(places, &ends);
            }
            shellPlacesClear(&ends);
        }
    }
    in->levels--;
    shellPlacesClear(places);
    shellPlacesAddAll(places, &found);
done:
    free(found.at);
    free(one.at);
    free(ends.at);
    free(scratch.at);
}

/* Where a match from the start of the text ends: at the end of the text, or at the last or the first
 * place there is. SIZE_MAX for no match. */
static size_t shellExtglobMatch(const char *pattern, const char *text, size_t len, ShellPatternFlags flags,
                                ShellMatchExtent extent) {
    ShellExtglobText in = {text, len, -1, flags, 0};
    ShellPlaces places;
    if (!shellPlacesInit(&places, len)) {
        return SIZE_MAX;
    }
    shellPlacesAdd(&places, 0);
    shellExtglobRun(&in, pattern, pattern + strlen(pattern), &places);
    size_t end = SIZE_MAX;
    if (!shellPlacesNone(&places)) {
        end = extent == SHELL_MATCH_SHORTEST ? places.first : places.last;
        if (extent == SHELL_MATCH_ALL && end != len) {
            end = SIZE_MAX;
        }
    }
    free(places.at);
    return end;
}
