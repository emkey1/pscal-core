/* What bash does between the braces of ${...}, the word-splitting helpers around it, tilde
 * and brace expansion. Included from shell_word_expansion.inc. */

/* An expansion error ends a script, as under bash: ${x:?msg}, set -u, a bad substitution. A
 * prompt just drops the command. */
static void shellExpansionFailWith(int status) {
    gShellExpansionFailed = true;
    shellUpdateStatus(status);
    if (gShellExpandingJobWords) {
        return;
    }
    if (!shellRuntimeIsInteractive() || gShellRuntime.in_subshell) {
        shellRuntimeRequestExit();
        if (gShellCurrentVm) {
            gShellCurrentVm->exit_requested = true;
            gShellCurrentVm->current_builtin_name = "expansion";
        }
    }
}

static void shellExpansionFail(void) {
    shellExpansionFailWith(1);
}

/* Bash takes arithmetic in a word more lightly: all that is running goes, the rest of its line
 * with it, and it reads on from the text it is reading, be that eval's or a sourced file's. A
 * subshell ends. */
static void shellArithmeticExpansionFail(void) {
    if (gShellRuntime.in_subshell) {
        shellExpansionFail();
        return;
    }
    gShellExpansionFailed = true;
    shellUpdateStatus(1);
    /* set -u has ended the script by now. */
    if (gShellExpandingJobWords || gShellExitRequested) {
        return;
    }
    gShellDiscardPending = true;
    gShellDiscardInText = gShellCommandSubFrame == NULL;
    if (gShellCurrentVm) {
        gShellCurrentVm->exit_requested = true;
        gShellCurrentVm->current_builtin_name = "return";
    }
}

/* A word, a pattern or an expression that goes deeper than the stack has room for. */
static void shellTextTooDeep(void) {
    if (!gShellExpansionFailed) {
        shellReportRecoverableError(gShellCurrentVm, true, "the command is nested too deeply");
    }
    shellArithmeticExpansionFail();
}

/* There are as many processes as there may be, and some may be about to end. As bash does, this waits
 * for that 1, 2, 4 and then 8 seconds. False when there is nothing to wait for, or no longer. */
static bool shellWaitToFork(int error, unsigned *seconds, bool quiet) {
    if (error != EAGAIN || *seconds > 8) {
        errno = error;
        return false;
    }
    if (!quiet) {
        shellReportRecoverableError(gShellCurrentVm, true, "fork: retry: %s", strerror(error));
    }
#if !defined(PSCAL_TARGET_IOS)
    /* One that has ended counts until it has been waited for. */
    shellCollectJobs();
#endif
    /* A cancel in here would leave the pipes of a stage open. */
    int cancel_state;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);
    bool stop = false;
    double waited = 0;
    struct timespec began, now;
    clock_gettime(CLOCK_MONOTONIC, &began);
    while (waited < *seconds && !stop) {
        usleep(50000);
        stop = shellRuntimeInterruptPending();
#if defined(PSCAL_TARGET_IOS)
        VProc *vp = vprocCurrent();
        stop = stop || (vp && vprocTaskExitSignal(vprocPid(vp)) > 0);
#endif
        clock_gettime(CLOCK_MONOTONIC, &now); /* by the clock: a nap can last longer than it should */
        waited = (double)(now.tv_sec - began.tv_sec) + (double)(now.tv_nsec - began.tv_nsec) / 1e9;
    }
    pthread_setcancelstate(cancel_state, NULL);
    *seconds *= 2;
    errno = error;
    return !stop;
}

static void shellRefuseCall(VM *vm, const char *name, const char *kind, size_t level) {
    shellReportRecoverableError(vm, true, "%s: maximum %s nesting level exceeded (%zu)", name, kind, level);
    shellArithmeticExpansionFail();
    if (vm) {
        vm->exit_requested = true;
        vm->current_builtin_name = "return";
    }
}

static bool shellCallTooDeep(VM *vm, const char *name, const char *kind, size_t level) {
    if (!pscalStackLacks(SHELL_CALL_ROOM)) {
        return false;
    }
    shellRefuseCall(vm, name, kind, level);
    return true;
}

static void shellFlattenArraySeparators(char *text) {
    for (char *cursor = text; cursor && *cursor; ++cursor) {
        if (*cursor == SHELL_ARRAY_ELEMENT_SEP) {
            *cursor = ' ';
        }
    }
}

/* "$*": the elements joined with IFS's first character, or nothing if IFS is empty. */
static char *shellJoinWithIfs(char **items, size_t count) {
    const char *ifs = shellCurrentIfs();
    char separator = ifs ? ifs[0] : ' ';
    size_t total = 1;
    for (size_t i = 0; i < count; ++i) {
        total += (items[i] ? strlen(items[i]) : 0) + 1;
    }
    char *out = (char *)malloc(total);
    if (!out) {
        return NULL;
    }
    size_t length = 0;
    for (size_t i = 0; i < count; ++i) {
        if (i > 0 && separator) {
            out[length++] = separator;
        }
        size_t n = items[i] ? strlen(items[i]) : 0;
        if (n > 0) {
            memcpy(out + length, items[i], n);
            length += n;
        }
    }
    out[length] = '\0';
    return out;
}

/* The word inside ${x:-word}: the lexer left it as raw shell text. Quotes become the
 * markers shellExpandWord reads, and nested expansions stay as they are. */
static char *shellParamMarkWord(const char *raw, size_t len, bool in_double) {
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferEnsure(&out, &length, &capacity, len + 8);
    if (out) {
        /* An empty word leaves the loop below with nothing appended. */
        out[0] = '\0';
    }
    bool in_inner_double = false;
    size_t i = 0;
    while (i < len) {
        char c = raw[i];
        bool quoted_context = in_double || in_inner_double;
        if (c == '\\' && i + 1 < len) {
            char next = raw[i + 1];
            if (next == '\n') {
                i += 2;
                continue;
            }
            if (!quoted_context || next == '$' || next == '`' || next == '"' || next == '\\') {
                shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
                shellBufferAppendChar(&out, &length, &capacity, next);
                shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
                i += 2;
                continue;
            }
        }
        if (c == '\'' && !quoted_context) {
            size_t stop = shellScanSingleQuoted(raw, len, i + 1);
            if (stop == SHELL_SCAN_UNTERMINATED) {
                stop = len + 1;
            }
            shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
            shellBufferAppendSlice(&out, &length, &capacity, raw + i + 1, stop - i - 2);
            shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
            i = stop;
            continue;
        }
        if (c == '"') {
            in_inner_double = !in_inner_double;
            shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_DOUBLE);
            i++;
            continue;
        }
        if (c == '$' && i + 1 < len && raw[i + 1] == '"' && !quoted_context) {
            i++;
            continue;
        }
        if (c == '$' && i + 1 < len && raw[i + 1] == '\'' && !quoted_context) {
            char *decoded = (char *)malloc(len - i + 1);
            size_t decoded_len = 0;
            size_t stop = decoded ? shellScanAnsiC(raw, len, i + 2, decoded, &decoded_len) : len;
            shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
            for (size_t k = 0; decoded && k < decoded_len; ++k) {
                if (decoded[k] == SHELL_QUOTE_MARK_SINGLE || decoded[k] == SHELL_QUOTE_MARK_DOUBLE ||
                    decoded[k] == SHELL_QUOTE_MARK_BYTE) {
                    shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_BYTE);
                }
                shellBufferAppendChar(&out, &length, &capacity, decoded[k]);
            }
            shellBufferAppendChar(&out, &length, &capacity, SHELL_QUOTE_MARK_SINGLE);
            free(decoded);
            i = stop == SHELL_SCAN_UNTERMINATED ? len : stop;
            continue;
        }
        if (c == '$' || c == '`') {
            size_t stop = c == '$' ? shellScanDollar(raw, len, i, quoted_context) : shellScanBacktick(raw, len, i + 1);
            if (stop == SHELL_SCAN_UNTERMINATED || stop > len) {
                stop = len;
            }
            shellBufferAppendSlice(&out, &length, &capacity, raw + i, stop - i);
            i = stop;
            continue;
        }
        shellBufferAppendChar(&out, &length, &capacity, c);
        i++;
    }
    if (!out) {
        return strdup("");
    }
    return out;
}

static char *shellAnsiQuoteValue(const char *value);
static bool shellValueHasControlChar(const char *value);

static char *shellParamExpandWord(const char *raw, size_t len, bool in_double, bool **out_map, size_t *out_map_len) {
    char *marked = shellParamMarkWord(raw, len, in_double);
    if (!marked) {
        return NULL;
    }
    uint8_t flags = in_double ? SHELL_WORD_FLAG_DOUBLE_QUOTED : 0;
    char *expanded = shellExpandWord(marked, flags, NULL, 0, out_map, out_map_len, NULL);
    free(marked);
    return expanded;
}

/* One that isn't split, whatever the word around it is. */
static char *shellParamExpandWhole(const char *raw, size_t len, bool **out_map, size_t *out_map_len) {
    const ShellStarStyle outer = gShellWordContext.star;
    gShellWordContext.star = SHELL_STAR_JOINED;
    char *expanded = shellParamExpandWord(raw, len, false, out_map, out_map_len);
    gShellWordContext.star = outer;
    shellFlattenArraySeparators(expanded);
    return expanded;
}

/* The word behind the second slash. An `&` in it stands for what matched, unless it was quoted, or an expansion gave it
 * as `\&`. out_matches marks those that do, and is NULL when there are none. */
static char *shellParamExpandReplacement(const char *raw, size_t len, bool **out_matches) {
    bool *map = NULL;
    size_t map_len = 0;
    char *text = shellParamExpandWhole(raw, len, &map, &map_len);
    *out_matches = NULL;
    const size_t text_len = text && strpbrk(text, "&\\") && shellShoptOptionEnabled("patsub_replacement") ? strlen(text) : 0;
    bool *matches = text_len ? (bool *)calloc(text_len, sizeof(bool)) : NULL;
    if (matches) {
        size_t used = 0;
        for (size_t i = 0; i < text_len; ++i) {
            const bool quoted = map && i < map_len && map[i];
            if (!quoted && text[i] == '\\' && (text[i + 1] == '\\' || text[i + 1] == '&')) {
                i++;
            } else {
                matches[used] = !quoted && text[i] == '&';
            }
            text[used++] = text[i];
        }
        text[used] = '\0';
    }
    free(map);
    *out_matches = matches;
    return text;
}

/* A pattern word: what came from quotes is literal, and an unquoted expansion still
 * matches as a pattern. Double quotes around the whole ${...} make no difference here. */
static char *shellParamExpandPattern(const char *raw, size_t len) {
    bool *map = NULL;
    size_t map_len = 0;
    char *text = shellParamExpandWhole(raw, len, &map, &map_len);
    if (!text) {
        return NULL;
    }
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    size_t text_len = strlen(text);
    bool in_parens = false;
    for (size_t i = 0; i < text_len; ++i) {
        if (shellQuotedCharIsPattern(text, i, map, map_len, &in_parens)) {
            shellBufferAppendChar(&out, &length, &capacity, '\\');
        }
        shellBufferAppendChar(&out, &length, &capacity, text[i]);
    }
    free(map);
    free(text);
    if (!out) {
        return strdup("");
    }
    /* `${x#*(}` cuts up to a parenthesis unless extglob is on. */
    return shellExtglobFind(out) && !shellShoptOptionEnabled("extglob") ? shellPatternWithoutExtglob(out) : out;
}

static void shellParamBadSubstitution(const char *inner, size_t inner_len) {
    shellReportRecoverableError(gShellCurrentVm, true, "${%.*s}: bad substitution", (int)inner_len, inner);
    shellExpansionFail();
}

/* An index as a key. A negative one counts from the end, and one that comes before the start gives NULL. */
static char *shellIndexKey(long long index, long long end) {
    index += index < 0 ? end : 0;
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%lld", index);
    return index < 0 ? NULL : strdup(buffer);
}

/* The key of an associative array as a subscript writes it, NULL if its expansion failed. */
static char *shellParamSubscriptText(const char *subscript, size_t subscript_len) {
    bool *map = NULL;
    size_t map_len = 0;
    bool failed_before = gShellExpansionFailed;
    gShellExpansionFailed = false;
    char *key = shellParamExpandWhole(subscript, subscript_len, &map, &map_len);
    free(map);
    bool failed = gShellExpansionFailed;
    gShellExpansionFailed = failed_before || failed;
    if (key && failed) {
        free(key);
        return NULL;
    }
    return key;
}

/* Key to look an element up by: arithmetic for an indexed array, text for an associative
 * one. Past the start of the array by a negative index gives NULL, and so does a key with nothing in it. */
static char *shellParamSubscriptKey(const char *name, size_t name_len, const char *subscript, size_t subscript_len) {
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, name_len);
    if (shellArrayIsKeyed(var)) {
        char *key = shellParamSubscriptText(subscript, subscript_len);
        if (key && !*key) {
            free(key);
            key = NULL;
        }
        return key;
    }
    if (subscript_len == 1 && (*subscript == '@' || *subscript == '*')) {
        return NULL;
    }
    char *expr = (char *)malloc(subscript_len + 1);
    if (!expr) {
        return NULL;
    }
    memcpy(expr, subscript, subscript_len);
    expr[subscript_len] = '\0';
    long long value = 0;
    bool ok = shellArithmeticEvaluate(expr, &value, "");
    free(expr);
    if (!ok) {
        shellArithmeticExpansionFail();
        return NULL;
    }
    return shellIndexKey(value, shellArrayEnd(var));
}

/* False if the subscript's own arithmetic failed, reported by then. With no key and no failure there is no
 * such place: an index before the start of the array, or an empty key. */
static bool shellParamSubscriptKeyChecked(const char *name, size_t name_len, const char *subscript, size_t subscript_len,
                                          char **out_key) {
    bool failed_before = gShellExpansionFailed;
    gShellExpansionFailed = false;
    *out_key = shellParamSubscriptKey(name, name_len, subscript, subscript_len);
    bool failed = gShellExpansionFailed;
    gShellExpansionFailed = failed_before || failed;
    return !failed;
}


static void shellParamSubjectFree(ShellParamSubject *subject) {
    shellFreeArrayValues(subject->items, subject->count);
    free(subject->value);
    memset(subject, 0, sizeof(*subject));
}

static char **shellParamCopyItems(char **items, size_t count) {
    char **copy = (char **)calloc(count ? count : 1, sizeof(char *));
    if (!copy) {
        return NULL;
    }
    for (size_t i = 0; i < count; ++i) {
        copy[i] = strdup(items && items[i] ? items[i] : "");
    }
    return copy;
}

static bool shellParamLoadList(const char *name, size_t name_len, char style, ShellParamSubject *subject) {
    subject->is_list = true;
    subject->style = style;
    if (name_len == 1 && (name[0] == '@' || name[0] == '*')) {
        subject->count = gParamCount > 0 ? (size_t)gParamCount : 0;
        subject->items = shellParamCopyItems(gParamValues, subject->count);
        subject->is_set = subject->count > 0;
        return subject->items != NULL;
    }
    shellRefreshSpecialArray(name, name_len);
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, name_len);
    if (var) {
        subject->count = var->count;
        subject->items = shellParamCopyItems(var->values, var->count);
        subject->is_set = var->count > 0;
        return subject->items != NULL;
    }
    bool is_set = false;
    char *value = shellLookupParameterValueInternal(name, name_len, &is_set);
    if (!value) {
        return false;
    }
    if (is_set) {
        size_t count = 0;
        char **items = (char **)calloc(1, sizeof(char *));
        if (items) {
            items[0] = value;
            value = NULL;
            count = 1;
        }
        subject->items = items;
        subject->count = count;
        subject->is_set = true;
    }
    free(value);
    return true;
}

static bool shellParamLoadSubject(const char *name, size_t name_len, const char *subscript, size_t subscript_len,
                                  ShellParamSubject *subject) {
    memset(subject, 0, sizeof(*subject));
    if (name_len == 1 && (name[0] == '@' || name[0] == '*')) {
        return shellParamLoadList(name, name_len, name[0], subject);
    }
    if (subscript) {
        if (subscript_len == 1 && (subscript[0] == '@' || subscript[0] == '*')) {
            return shellParamLoadList(name, name_len, subscript[0], subject);
        }
        shellRefreshSpecialArray(name, name_len);
        char *key = NULL;
        bool key_ok = shellParamSubscriptKeyChecked(name, name_len, subscript, subscript_len, &key);
        if (key) {
            subject->value = shellElementValue(name, name_len, key);
            subject->is_set = subject->value != NULL;
            free(key);
        } else if (key_ok) {
            /* It is reported, and has no value. */
            shellReportRecoverableError(gShellCurrentVm, true, "%.*s: bad array subscript", (int)name_len, name);
        } else {
            subject->failed = true;
        }
        if (!subject->value) {
            subject->value = strdup("");
        }
        return subject->value != NULL;
    }
    if (name_len == 1 && name[0] == '!') {
        char buffer[32] = "";
        if (gShellRuntime.last_bg_pid > 0) {
            snprintf(buffer, sizeof(buffer), "%d", (int)gShellRuntime.last_bg_pid);
        }
        subject->value = strdup(buffer);
        subject->is_set = buffer[0] != '\0';
        return subject->value != NULL;
    }
    shellRefreshSpecialArray(name, name_len);
    subject->value = shellLookupParameterValueInternal(name, name_len, &subject->is_set);
    return subject->value != NULL;
}

/* The first bytes of a character, so a UTF-8 sequence is never cut. */
static size_t shellParamNextChar(const char *value, size_t len, size_t i) {
    i++;
    while (i < len && ((unsigned char)value[i] & 0xC0) == 0x80) {
        i++;
    }
    return i;
}

static bool shellParamPatternHasGlob(const char *pattern) {
    return strpbrk(pattern, "*?[\\") != NULL || shellExtglobFind(pattern) != NULL;
}

/* End of the longest match starting at `start`, or (size_t)-1. work is a private copy of value. */
static size_t shellParamMatchAt(char *work, size_t len, size_t start, const char *pattern, bool plain, size_t plain_len,
                                bool to_end, ShellPatternFlags flags) {
    if (plain) {
        if (start + plain_len > len || memcmp(work + start, pattern, plain_len) != 0) {
            return (size_t)-1;
        }
        size_t end = start + plain_len;
        return (to_end && end != len) ? (size_t)-1 : end;
    }
    if (shellExtglobFind(pattern)) {
        size_t end = shellExtglobMatch(pattern, work + start, len - start, flags,
                                       to_end ? SHELL_MATCH_ALL : SHELL_MATCH_LONGEST);
        return end == SIZE_MAX ? (size_t)-1 : start + end;
    }
    size_t end = len;
    while (true) {
        if (end == len || ((unsigned char)work[end] & 0xC0) != 0x80) {
            char saved = work[end];
            work[end] = '\0';
            int rc = shellPatternMatchEx(pattern, work + start, flags);
            work[end] = saved;
            if (rc == 0) {
                return end;
            }
        }
        if (to_end || end == start) {
            return (size_t)-1;
        }
        end--;
    }
}

/* anchor: 0 anywhere, '#' at the start, '%' at the end. `matches` marks what in the replacement stands for the match, and
 * may be NULL. */
static char *shellParamReplace(const char *value, const char *pattern, const char *replacement, const bool *matches, bool all,
                               char anchor) {
    const ShellPatternFlags flags = shellShoptOptionEnabled("nocasematch") ? SHELL_PATTERN_NOCASE : SHELL_PATTERN_NONE;
    size_t len = strlen(value);
    if (!*pattern && !anchor) {
        return strdup(value);
    }
    char *work = strdup(value);
    if (!work) {
        return NULL;
    }
    bool plain = flags == SHELL_PATTERN_NONE && !shellParamPatternHasGlob(pattern);
    size_t plain_len = strlen(pattern);
    /* A match may be empty, but bash looks for one at the end of the text only for ${x/%*(a)/-} and
     * ${x/%?(a)/-}, and with no text at all for what starts with a star: ${x//(star)/-} is one `-`. */
    bool at_end = !*pattern || (*pattern == '*' && (len == 0 || anchor == '%')) || (*pattern == '?' && anchor == '%');
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    size_t pos = 0;
    while (pos <= len) {
        size_t start = pos;
        size_t end = (size_t)-1;
        while (start <= len) {
            if ((anchor != '#' || start == 0) && (start < len || at_end)) {
                end = shellParamMatchAt(work, len, start, pattern, plain, plain_len, anchor == '%', flags);
            }
            if (end != (size_t)-1 || anchor == '#') {
                break;
            }
            if (start == len) {
                break;
            }
            start = shellParamNextChar(value, len, start);
        }
        if (end == (size_t)-1) {
            break;
        }
        shellBufferAppendSlice(&out, &length, &capacity, value + pos, start - pos);
        if (!matches) {
            shellBufferAppendString(&out, &length, &capacity, replacement);
        }
        for (size_t i = 0; matches && replacement[i]; ++i) {
            if (matches[i]) {
                shellBufferAppendSlice(&out, &length, &capacity, value + start, end - start);
            } else {
                shellBufferAppendChar(&out, &length, &capacity, replacement[i]);
            }
        }
        if (end == start) {
            if (!all || start >= len) {
                pos = start;
                break;
            }
            size_t next = shellParamNextChar(value, len, start);
            shellBufferAppendSlice(&out, &length, &capacity, value + start, next - start);
            pos = next;
        } else {
            pos = end;
        }
        if (!all || anchor) {
            break;
        }
    }
    if (pos < len) {
        shellBufferAppendSlice(&out, &length, &capacity, value + pos, len - pos);
    }
    free(work);
    return out ? out : strdup("");
}

/* ${x^^}, ${x,}, ${x~} and the like, declare -u and -l. With a pattern only the characters it matches change. */
static char *shellParamChangeCase(const char *value, ShellCaseChange change, bool all, const char *pattern) {
    const size_t len = strlen(value);
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    if (!shellBufferEnsure(&out, &length, &capacity, len)) {
        return NULL;
    }
    out[0] = '\0';
    size_t size = 1;
    for (size_t i = 0; i < len; i += size) {
        uint32_t codepoint = (unsigned char)value[i];
        size = 1;
        if (codepoint >= 0x80 && !decodeUtf8Codepoint(value + i, len - i, &codepoint, &size)) {
            codepoint = 0; /* a byte that is no character stays */
            size = 1;
        }
        uint32_t changed = codepoint ? shellUtf8ChangeCase(codepoint, change != SHELL_CASE_LOWER) : 0;
        if (change == SHELL_CASE_OTHER && changed == codepoint && codepoint) {
            changed = shellUtf8ChangeCase(codepoint, false);
        }
        char one[8] = "";
        if (changed != codepoint && pattern && *pattern && size < sizeof(one)) {
            memcpy(one, value + i, size);
        }
        if (changed == codepoint || (one[0] && shellPatternMatch(pattern, one) != 0)) {
            shellBufferAppendSlice(&out, &length, &capacity, value + i, size);
        } else if (changed < 0x80) {
            shellBufferAppendChar(&out, &length, &capacity, (char)changed);
        } else {
            char encoded[5];
            shellBufferAppendSlice(&out, &length, &capacity, encoded, encodeUtf8Codepoint(changed, encoded));
        }
        if (!all) {
            shellBufferAppendString(&out, &length, &capacity, value + i + size);
            break;
        }
    }
    return out;
}

/* Quoted so that it reads back as the same word: ${x@Q}. */
static char *shellParamQuote(const char *value) {
    if (shellValueHasControlChar(value)) {
        return shellAnsiQuoteValue(value);
    }
    char *out = NULL;
    size_t length = 0;
    size_t capacity = 0;
    shellBufferAppendChar(&out, &length, &capacity, '\'');
    for (const char *cursor = value; *cursor; ++cursor) {
        if (*cursor == '\'') {
            shellBufferAppendString(&out, &length, &capacity, "'\\''");
        } else {
            shellBufferAppendChar(&out, &length, &capacity, *cursor);
        }
    }
    shellBufferAppendChar(&out, &length, &capacity, '\'');
    return out;
}

static size_t shellPrintfEscape(const char *text, bool argument, char bytes[6], size_t *count, bool *stop);

/* As between $' and ': ${x@E}. */
static char *shellParamDecodeEscapes(const char *value) {
    ShellText out = {0};
    shellTextAdd(&out, "");
    for (const char *cursor = value; *cursor;) {
        char bytes[6];
        size_t count = 1;
        size_t used = 1;
        bool stop = false;
        bytes[0] = *cursor;
        if (cursor[0] == '\\' && cursor[1] == 'c' && cursor[2]) {
            bytes[0] = (char)(cursor[2] == '?' ? 0x7f : cursor[2] & 0x1f);
            used = 3;
        } else if (cursor[0] == '\\' && cursor[1]) {
            used = shellPrintfEscape(cursor, false, bytes, &count, &stop);
        }
        if (count > 0 && !bytes[0]) {
            break;
        }
        shellTextAddSlice(&out, bytes, count);
        cursor += used;
    }
    return out.text;
}

static bool shellVariableHasNoValue(const char *name);
static size_t shellDeclareFlags(const char *name, const ShellArrayVariable *array_var, char *flags);
static void shellTextAddArray(ShellText *out, const ShellArrayVariable *array_var, bool declared);

static void shellTextAddParamQuoted(ShellText *out, const char *value) {
    char *quoted = shellParamQuote(value);
    shellTextAdd(out, quoted);
    free(quoted);
}

/* ${x@A} ${x@a} ${x@K} ${x@k}: what is said of the variable and not made of its value. For a list, these leave one word
 * behind, but `a` one for each element, and `k` the keys and the values as words. */
static void shellParamDescribe(const char *written, size_t name_len, char letter, ShellParamSubject *subject) {
    const bool positional = !isalpha((unsigned char)written[0]) && written[0] != '_';
    char *name = strndup(written, name_len);
    char *target = shellNameRefVariable(name);
    if (target) {
        free(name);
        name = target;
    }
    const ShellArrayVariable *array_var = positional ? NULL : shellArrayRegistryFindConst(name);
    char flags[8] = "";
    if (!positional && (subject->is_set || array_var || shellVariableHasNoValue(name))) {
        (void)shellDeclareFlags(name, array_var, flags);
    }
    ShellText out = {0};
    shellTextAdd(&out, "");
    if (letter == 'a') {
        shellTextAdd(&out, flags);
    } else if (letter == 'A' && positional) {
        if (subject->is_list && subject->count > 0) {
            shellTextAdd(&out, "set --");
            for (size_t i = 0; i < subject->count; ++i) {
                shellTextAdd(&out, " ");
                shellTextAddParamQuoted(&out, subject->items[i]);
            }
        }
    } else if (letter == 'A') {
        if (*flags && (subject->is_set || array_var || shellVariableHasNoValue(name))) {
            shellTextAdd(&out, "declare -");
            shellTextAdd(&out, flags);
            shellTextAdd(&out, " ");
        }
        const bool whole = subject->is_list && array_var && !shellVariableHasNoValue(name);
        if (*flags || subject->is_set) {
            shellTextAdd(&out, name);
        }
        if (whole) {
            shellTextAdd(&out, "=");
            shellTextAddArray(&out, array_var, true);
        } else if (subject->is_set) {
            shellTextAdd(&out, "=");
            shellTextAddParamQuoted(&out, subject->is_list ? subject->items[0] : subject->value);
        }
    } else if (array_var && subject->is_list) {
        if (letter == 'K') {
            shellTextAddArray(&out, array_var, false);
        } else {
            char **words = (char **)calloc(array_var->count * 2 + 1, sizeof(char *));
            for (size_t i = 0; words && i < array_var->count; ++i) {
                char number[24];
                snprintf(number, sizeof(number), "%zu", i);
                words[i * 2] = strdup(array_var->keys ? array_var->keys[i] : number);
                words[i * 2 + 1] = strdup(array_var->values[i] ? array_var->values[i] : "");
            }
            shellFreeArrayValues(subject->items, subject->count);
            subject->items = words;
            subject->count = words ? array_var->count * 2 : 0;
            free(name);
            free(out.text);
            return;
        }
    } else if (subject->is_list) {
        /* The positional parameters: each quoted. */
        for (size_t i = 0; i < subject->count; ++i) {
            char *quoted = shellParamQuote(subject->items[i]);
            free(subject->items[i]);
            subject->items[i] = quoted;
        }
        free(name);
        free(out.text);
        return;
    } else if (subject->is_set) {
        shellTextAddParamQuoted(&out, subject->value);
    }
    free(name);
    if (!subject->is_list) {
        free(subject->value);
        subject->value = out.text;
        return;
    }
    if (letter != 'a') {
        shellFreeArrayValues(subject->items, subject->count);
        subject->items = (char **)calloc(1, sizeof(char *));
        subject->count = 0;
        if (subject->items && out.text && *out.text) {
            subject->items[subject->count++] = strdup(out.text);
        }
    }
    for (size_t i = 0; letter == 'a' && i < subject->count; ++i) {
        free(subject->items[i]);
        subject->items[i] = strdup(out.text ? out.text : "");
    }
    free(out.text);
}

typedef enum {
    SHELL_PARAM_OP_REMOVE,
    SHELL_PARAM_OP_REPLACE,
    SHELL_PARAM_OP_CASE,
    SHELL_PARAM_OP_QUOTE,
    SHELL_PARAM_OP_ESCAPES,
    SHELL_PARAM_OP_PROMPT
} ShellParamOpKind;

typedef struct {
    ShellParamOpKind kind;
    bool suffix;
    bool all;
    ShellCaseChange change;
    char anchor;
    const char *pattern;
    const char *replacement;
    const bool *matches; /* where in the replacement what matched goes */
} ShellParamOp;

static char *shellParamApplyOp(const ShellParamOp *op, const char *value) {
    switch (op->kind) {
        case SHELL_PARAM_OP_REMOVE:
            return op->suffix ? shellRemovePatternSuffix(value, op->pattern, op->all)
                              : shellRemovePatternPrefix(value, op->pattern, op->all);
        case SHELL_PARAM_OP_REPLACE:
            return shellParamReplace(value, op->pattern, op->replacement, op->matches, op->all, op->anchor);
        case SHELL_PARAM_OP_CASE:
            return shellParamChangeCase(value, op->change, op->all, op->pattern);
        case SHELL_PARAM_OP_QUOTE:
            return shellParamQuote(value);
        case SHELL_PARAM_OP_ESCAPES:
            return shellParamDecodeEscapes(value);
        case SHELL_PARAM_OP_PROMPT:
            return shellRuntimeExpandPrompt(value);
    }
    return NULL;
}

/* Where the pattern of ${x/pattern/word} ends. */
static size_t shellParamPatternEnd(const char *raw, size_t len) {
    size_t i = 0;
    while (i < len) {
        char c = raw[i];
        if (c == '/') {
            return i;
        }
        if (c == '\\') {
            i += 2;
        } else if (c == '\'') {
            size_t stop = shellScanSingleQuoted(raw, len, i + 1);
            i = stop == SHELL_SCAN_UNTERMINATED ? len : stop;
        } else if (c == '"') {
            size_t stop = shellScanDoubleQuoted(raw, len, i + 1);
            i = stop == SHELL_SCAN_UNTERMINATED ? len : stop;
        } else if (c == '$') {
            size_t stop = shellScanDollar(raw, len, i, false);
            i = stop == SHELL_SCAN_UNTERMINATED ? len : stop;
        } else if (c == '`') {
            size_t stop = shellScanBacktick(raw, len, i + 1);
            i = stop == SHELL_SCAN_UNTERMINATED ? len : stop;
        } else {
            i++;
        }
    }
    return len;
}

/* The offset and length of ${x:offset:length}. */
static bool shellParamEvalSlice(const char *label, const char *raw, size_t len, long long *out_offset, bool *out_has_length,
                                long long *out_length) {
    size_t split = len;
    int depth = 0;
    int ternary = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = raw[i];
        if (c == '(') {
            depth++;
        } else if (c == ')') {
            depth--;
        } else if (depth == 0 && c == '?') {
            ternary++;
        } else if (depth == 0 && c == ':') {
            if (ternary > 0) {
                ternary--;
            } else {
                split = i;
                break;
            }
        }
    }
    char *expr = (char *)malloc(len + 1);
    if (!expr) {
        return false;
    }
    memcpy(expr, raw, split);
    expr[split] = '\0';
    bool ok = shellArithmeticEvaluate(expr, out_offset, label);
    if (ok) {
        *out_has_length = split < len;
        if (*out_has_length) {
            memcpy(expr, raw + split + 1, len - split - 1);
            expr[len - split - 1] = '\0';
            ok = shellArithmeticEvaluate(expr, out_length, label);
        }
    }
    if (!ok) {
        shellArithmeticExpansionFail();
    }
    free(expr);
    return ok;
}

static char *shellParamSliceScalar(const char *value, long long offset, bool has_length, long long length) {
    size_t value_len = strlen(value);
    bool utf8 = value_len > 0 && isValidUtf8Bytes(value, value_len);
    long long logical = utf8 ? (long long)utf8CodepointCount(value, value_len) : (long long)value_len;
    if (offset < 0) {
        offset += logical;
        if (offset < 0) {
            return strdup("");
        }
    }
    if (offset > logical) {
        return strdup("");
    }
    long long end = logical;
    if (has_length) {
        end = length < 0 ? logical + length : offset + length;
        if (end > logical) {
            end = logical;
        }
        if (end < offset) {
            if (length < 0) {
                shellReportRecoverableError(gShellCurrentVm, true, "%lld: substring expression < 0", length);
                shellExpansionFail();
            }
            return strdup("");
        }
    }
    size_t start_byte = utf8 ? utf8ByteOffsetForCodepointIndex(value, value_len, (size_t)offset) : (size_t)offset;
    size_t end_byte = utf8 ? utf8ByteOffsetForCodepointIndex(value, value_len, (size_t)end) : (size_t)end;
    size_t n = end_byte - start_byte;
    char *out = (char *)malloc(n + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, value + start_byte, n);
    out[n] = '\0';
    return out;
}

/* ${@:1:2} and ${a[@]:1:2}. Positional parameters count from $0. */
static void shellParamSliceList(ShellParamSubject *subject, bool positional, long long offset, bool has_length,
                                long long length) {
    size_t count = subject->count;
    long long total = (long long)count + (positional ? 1 : 0);
    if (offset < 0) {
        offset += total;
    }
    if (has_length && length < 0) {
        shellReportRecoverableError(gShellCurrentVm, true, "%lld: substring expression < 0", length);
        shellExpansionFail();
        length = 0;
    }
    char **kept = (char **)calloc(count + 1, sizeof(char *));
    size_t kept_count = 0;
    if (kept && offset >= 0) {
        for (long long logical = offset; logical < total; ++logical) {
            if (has_length && logical - offset >= length) {
                break;
            }
            if (positional && logical == 0) {
                kept[kept_count++] = strdup(gShellArg0 ? gShellArg0 : "exsh");
            } else {
                size_t index = (size_t)(logical - (positional ? 1 : 0));
                kept[kept_count++] = subject->items[index];
                subject->items[index] = NULL;
            }
        }
    }
    shellFreeArrayValues(subject->items, count);
    subject->items = kept;
    subject->count = kept_count;
}

static char *shellParamFinishList(const ShellParamSubject *subject, bool in_double, bool *out_array, size_t *out_count) {
    if (subject->style == '*' && (in_double || gShellWordContext.star == SHELL_STAR_JOINED)) {
        return shellJoinWithIfs(subject->items, subject->count);
    }
    if (out_array) {
        *out_array = true;
    }
    if (out_count) {
        *out_count = subject->count;
    }
    return shellJoinArrayValuesWithSeparator(subject->items, subject->count, SHELL_ARRAY_ELEMENT_SEP);
}

static int shellParamCompareStrings(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* ${!prefix*}: the names of the set variables. */
static char **shellVariableNamesSorted(size_t *out_count, bool all);

static char *shellParamNamesWithPrefix(const char *prefix, size_t prefix_len, char style, bool in_double,
                                       bool *out_array, size_t *out_count) {
    ShellParamSubject subject;
    memset(&subject, 0, sizeof(subject));
    subject.is_list = true;
    subject.style = gShellWordContext.star == SHELL_STAR_HERE_DOCUMENT ? '@' : style;
    size_t capacity = 0;
    size_t count = 0;
    char **names = shellVariableNamesSorted(&count, true);
    for (size_t i = 0; i < count; ++i) {
        if (strncmp(names[i], prefix, prefix_len) == 0 &&
            (shellVariableIsSet(names[i]) || shellArrayRegistryFindConst(names[i]))) {
            shellAppendArrayValue(&subject.items, &subject.count, &capacity, names[i]);
        } else {
            free(names[i]);
        }
    }
    free(names);
    char *result = shellParamFinishList(&subject, in_double, out_array, out_count);
    shellParamSubjectFree(&subject);
    return result;
}

/* ${!a[@]}: the indices or keys of an array. */
static char *shellParamArrayKeys(const char *name, size_t name_len, char style, bool in_double, bool *out_array,
                                 size_t *out_count) {
    ShellParamSubject subject;
    memset(&subject, 0, sizeof(subject));
    subject.is_list = true;
    subject.style = gShellWordContext.star == SHELL_STAR_HERE_DOCUMENT ? '@' : style;
    shellRefreshSpecialArray(name, name_len);
    const ShellArrayVariable *var = shellArrayRegistryLookup(name, name_len);
    size_t capacity = 0;
    if (var) {
        for (size_t i = 0; i < var->count; ++i) {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%zu", i);
            char *key = strdup((var->keys && var->keys[i]) ? var->keys[i] : buffer);
            if (key) {
                shellAppendArrayValue(&subject.items, &subject.count, &capacity, key);
            }
        }
    } else {
        bool is_set = false;
        free(shellLookupParameterValueInternal(name, name_len, &is_set));
        if (is_set) {
            char *key = strdup("0");
            if (key) {
                shellAppendArrayValue(&subject.items, &subject.count, &capacity, key);
            }
        }
    }
    char *result = shellParamFinishList(&subject, in_double, out_array, out_count);
    shellParamSubjectFree(&subject);
    return result;
}

/* The name and optional subscript at the start of a parameter expression. */
static bool shellParamParseName(const char *inner, size_t inner_len, size_t *out_name_len, const char **out_subscript,
                                size_t *out_subscript_len, size_t *out_consumed) {
    *out_subscript = NULL;
    *out_subscript_len = 0;
    if (inner_len == 0) {
        return false;
    }
    size_t name_len = 0;
    unsigned char first = (unsigned char)inner[0];
    if (strchr("@*?$!-#", first)) {
        name_len = 1;
    } else if (isdigit(first)) {
        while (name_len < inner_len && isdigit((unsigned char)inner[name_len])) {
            name_len++;
        }
    } else if (!consumeShellIdentifier(inner, inner_len, &name_len, false)) {
        return false;
    } else if (name_len < inner_len && inner[name_len] == '[') {
        size_t i = name_len + 1;
        int depth = 1;
        while (i < inner_len && depth > 0) {
            char c = inner[i];
            if (c == '\'' || c == '"') {
                size_t stop = c == '\'' ? shellScanSingleQuoted(inner, inner_len, i + 1)
                                        : shellScanDoubleQuoted(inner, inner_len, i + 1);
                if (stop == SHELL_SCAN_UNTERMINATED) {
                    return false;
                }
                i = stop;
                continue;
            }
            if (c == '[') {
                depth++;
            } else if (c == ']') {
                depth--;
            }
            i++;
        }
        if (depth != 0) {
            return false;
        }
        *out_subscript = inner + name_len + 1;
        *out_subscript_len = i - name_len - 2;
        *out_name_len = name_len;
        *out_consumed = i;
        return true;
    }
    *out_name_len = name_len;
    *out_consumed = name_len;
    return true;
}

static char *shellExpandBraceParameter(const char *inner, size_t inner_len, bool in_double, bool *out_array,
                                       size_t *out_count, bool **out_map, size_t *out_map_len);

static char *shellParamLength(const char *inner, size_t inner_len) {
    size_t name_len = 0;
    size_t consumed = 0;
    const char *subscript = NULL;
    size_t subscript_len = 0;
    if (!shellParamParseName(inner, inner_len, &name_len, &subscript, &subscript_len, &consumed) ||
        consumed != inner_len) {
        return NULL;
    }
    ShellParamSubject subject;
    if (!shellParamLoadSubject(inner, name_len, subscript, subscript_len, &subject)) {
        return NULL;
    }
    size_t length = 0;
    /* An array counts 0 for an element it hasn't. A name with nothing behind it is an error. */
    bool is_set = subject.is_list ? subject.count > 0 : subject.is_set;
    if (!is_set && gShellRuntime.nounset_enabled && !gShellWordContext.nounset_suppressed && !strchr("?$-#@*", inner[0]) &&
        !shellArrayRegistryLookup(inner, name_len)) {
        shellReportRecoverableError(gShellCurrentVm, true, "%.*s: unbound variable", (int)name_len, inner);
        shellExpansionFail();
    }
    if (subject.is_list) {
        length = subject.count;
    } else {
        length = subject.value ? strlen(subject.value) : 0;
        if (length > 0 && isValidUtf8Bytes(subject.value, length)) {
            length = utf8CodepointCount(subject.value, length);
        }
    }
    shellParamSubjectFree(&subject);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%zu", length);
    return strdup(buffer);
}

/* ${!@} and ${!*}: "$*" names the variable, and what follows applies to that. With no positional
 * parameters nothing is named, so only a default gives anything. */
static char *shellParamIndirectPositional(const char *inner, size_t inner_len, bool in_double, bool *out_array,
                                          size_t *out_count, bool **out_map, size_t *out_map_len) {
    const char *op = inner + 2;
    size_t op_len = inner_len - 2;
    if (op_len > 0 && !strchr(":-=+?#%/@", op[0])) {
        shellParamBadSubstitution(inner, inner_len);
        return strdup("");
    }
    bool colon_assign = op_len > 1 && op[0] == ':' && op[1] == '=';
    bool assigns = colon_assign || (op_len > 0 && op[0] == '=');
    ShellParamSubject positional;
    if (!shellParamLoadSubject(inner + 1, 1, NULL, 0, &positional)) {
        return strdup("");
    }
    char *target = positional.count > 0 ? shellJoinWithIfs(positional.items, positional.count) : NULL;
    bool any = positional.count > 0;
    shellParamSubjectFree(&positional);
    if (!any) {
        if (assigns) {
            shellReportRecoverableError(gShellCurrentVm, true, "$!%c: cannot assign in this way", inner[1]);
            shellExpansionFail();
            return strdup("");
        }
        if (gShellRuntime.nounset_enabled && !gShellWordContext.nounset_suppressed && op_len == 0) {
            shellReportRecoverableError(gShellCurrentVm, true, "!%c: unbound variable", inner[1]);
            shellExpansionFail();
            return strdup("");
        }
        size_t skip = op_len > 0 && op[0] == ':' ? 1 : 0;
        if (op_len > skip && op[skip] == '-') {
            return shellParamExpandWord(op + skip + 1, op_len - skip - 1, in_double, out_map, out_map_len);
        }
        return strdup("");
    }
    if (!target) {
        return NULL;
    }
    size_t target_len = strlen(target);
    size_t name_len = 0;
    size_t consumed = 0;
    const char *subscript = NULL;
    size_t subscript_len = 0;
    if (target_len == 0 || !shellParamParseName(target, target_len, &name_len, &subscript, &subscript_len, &consumed) ||
        consumed != target_len) {
        shellReportRecoverableError(gShellCurrentVm, true, "%s: invalid variable name", target);
        shellExpansionFail();
        free(target);
        return strdup("");
    }
    if (assigns) {
        /* The name holds a value, and that is all this gives. It takes no new one. */
        ShellParamSubject named;
        bool present = false;
        if (shellParamLoadSubject(target, name_len, subscript, subscript_len, &named)) {
            present = named.is_set && named.value && (!colon_assign || named.value[0]);
            shellParamSubjectFree(&named);
        }
        if (!present) {
            shellReportRecoverableError(gShellCurrentVm, true, "$!%c: cannot assign in this way", inner[1]);
            shellExpansionFail();
            free(target);
            return strdup("");
        }
    }
    char *combined = (char *)malloc(target_len + op_len + 1);
    if (!combined) {
        free(target);
        return NULL;
    }
    memcpy(combined, target, target_len);
    memcpy(combined + target_len, op, op_len);
    combined[target_len + op_len] = '\0';
    free(target);
    char *result = shellExpandBraceParameter(combined, target_len + op_len, in_double, out_array, out_count, out_map,
                                             out_map_len);
    free(combined);
    return result;
}

static char *shellExpandBraceParameter(const char *inner, size_t inner_len, bool in_double, bool *out_array,
                                       size_t *out_count, bool **out_map, size_t *out_map_len) {
    if (inner_len == 0) {
        shellParamBadSubstitution(inner, inner_len);
        return strdup("");
    }

    /* ${#x}. A `#` followed by an operator is $# with that operator: ${#:-e}. */
    if (inner[0] == '#' && inner_len > 1 &&
        !(strchr(":-=?+%#/", inner[1]) && !(inner_len == 2 && inner[1] != ':') )) {
        char *length = shellParamLength(inner + 1, inner_len - 1);
        if (!length) {
            shellParamBadSubstitution(inner, inner_len);
            return strdup("");
        }
        return length;
    }
    /* ${!name}, ${!name[@]}, ${!prefix*}. An operator right after the `!` is $! with that
     * operator: ${!:-x}. */
    if (inner[0] == '!' && inner_len > 1 && !strchr(":-=+%/^,", inner[1])) {
        const char *rest = inner + 1;
        size_t rest_len = inner_len - 1;
        if (rest[0] == '!' || rest[0] == '$') {
            shellParamBadSubstitution(inner, inner_len);
            return strdup("");
        }
        if (rest[0] == '@' || rest[0] == '*') {
            return shellParamIndirectPositional(inner, inner_len, in_double, out_array, out_count, out_map, out_map_len);
        }
        char last = rest[rest_len - 1];
        size_t name_len = 0;
        if ((last == '*' || last == '@') && rest_len > 1 &&
            consumeShellIdentifier(rest, rest_len - 1, &name_len, false) && name_len == rest_len - 1) {
            return shellParamNamesWithPrefix(rest, name_len, last, in_double, out_array, out_count);
        }
        size_t consumed = 0;
        const char *subscript = NULL;
        size_t subscript_len = 0;
        if (!shellParamParseName(rest, rest_len, &name_len, &subscript, &subscript_len, &consumed)) {
            shellParamBadSubstitution(inner, inner_len);
            return strdup("");
        }
        if (subscript && subscript_len == 1 && (subscript[0] == '@' || subscript[0] == '*') && consumed == rest_len) {
            return shellParamArrayKeys(rest, name_len, subscript[0], in_double, out_array, out_count);
        }
        ShellParamSubject reference;
        char *written = subscript ? NULL : strndup(rest, name_len);
        char *stands_for = written ? shellNameRefTarget(written) : NULL;
        free(written);
        if (stands_for) {
            /* ${!r} of a reference is the name that it stands for. */
            memset(&reference, 0, sizeof(reference));
            if (consumed == rest_len) {
                return stands_for;
            }
            reference.value = stands_for;
            reference.is_set = true;
        } else if (!shellParamLoadSubject(rest, name_len, subscript, subscript_len, &reference)) {
            return strdup("");
        }
        bool reference_set = reference.is_set;
        if (!reference_set && !reference.failed &&
            (isdigit((unsigned char)rest[0]) || shellArrayRegistryLookup(rest, name_len))) {
            /* An array without that element, and $5 of fewer: no value, and no error either. */
            shellParamSubjectFree(&reference);
            return shellExpandBraceParameter(rest, rest_len, in_double, out_array, out_count, out_map, out_map_len);
        }
        char *target = strdup(reference.value ? reference.value : "");
        shellParamSubjectFree(&reference);
        if (!target) {
            return NULL;
        }
        size_t target_len = strlen(target);
        size_t op_len = rest_len - consumed;
        /* It is the name of a variable and nothing else, or its value would be read as an
         * expansion: x='a:-$(rm f)' would run that, and x='!x' had no end. */
        size_t target_name_len = 0;
        size_t target_consumed = 0;
        if (!shellParamParseName(target, target_len, &target_name_len, &subscript, &subscript_len, &target_consumed) ||
            target_consumed != target_len) {
            if (reference_set) {
                shellReportRecoverableError(gShellCurrentVm, true, "%s: invalid variable name", target);
            } else {
                shellReportRecoverableError(gShellCurrentVm, true, "%.*s: invalid indirect expansion", (int)consumed, rest);
            }
            shellExpansionFail();
            free(target);
            return strdup("");
        }
        char *combined = (char *)malloc(target_len + op_len + 1);
        if (!combined) {
            free(target);
            return NULL;
        }
        memcpy(combined, target, target_len);
        memcpy(combined + target_len, rest + consumed, op_len);
        combined[target_len + op_len] = '\0';
        free(target);
        char *result = shellExpandBraceParameter(combined, target_len + op_len, in_double, out_array, out_count, out_map,
                                                 out_map_len);
        free(combined);
        return result;
    }

    size_t name_len = 0;
    size_t consumed = 0;
    const char *subscript = NULL;
    size_t subscript_len = 0;
    if (!shellParamParseName(inner, inner_len, &name_len, &subscript, &subscript_len, &consumed)) {
        shellParamBadSubstitution(inner, inner_len);
        return strdup("");
    }
    if (subscript && subscript_len == 0) {
        /* ${a[]}: the script goes on with the next line. */
        shellReportRecoverableError(gShellCurrentVm, true, "${%.*s}: bad substitution", (int)inner_len, inner);
        shellArithmeticExpansionFail();
        return strdup("");
    }
    const char *op = inner + consumed;
    size_t op_len = inner_len - consumed;

    ShellParamSubject subject;
    if (!shellParamLoadSubject(inner, name_len, subscript, subscript_len, &subject)) {
        return NULL;
    }
    if (subject.failed) {
        shellParamSubjectFree(&subject);
        return strdup("");
    }

    /* ${x:-word} ${x-word} ${x:=word} ${x=word} ${x:?word} ${x?word} ${x:+word} ${x+word} */
    bool colon = op_len >= 2 && op[0] == ':' && strchr("-=?+", op[1]);
    const bool alternative = colon || (op_len >= 1 && strchr("-=?+", op[0]));
    if (gShellWordContext.star == SHELL_STAR_HERE_DOCUMENT && subject.style == '*' &&
        !(op_len == 0 || alternative ? subscript != NULL : strchr("/^,", op[0]) != NULL)) {
        subject.style = '@'; /* bash has blanks there for $*, for a part of either list and for what a removal leaves */
    }
    if (alternative) {
        char kind = colon ? op[1] : op[0];
        const char *word = op + (colon ? 2 : 1);
        size_t word_len = op_len - (colon ? 2 : 1);
        bool present;
        if (subject.is_list) {
            present = subject.count > 0;
            if (colon && present && subject.count == 1 && !subject.items[0][0]) {
                present = false;
            }
        } else {
            present = subject.is_set && (!colon || subject.value[0] != '\0');
        }
        char *result = NULL;
        if (kind == '+') {
            if (present) {
                result = shellParamExpandWord(word, word_len, in_double, out_map, out_map_len);
            } else {
                result = strdup("");
            }
        } else if (present) {
            result = subject.is_list ? shellParamFinishList(&subject, in_double, out_array, out_count)
                                     : strdup(subject.value);
        } else if (kind == '-') {
            result = shellParamExpandWord(word, word_len, in_double, out_map, out_map_len);
        } else if (kind == '=') {
            const ShellStarStyle outer = gShellWordContext.star;
            gShellWordContext.star = SHELL_STAR_JOINED;
            result = shellParamExpandWord(word, word_len, in_double, NULL, NULL);
            gShellWordContext.star = outer;
            shellFlattenArraySeparators(result);
            if (result) {
                if (name_len == 1 && !isalpha((unsigned char)inner[0]) && inner[0] != '_') {
                    shellReportRecoverableError(gShellCurrentVm, true, "$%.*s: cannot assign in this way", (int)name_len,
                                                inner);
                    shellExpansionFail();
                } else if (isdigit((unsigned char)inner[0])) {
                    shellReportRecoverableError(gShellCurrentVm, true, "$%.*s: cannot assign in this way", (int)name_len,
                                                inner);
                    shellExpansionFail();
                } else {
                    char *name = strndup(inner, name_len);
                    if (name) {
                        bool stored = true;
                        if (subscript) {
                            char *key = shellParamSubscriptKey(inner, name_len, subscript, subscript_len);
                            if (key) {
                                stored = shellArrayRegistrySetElement(name, key, result);
                                free(key);
                            }
                        } else {
                            stored = shellAssignVariable(name, result, false);
                        }
                        if (!stored && *shellReadonlyGetErrorName()) {
                            shellReportReadonly(name);
                            shellArithmeticExpansionFail();
                        }
                        free(name);
                    }
                }
            }
        } else {
            char *message = word_len > 0 ? shellParamExpandWord(word, word_len, in_double, NULL, NULL) : NULL;
            shellReportRecoverableError(gShellCurrentVm, true, "%.*s: %s", (int)name_len, inner,
                                        message ? message : "parameter null or not set");
            free(message);
            shellExpansionFail();
            result = strdup("");
        }
        shellParamSubjectFree(&subject);
        return result;
    }

    if (!subject.is_list && !subject.is_set && gShellRuntime.nounset_enabled && !gShellWordContext.nounset_suppressed &&
        !strchr("?$-#", inner[0])) {
        const size_t written = subscript ? (size_t)(subscript - inner) + subscript_len + 1 : name_len;
        shellReportRecoverableError(gShellCurrentVm, true, "%.*s: unbound variable", (int)written, inner);
        shellExpansionFail();
        shellParamSubjectFree(&subject);
        return strdup("");
    }

    if (op_len == 0) {
        char *result = subject.is_list ? shellParamFinishList(&subject, in_double, out_array, out_count)
                                       : strdup(subject.value);
        shellParamSubjectFree(&subject);
        return result;
    }

    /* ${x:offset:length} */
    if (op[0] == ':') {
        long long offset = 0;
        long long length = 0;
        bool has_length = false;
        char *result = NULL;
        /* It reports under the name as written. Nothing to slice, and it is not worked out. */
        char *label = strndup(inner, (size_t)(op - inner));
        if (!subject.is_set && !(name_len == 1 && (inner[0] == '@' || inner[0] == '*'))) {
            result = subject.is_list ? shellParamFinishList(&subject, in_double, out_array, out_count) : strdup("");
        } else if (shellParamEvalSlice(label ? label : "", op + 1, op_len - 1, &offset, &has_length, &length)) {
            if (subject.is_list) {
                shellParamSliceList(&subject, name_len == 1 && (inner[0] == '@' || inner[0] == '*'), offset, has_length,
                                    length);
                result = shellParamFinishList(&subject, in_double, out_array, out_count);
            } else {
                result = shellParamSliceScalar(subject.value, offset, has_length, length);
            }
        } else {
            result = strdup("");
        }
        free(label);
        shellParamSubjectFree(&subject);
        return result;
    }

    ShellParamOp apply;
    memset(&apply, 0, sizeof(apply));
    char *pattern = NULL;
    char *replacement = NULL;
    bool *matches = NULL;
    if (op[0] == '#' || op[0] == '%') {
        apply.kind = SHELL_PARAM_OP_REMOVE;
        apply.suffix = op[0] == '%';
        apply.all = op_len >= 2 && op[1] == op[0];
        size_t skip = apply.all ? 2 : 1;
        pattern = shellParamExpandPattern(op + skip, op_len - skip);
        apply.pattern = pattern;
    } else if (op[0] == '/') {
        apply.kind = SHELL_PARAM_OP_REPLACE;
        size_t skip = 1;
        if (op_len >= 2 && op[1] == '/') {
            apply.all = true;
            skip = 2;
        } else if (op_len >= 2 && (op[1] == '#' || op[1] == '%')) {
            apply.anchor = op[1];
            skip = 2;
        }
        size_t rest_len = op_len - skip;
        size_t pattern_len = shellParamPatternEnd(op + skip, rest_len);
        pattern = shellParamExpandPattern(op + skip, pattern_len);
        if (pattern_len < rest_len) {
            replacement = shellParamExpandReplacement(op + skip + pattern_len + 1, rest_len - pattern_len - 1, &matches);
        } else {
            replacement = strdup("");
        }
        apply.pattern = pattern;
        apply.replacement = replacement;
        apply.matches = matches;
    } else if (op[0] == '^' || op[0] == ',' || op[0] == '~') {
        apply.kind = SHELL_PARAM_OP_CASE;
        apply.change = op[0] == '^' ? SHELL_CASE_UPPER : op[0] == ',' ? SHELL_CASE_LOWER : SHELL_CASE_OTHER;
        apply.all = op_len >= 2 && op[1] == op[0];
        size_t skip = apply.all ? 2 : 1;
        pattern = shellParamExpandPattern(op + skip, op_len - skip);
        apply.pattern = pattern;
    } else if (op_len == 2 && op[0] == '@' && strchr("AaKk", op[1])) {
        shellParamDescribe(inner, name_len, op[1], &subject);
        char *described = subject.is_list ? shellParamFinishList(&subject, in_double, out_array, out_count)
                                          : strdup(subject.value ? subject.value : "");
        shellParamSubjectFree(&subject);
        return described;
    } else if (op_len == 2 && op[0] == '@' && strchr("QUuLEP", op[1])) {
        if (strchr("QEP", op[1])) {
            apply.kind = op[1] == 'Q'   ? SHELL_PARAM_OP_QUOTE
                         : op[1] == 'E' ? SHELL_PARAM_OP_ESCAPES
                                        : SHELL_PARAM_OP_PROMPT;
        } else {
            apply.kind = SHELL_PARAM_OP_CASE;
            apply.change = op[1] != 'L' ? SHELL_CASE_UPPER : SHELL_CASE_LOWER;
            apply.all = op[1] != 'u';
        }
    } else {
        shellParamSubjectFree(&subject);
        shellParamBadSubstitution(inner, inner_len);
        return strdup("");
    }

    char *result = NULL;
    if (apply.pattern || (apply.kind != SHELL_PARAM_OP_REMOVE && apply.kind != SHELL_PARAM_OP_REPLACE)) {
        if (apply.kind == SHELL_PARAM_OP_QUOTE && !subject.is_list && !subject.is_set) {
            result = strdup(""); /* no value: not even quotes */
        } else if (subject.is_list) {
            for (size_t i = 0; i < subject.count; ++i) {
                char *changed = shellParamApplyOp(&apply, subject.items[i] ? subject.items[i] : "");
                if (changed) {
                    free(subject.items[i]);
                    subject.items[i] = changed;
                }
            }
            result = shellParamFinishList(&subject, in_double, out_array, out_count);
        } else {
            result = shellParamApplyOp(&apply, subject.value);
        }
    }
    free(pattern);
    free(replacement);
    free(matches);
    shellParamSubjectFree(&subject);
    return result ? result : strdup("");
}

/* ~, ~/x, ~user, ~+, ~-. Any quoted character in the prefix leaves it alone. */
static char *shellTildeExpansion(const char *text, size_t text_len, bool in_assignment, size_t *out_consumed) {
    size_t end = 1;
    while (end < text_len && text[end] != '/' && !(in_assignment && text[end] == ':')) {
        char c = text[end];
        if (c == SHELL_QUOTE_MARK_SINGLE || c == SHELL_QUOTE_MARK_DOUBLE || c == '$' || c == '`' || c == '\\' ||
            c == SHELL_ARRAY_ELEMENT_SEP) {
            return NULL;
        }
        end++;
    }
    *out_consumed = end;
    size_t name_len = end - 1;
    const char *name = text + 1;
    if (name_len == 0) {
        const char *home = NULL;
        char *value = NULL;
        bool is_set = false;
        value = shellLookupParameterValueInternal("HOME", 4, &is_set);
        if (is_set && value) {
            return value;
        }
        free(value);
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : NULL;
        return home ? strdup(home) : NULL;
    }
    if (name_len == 1 && (name[0] == '+' || name[0] == '-')) {
        bool is_set = false;
        const char *variable = name[0] == '+' ? "PWD" : "OLDPWD";
        char *value = shellLookupParameterValueInternal(variable, strlen(variable), &is_set);
        if (is_set && value) {
            return value;
        }
        free(value);
        return NULL;
    }
    char user[256];
    if (name_len >= sizeof(user)) {
        return NULL;
    }
    memcpy(user, name, name_len);
    user[name_len] = '\0';
    /* ~2, ~+2 and ~-2 are places of the directory stack, the last counted from its end. */
    const char *digits = user + (*user == '+' || *user == '-');
    if (*digits && digits[strspn(digits, "0123456789")] == '\0') {
        const size_t count = gShellRuntime.dir_stack_count;
        const unsigned long place = strtoul(digits, NULL, 10);
        if (place >= count) {
            char *here = place == 0 ? shellLookupParameterValue("PWD", 3) : NULL;
            return here;
        }
        return strdup(gShellRuntime.dir_stack[*user == '-' ? count - 1 - place : place]);
    }
    struct passwd *pw = getpwnam(user);
    return (pw && pw->pw_dir) ? strdup(pw->pw_dir) : NULL;
}

/* foo{a,b} and {1..3}: before anything else happens to a word, on its raw text with
 * its quote markers. The pieces it makes no longer line up with recorded substitutions,
 * so they go through the expander's inline parse. */

/* Skips what brace expansion must not look into. Returns the next offset to consider. */
static size_t shellBraceSkip(const char *s, size_t len, size_t i, bool *in_single, bool *in_double) {
    char c = s[i];
    if (c == SHELL_QUOTE_MARK_BYTE && i + 1 < len) {
        return i + 2;
    }
    if (c == SHELL_QUOTE_MARK_SINGLE && !*in_double) {
        *in_single = !*in_single;
        return i + 1;
    }
    if (c == SHELL_QUOTE_MARK_DOUBLE && !*in_single) {
        *in_double = !*in_double;
        return i + 1;
    }
    if (*in_single) {
        return i + 1;
    }
    if (c == '$' && i + 1 < len && (s[i + 1] == '{' || s[i + 1] == '(')) {
        size_t stop = shellScanDollar(s, len, i, *in_double);
        return stop == SHELL_SCAN_UNTERMINATED ? len : stop;
    }
    if (c == '`') {
        size_t stop = shellScanBacktick(s, len, i + 1);
        return stop == SHELL_SCAN_UNTERMINATED ? len : stop;
    }
    return i + 1;
}

static bool shellBraceParseInteger(const char *s, size_t len, long long *out, int *out_width) {
    if (len == 0) {
        return false;
    }
    size_t i = 0;
    if (s[0] == '-' || s[0] == '+') {
        i = 1;
    }
    if (i == len) {
        return false;
    }
    int width = 0;
    bool padded = s[i] == '0' && len - i > 1;
    for (size_t j = i; j < len; ++j) {
        if (!isdigit((unsigned char)s[j])) {
            return false;
        }
    }
    if (padded) {
        width = (int)len;
    }
    char buffer[32];
    if (len >= sizeof(buffer)) {
        return false;
    }
    memcpy(buffer, s, len);
    buffer[len] = '\0';
    *out = strtoll(buffer, NULL, 10);
    *out_width = width;
    return true;
}

/* {a..c} and {1..9..2}. Text with a marker or an expansion in it is no sequence. */
static bool shellBraceSequence(const char *s, size_t len, ShellStringArray *out) {
    const char *first_dots = NULL;
    for (size_t i = 0; i + 1 < len; ++i) {
        if (s[i] == '.' && s[i + 1] == '.') {
            first_dots = s + i;
            break;
        }
    }
    if (!first_dots) {
        return false;
    }
    const char *lhs = s;
    size_t lhs_len = (size_t)(first_dots - s);
    const char *rhs = first_dots + 2;
    size_t rhs_len = len - lhs_len - 2;
    long long step = 0;
    for (size_t i = 0; i + 1 < rhs_len; ++i) {
        if (rhs[i] == '.' && rhs[i + 1] == '.') {
            int ignored = 0;
            if (!shellBraceParseInteger(rhs + i + 2, rhs_len - i - 2, &step, &ignored)) {
                return false;
            }
            rhs_len = i;
            break;
        }
    }
    long long from = 0;
    long long to = 0;
    int from_width = 0;
    int to_width = 0;
    bool numeric = shellBraceParseInteger(lhs, lhs_len, &from, &from_width) &&
                   shellBraceParseInteger(rhs, rhs_len, &to, &to_width);
    bool alpha = !numeric && lhs_len == 1 && rhs_len == 1 && isalpha((unsigned char)lhs[0]) &&
                 isalpha((unsigned char)rhs[0]);
    if (!numeric && !alpha) {
        return false;
    }
    if (alpha) {
        from = (unsigned char)lhs[0];
        to = (unsigned char)rhs[0];
    }
    if (step < 0) {
        step = -step;
    }
    if (step == 0) {
        step = 1;
    }
    int width = from_width > to_width ? from_width : to_width;
    /* Bash stops making words at some point too; this keeps a typo from eating memory. */
    if ((to > from ? to - from : from - to) / step > 10000000) {
        return false;
    }
    long long value = from;
    while (from <= to ? value <= to : value >= to) {
        char buffer[64];
        if (alpha) {
            buffer[0] = (char)value;
            buffer[1] = '\0';
        } else if (width > 0) {
            snprintf(buffer, sizeof(buffer), "%0*lld", width, value);
        } else {
            snprintf(buffer, sizeof(buffer), "%lld", value);
        }
        char *copy = strdup(buffer);
        if (!copy || !shellStringArrayAppend(out, copy)) {
            free(copy);
            return false;
        }
        value += from <= to ? step : -step;
    }
    return true;
}

/* The most levels of {a,{b,c}}. Each is searched for its end again when the one around it is taken apart. */
#define SHELL_BRACE_MOST_LEVELS 500

static bool shellBraceExpandInto(const char *text, size_t len, int level, ShellStringArray *out) {
    if (level > SHELL_BRACE_MOST_LEVELS || pscalStackLow()) {
        shellTextTooDeep();
        return false;
    }
    bool in_single = false;
    bool in_double = false;
    size_t i = 0;
    while (i < len) {
        if (text[i] != '{' || in_single || in_double) {
            i = shellBraceSkip(text, len, i, &in_single, &in_double);
            continue;
        }
        /* Find the closer and the commas that belong to this brace. */
        size_t open = i;
        int depth = 1;
        bool inner_single = false;
        bool inner_double = false;
        size_t j = i + 1;
        size_t *commas = NULL;
        size_t comma_count = 0;
        size_t comma_capacity = 0;
        size_t close = len;
        while (j < len) {
            char c = text[j];
            if (!inner_single && !inner_double) {
                if (c == '{') {
                    depth++;
                } else if (c == '}') {
                    if (--depth == 0) {
                        close = j;
                        break;
                    }
                } else if (c == ',' && depth == 1) {
                    if (comma_count == comma_capacity) {
                        comma_capacity = comma_capacity ? comma_capacity * 2 : 8;
                        size_t *grown = (size_t *)realloc(commas, comma_capacity * sizeof(size_t));
                        if (!grown) {
                            free(commas);
                            return false;
                        }
                        commas = grown;
                    }
                    commas[comma_count++] = j;
                }
            }
            j = shellBraceSkip(text, len, j, &inner_single, &inner_double);
        }
        if (close == len) {
            free(commas);
            i = open + 1;
            continue;
        }
        ShellStringArray alternatives = (ShellStringArray){0};
        bool has_alternatives = false;
        if (comma_count > 0) {
            has_alternatives = true;
            size_t start = open + 1;
            for (size_t k = 0; k <= comma_count; ++k) {
                size_t stop = k < comma_count ? commas[k] : close;
                if (!shellBraceExpandInto(text + start, stop - start, level + 1, &alternatives)) {
                    free(commas);
                    shellStringArrayFree(&alternatives);
                    return false;
                }
                start = stop + 1;
            }
        } else {
            has_alternatives = shellBraceSequence(text + open + 1, close - open - 1, &alternatives);
        }
        free(commas);
        if (!has_alternatives) {
            shellStringArrayFree(&alternatives);
            i = open + 1;
            continue;
        }
        ShellStringArray tails = (ShellStringArray){0};
        if (!shellBraceExpandInto(text + close + 1, len - close - 1, level, &tails)) {
            shellStringArrayFree(&alternatives);
            shellStringArrayFree(&tails);
            return false;
        }
        for (size_t a = 0; a < alternatives.count; ++a) {
            for (size_t t = 0; t < tails.count; ++t) {
                size_t alt_len = strlen(alternatives.items[a]);
                size_t tail_len = strlen(tails.items[t]);
                char *word = (char *)malloc(open + alt_len + tail_len + 1);
                if (!word) {
                    shellStringArrayFree(&alternatives);
                    shellStringArrayFree(&tails);
                    return false;
                }
                memcpy(word, text, open);
                memcpy(word + open, alternatives.items[a], alt_len);
                memcpy(word + open + alt_len, tails.items[t], tail_len);
                word[open + alt_len + tail_len] = '\0';
                if (!shellStringArrayAppend(out, word)) {
                    free(word);
                    shellStringArrayFree(&alternatives);
                    shellStringArrayFree(&tails);
                    return false;
                }
            }
        }
        shellStringArrayFree(&alternatives);
        shellStringArrayFree(&tails);
        return true;
    }
    char *whole = (char *)malloc(len + 1);
    if (!whole) {
        return false;
    }
    memcpy(whole, text, len);
    whole[len] = '\0';
    if (!shellStringArrayAppend(out, whole)) {
        free(whole);
        return false;
    }
    return true;
}

/* NULL when the word has nothing to expand: the usual case, and it keeps its metadata. */
static bool shellBraceExpandWord(const char *text, ShellStringArray *out) {
    if (gShellRuntime.braceexpand_disabled || !strchr(text, '{') || !strchr(text, '}')) {
        return false;
    }
    if (!shellBraceExpandInto(text, strlen(text), 1, out)) {
        return false;
    }
    if (out->count == 1 && strcmp(out->items[0], text) == 0) {
        shellStringArrayFree(out);
        *out = (ShellStringArray){0};
        return false;
    }
    return true;
}
