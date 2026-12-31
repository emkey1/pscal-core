/* What the shell's own variables hold (shell_own_variables.inc), and where an assignment to one goes. */

/* SHELLOPTS or BASHOPTS: the names of what is on. */
static char *shellOptionNamesOn(bool of_set) {
    ShellText out = {0};
    shellTextAdd(&out, "");
    ShellSetOption table[32];
    const size_t count = of_set ? shellSetOptionTable(table) : gShellOptionCount;
    for (size_t i = 0; i < count; ++i) {
        if (of_set ? shellSetOptionEntryIsOn(table, i) : gShellOptions[i].enabled) {
            shellTextAdd(&out, out.length > 0 ? ":" : "");
            shellTextAdd(&out, of_set ? table[i].name : gShellOptions[i].name);
        }
    }
    return out.text;
}

static unsigned int shellSystemRandom(void) {
    unsigned int value = 0;
#if defined(__APPLE__)
    value = arc4random();
#else
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || read(fd, &value, sizeof(value)) != (ssize_t)sizeof(value)) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        value = (unsigned int)now.tv_nsec * 2654435761u ^ (unsigned int)getpid();
    }
    if (fd >= 0) {
        close(fd);
    }
#endif
    return value;
}

static char *shellCurrentCommandText(void) {
    if (gShellCommandArgs && gShellRuntime.traps_running == 0) {
        return shellCommandTextOf(gShellCommandArgs, gShellCommandArgCount);
    }
    return strdup(gShellCommandText ? gShellCommandText : "");
}

/* The value of one that is no array. NULL if it is kept elsewhere. */
static char *shellOwnVariableValue(int own) {
    char text[48];
    long long number = 0;
    switch (own) {
        case SHELL_OWN_BASHOPTS: return shellOptionNamesOn(false);
        case SHELL_OWN_SHELLOPTS: return shellOptionNamesOn(true);
        case SHELL_OWN_ARGV0: return strdup(gShellArg0 ? gShellArg0 : "exsh");
        case SHELL_OWN_COMMAND: return shellCurrentCommandText();
        case SHELL_OWN_EPOCHREALTIME: {
            struct timeval now;
            gettimeofday(&now, NULL);
            snprintf(text, sizeof(text), "%lld.%06ld", (long long)now.tv_sec, (long)now.tv_usec);
            return strdup(text);
        }
        case SHELL_OWN_BASHPID:
#if defined(PSCAL_TARGET_IOS)
            number = shellRuntimeOwnPid();
#else
            number = getpid();
#endif
            break;
        case SHELL_OWN_SUBSHELL: number = gShellRuntime.subshell_level; break;
        case SHELL_OWN_EPOCHSECONDS: number = time(NULL); break;
        case SHELL_OWN_EUID: number = geteuid(); break;
        case SHELL_OWN_UID: number = getuid(); break;
        case SHELL_OWN_PPID: number = getppid(); break;
        case SHELL_OWN_HISTCMD: number = (long long)(gShellHistory.dropped + gShellHistory.count); break;
        case SHELL_OWN_LINENO: number = gShellCurrentCommandLine; break;
        case SHELL_OWN_RANDOM: number = shellRandomNextValue(); break;
        case SHELL_OWN_SRANDOM: number = shellSystemRandom(); break;
        case SHELL_OWN_SECONDS:
            if (gShellSecondsBase == 0) {
                gShellSecondsBase = shellStartTime();
            }
            number = time(NULL) - gShellSecondsBase;
            break;
        default: return NULL;
    }
    snprintf(text, sizeof(text), "%lld", number);
    return strdup(text);
}

/* ---- the arrays ---- */

typedef enum { SHELL_CALL_ARRAY_FUNCTION, SHELL_CALL_ARRAY_SOURCE, SHELL_CALL_ARRAY_LINE } ShellCallArray;

/* Innermost first, and the script itself last. */
static void shellRefreshCallArray(const char *name, ShellCallArray which) {
    size_t frames = gShellCallStackCount;
    size_t count = frames + (gShellScriptName ? 1 : 0);
    if (count == 0) {
        shellArrayRegistryRemove(name);
        return;
    }
    char **items = (char **)calloc(count, sizeof(char *));
    if (!items) {
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        const ShellCallFrame *frame = i < frames ? &gShellCallStack[frames - 1 - i] : NULL;
        if (which == SHELL_CALL_ARRAY_FUNCTION) {
            items[i] = strdup(frame ? frame->function : "main");
        } else if (which == SHELL_CALL_ARRAY_SOURCE) {
            items[i] = strdup(frame ? frame->source : gShellScriptName);
        } else {
            char line[16];
            snprintf(line, sizeof(line), "%d", frame ? frame->line : 0);
            items[i] = strdup(line);
        }
    }
    shellArrayRegistryStore(name, items, NULL, count, SHELL_ARRAY_KIND_INDEXED);
    shellFreeArrayValues(items, count);
}

/* BASH_ARGV and BASH_ARGC: each call's arguments, the innermost first and each from its last. A call keeps them only
 * after shopt -s extdebug, and the script's own are there always. */
static void shellRefreshCallArguments(const char *name, bool of_counts) {
    char **items = NULL;
    size_t count = 0;
    size_t capacity = 0;
    for (size_t i = gShellCallStackCount + 1; i-- > 0;) {
        const ShellCallFrame *frame = i > 0 ? &gShellCallStack[i - 1] : NULL;
        if (frame && !frame->arguments_kept) {
            continue;
        }
        char *const *arguments = frame                    ? frame->arguments
                                 : shellRuntimeFunctionLevel() ? gShellOutermostArguments
                                                               : gParamValues;
        const size_t given = frame                         ? frame->argument_count
                             : shellRuntimeFunctionLevel() ? gShellOutermostArgumentCount
                                                           : (size_t)(gParamCount > 0 ? gParamCount : 0);
        if (of_counts) {
            char text[24];
            snprintf(text, sizeof(text), "%zu", given);
            shellAppendArrayValue(&items, &count, &capacity, strdup(text));
        }
        for (size_t j = given; !of_counts && j-- > 0;) {
            shellAppendArrayValue(&items, &count, &capacity, strdup(arguments && arguments[j] ? arguments[j] : ""));
        }
    }
    shellArrayRegistryStore(name, items, NULL, count, SHELL_ARRAY_KIND_INDEXED);
    shellFreeArrayValues(items, count);
}

static void shellRefreshGroups(void) {
    gid_t groups[256];
    const int found = getgroups((int)(sizeof(groups) / sizeof(groups[0])), groups);
    char **items = NULL;
    size_t count = 0;
    size_t capacity = 0;
    char text[24];
    snprintf(text, sizeof(text), "%lu", (unsigned long)getgid());
    shellAppendArrayValue(&items, &count, &capacity, strdup(text));
    for (int i = 0; i < found; ++i) {
        if (groups[i] != getgid()) {
            snprintf(text, sizeof(text), "%lu", (unsigned long)groups[i]);
            shellAppendArrayValue(&items, &count, &capacity, strdup(text));
        }
    }
    shellArrayRegistryStore("GROUPS", items, NULL, count, SHELL_ARRAY_KIND_INDEXED);
    shellFreeArrayValues(items, count);
}

/* BASH_ALIASES and BASH_CMDS. */
static void shellRefreshNamedArray(const char *name, bool of_aliases) {
    char **keys = NULL;
    char **items = NULL;
    size_t key_count = 0;
    size_t key_capacity = 0;
    size_t count = 0;
    size_t capacity = 0;
    const size_t entries = of_aliases ? gShellAliasCount : gShellRuntime.hash_count;
    for (size_t i = 0; i < entries; ++i) {
        const char *key = of_aliases ? gShellAliases[i].name : gShellRuntime.hash_entries[i].name;
        const char *item = of_aliases ? gShellAliases[i].value : gShellRuntime.hash_entries[i].path;
        shellAppendArrayValue(&keys, &key_count, &key_capacity, strdup(key ? key : ""));
        shellAppendArrayValue(&items, &count, &capacity, strdup(item ? item : ""));
    }
    shellArrayRegistryStore(name, items, keys, count, SHELL_ARRAY_KIND_ASSOCIATIVE);
    shellFreeArrayValues(items, count);
    shellFreeArrayValues(keys, key_count);
}

static void shellRefreshVersion(const char *name, const char *major, const char *minor, const char *patch,
                                const char *build, const char *status) {
    struct utsname info;
    const bool known = uname(&info) == 0;
    char *items[6] = {(char *)major, (char *)minor, (char *)patch, (char *)build, (char *)status,
                      known ? info.machine : "unknown"};
    shellArrayRegistryStore(name, items, NULL, 6, SHELL_ARRAY_KIND_INDEXED);
}

static void shellRefreshExshVersion(void) {
    /* As BASH_VERSINFO is laid out: major, minor, patch, build, release status, machine. */
    char parts[3][16] = {"0", "0", "0"};
    const char *cursor = EXSH_RELEASE_VERSION;
    for (int part = 0; part < 3 && *cursor; ++part) {
        size_t n = 0;
        while (cursor[n] && cursor[n] != '.' && n + 1 < sizeof(parts[part])) {
            n++;
        }
        memcpy(parts[part], cursor, n);
        parts[part][n] = '\0';
        cursor += n;
        if (*cursor == '.') {
            cursor++;
        }
    }
    shellRefreshVersion("EXSH_VERSINFO", parts[0], parts[1], parts[2], "0", "release");
}

/* Bash's arrays that the runtime keeps elsewhere: copy them in when they are read. */
static void shellRefreshSpecialArray(const char *name, size_t len) {
    const int own = shellOwnVariableFind(name, len);
    if (own < 0 || !(kShellOwnVariables[own].ways & SHELL_OWN_IS_ARRAY)) {
        return;
    }
    switch (own) {
        case SHELL_OWN_VERSINFO: shellRefreshVersion("BASH_VERSINFO", "5", "2", "0", "1", "exsh"); break;
        case SHELL_OWN_EXSH_VERSINFO: shellRefreshExshVersion(); break;
        case SHELL_OWN_SOURCE: shellRefreshCallArray("BASH_SOURCE", SHELL_CALL_ARRAY_SOURCE); break;
        case SHELL_OWN_LINES: shellRefreshCallArray("BASH_LINENO", SHELL_CALL_ARRAY_LINE); break;
        case SHELL_OWN_ARGC: shellRefreshCallArguments("BASH_ARGC", true); break;
        case SHELL_OWN_ARGV: shellRefreshCallArguments("BASH_ARGV", false); break;
        case SHELL_OWN_ALIASES: shellRefreshNamedArray("BASH_ALIASES", true); break;
        case SHELL_OWN_CMDS: shellRefreshNamedArray("BASH_CMDS", false); break;
        case SHELL_OWN_GROUPS: shellRefreshGroups(); break;
        case SHELL_OWN_DIRSTACK:
            if (shellDirectoryStackEnsureInitialised(gShellCurrentVm, "dirs")) {
                shellArrayRegistryStore("DIRSTACK", gShellRuntime.dir_stack, NULL, gShellRuntime.dir_stack_count,
                                        SHELL_ARRAY_KIND_INDEXED);
            }
            break;
        case SHELL_OWN_PIPESTATUS: {
            char **items = (char **)calloc(gShellPipeStatusCount ? gShellPipeStatusCount : 1, sizeof(char *));
            for (size_t i = 0; items && i < gShellPipeStatusCount; ++i) {
                char buffer[16];
                snprintf(buffer, sizeof(buffer), "%d", gShellPipeStatus[i]);
                items[i] = strdup(buffer);
            }
            if (items) {
                shellArrayRegistryStore("PIPESTATUS", items, NULL, gShellPipeStatusCount, SHELL_ARRAY_KIND_INDEXED);
                shellFreeArrayValues(items, gShellPipeStatusCount);
            }
            break;
        }
        case SHELL_OWN_FUNCNAME: {
            /* A sourced file is listed here, but alone it does not make the list appear. */
            bool in_function = false;
            for (size_t i = 0; i < gShellCallStackCount; ++i) {
                in_function = in_function || gShellCallStack[i].is_function;
            }
            if (in_function) {
                shellRefreshCallArray("FUNCNAME", SHELL_CALL_ARRAY_FUNCTION);
            } else {
                shellArrayRegistryRemove("FUNCNAME");
            }
            break;
        }
        default: break;
    }
}

/* ---- assignment ---- */

/* An element of an own array. True if it went where it belongs, or nowhere, as it should. */
static bool shellOwnVariableSetElement(const char *name, const char *key, const char *value) {
    const int own = shellOwnVariableFind(name, strlen(name));
    if (own < 0) {
        return false;
    }
    if (own == SHELL_OWN_ALIASES) {
        (void)shellSetAlias(key, value);
        return true;
    }
    if (own == SHELL_OWN_CMDS) {
        (void)shellHashSetPath(key, value);
        return true;
    }
    if (own == SHELL_OWN_DIRSTACK) {
        const size_t at = (size_t)strtoull(key, NULL, 10);
        if (at > 0 && at < gShellRuntime.dir_stack_count) {
            char *copy = strdup(value);
            free(gShellRuntime.dir_stack[at]);
            gShellRuntime.dir_stack[at] = copy;
        }
        return true;
    }
    return (kShellOwnVariables[own].ways & SHELL_OWN_KEEPS_VALUE) != 0;
}

/* a=(...) for one of them: each element in turn. */
static bool shellOwnVariableSetList(const char *name, const char *literal) {
    const int own = shellOwnVariableFind(name, strlen(name));
    if (own < 0 || !(kShellOwnVariables[own].ways & SHELL_OWN_IS_ARRAY)) {
        return false;
    }
    if (own != SHELL_OWN_ALIASES && own != SHELL_OWN_CMDS && own != SHELL_OWN_DIRSTACK) {
        return (kShellOwnVariables[own].ways & SHELL_OWN_KEEPS_VALUE) != 0;
    }
    ShellArrayVariable list;
    memset(&list, 0, sizeof(list));
    if (shellParseArrayLiteral(literal, &list.values, &list.keys, &list.count, &list.kind)) {
        for (size_t i = 0; i < list.count; ++i) {
            char number[24];
            snprintf(number, sizeof(number), "%zu", i);
            (void)shellOwnVariableSetElement(name, list.keys && list.keys[i] ? list.keys[i] : number,
                                             list.values[i] ? list.values[i] : "");
        }
        shellFreeArrayValues(list.values, list.count);
        if (list.keys) {
            shellFreeArrayValues(list.keys, list.count);
        }
    }
    return true;
}

/* BASH_COMPAT=4.4 or 44: the shopt of that name goes on and the others off. */
static void shellNoteCompatLevel(const char *value) {
    int level = 0;
    if (isdigit((unsigned char)value[0]) && value[1] == '.' && isdigit((unsigned char)value[2]) && !value[3]) {
        level = (value[0] - '0') * 10 + (value[2] - '0');
    } else if (isdigit((unsigned char)value[0]) && isdigit((unsigned char)value[1]) && !value[2]) {
        level = atoi(value);
    }
    const bool known = level >= 31 && level <= 52 && !(level > 32 && level < 40) && !(level > 44 && level < 50);
    if (*value && !known) {
        shellReportRecoverableError(gShellCurrentVm, true, "BASH_COMPAT: %s: compatibility value out of range", value);
    }
    for (size_t i = 0; i < gShellOptionCount; ++i) {
        if (strncmp(gShellOptions[i].name, "compat", 6) == 0) {
            gShellOptions[i].enabled = known && atoi(gShellOptions[i].name + 6) == level;
        }
    }
}

/* While some names are ignored, hidden ones count as well. NULL: the variable is gone. */
static void shellNoteGlobIgnore(const char *value) {
    ShellOptionEntry *hidden_too = shellShoptFindOption("dotglob");
    if (hidden_too && (!value || *value)) {
        hidden_too->enabled = value != NULL;
    }
}

/* True if that was all there is to do. */
static bool shellHandleSpecialAssignment(const char *name, const char *value) {
    if (!name) {
        return false;
    }
    if (strcmp(name, "BASH_COMPAT") == 0) {
        shellNoteCompatLevel(value ? value : "");
        return false;
    }
    if (strcmp(name, "BASH_XTRACEFD") == 0) {
        shellNoteTraceFile(value);
        return false;
    }
    if (strcmp(name, "GLOBIGNORE") == 0) {
        shellNoteGlobIgnore(value);
        return false;
    }
    const int own = shellOwnVariableFind(name, strlen(name));
    if (own < 0 || shellReadonlyContains(name)) {
        return false;
    }
    if (kShellOwnVariables[own].ways & SHELL_OWN_IS_ARRAY) {
        return shellOwnVariableSetElement(name, "0", value ? value : "");
    }
    switch (own) {
        case SHELL_OWN_RANDOM: shellRandomAssignFromText(value); return true;
        case SHELL_OWN_SECONDS: gShellSecondsBase = time(NULL) - (value ? strtol(value, NULL, 10) : 0); return true;
        case SHELL_OWN_ARGV0: shellRuntimeSetArg0(value ? value : ""); return true;
        case SHELL_OWN_SUBSHELL: {
            char *end = NULL;
            const long level = value ? strtol(value, &end, 10) : 0;
            gShellRuntime.subshell_level = value && end != value && !*end ? (int)level : 0;
            return true;
        }
        default: return (kShellOwnVariables[own].ways & SHELL_OWN_KEEPS_VALUE) != 0;
    }
}

/* What a command gets of them in its environment, as they are now, after `export RANDOM` or `export SHELLOPTS`. */
static void shellOwnVariablesExported(char *values[SHELL_OWN_COUNT]) {
    for (int own = 0; own < SHELL_OWN_COUNT; ++own) {
        values[own] = NULL;
        const char *name = kShellOwnVariables[own].name;
        if (!(kShellOwnVariables[own].ways & (SHELL_OWN_IS_ARRAY | SHELL_OWN_PLAIN)) &&
            shellOwnVariableFind(name, strlen(name)) == own && shellGlobalIsExported(name)) {
            values[own] = shellOwnVariableValue(own);
        }
    }
}

static void shellOwnVariablesToEnvironment(char *values[SHELL_OWN_COUNT]) {
    for (int own = 0; own < SHELL_OWN_COUNT; ++own) {
        if (values[own]) {
            pscalEnvSet(kShellOwnVariables[own].name, values[own]);
            free(values[own]);
        }
    }
}

static void shellTakeOptionNames(const char *names, bool of_set) {
    char *copy = names ? strdup(names) : NULL;
    char *save = NULL;
    for (char *name = copy ? strtok_r(copy, ":", &save) : NULL; name; name = strtok_r(NULL, ":", &save)) {
        ShellOptionEntry *entry = of_set ? NULL : shellShoptFindOption(name);
        if (entry) {
            entry->enabled = true;
        } else if (of_set) {
            (void)shellSetOptionByName(name, true);
        }
    }
    free(copy);
}

/* SHLVL counts the shells inside each other. */
static void shellChangeLevel(int by) {
    const char *text = getenv("SHLVL");
    char *end = NULL;
    long level = text ? strtol(text, &end, 10) : 0;
    level = text && end != text && !*end ? level + by : by;
    if (level < 0) {
        level = 0;
    } else if (level >= 1000) {
        shellReportRecoverableError(gShellCurrentVm, true, "warning: shell level (%ld) too high, resetting to 1", level);
        level = 1;
    }
    char number[24];
    snprintf(number, sizeof(number), "%ld", level);
    pscalEnvSet("SHLVL", number);
}

void shellRuntimeTakeEnvironment(const char *invoked_as) {
    gShellSecondsBase = shellStartTime();
    /* The program that this one is, until a command has been run. No program gets the caller's. */
    const char *program = getenv("_");
    shellNoteLastWord(program ? program : invoked_as);
    pscalEnvUnset("_");
    shellChangeLevel(1);
    shellTakeOptionNames(getenv("SHELLOPTS"), true);
    shellTakeOptionNames(getenv("BASHOPTS"), false);
}

/* The next function the environment brings, BASH_FUNC_name%%=() { …: its name, and in `text` its definition, both the
 * caller's. It is taken out, and comes back when shellRuntimeExportFunction finds that the text has defined it. */
char *shellRuntimeTakeFunction(char **text) {
    char *name = NULL;
    void *walk = NULL;
    for (char **env = pscalEnvironWalkBegin(&walk); !name && env && *env; ++env) {
        const size_t before = strlen("BASH_FUNC_");
        const char *eq = strchr(*env, '=');
        if (eq && strncmp(*env, "BASH_FUNC_", before) == 0 && (size_t)(eq - *env) > before + 2 &&
            strncmp(eq - 2, "%%", 2) == 0 && strncmp(eq + 1, "() {", 4) == 0) {
            name = strndup(*env + before, (size_t)(eq - *env) - before - 2);
            if (name && asprintf(text, "%s %s", name, eq + 1) < 0) {
                free(name);
                name = NULL;
                break;
            }
        }
    }
    pscalEnvironWalkEnd(walk);
    char *variable = name ? shellFunctionEnvironmentName(name) : NULL;
    if (variable) {
        pscalEnvUnset(variable);
        free(variable);
    }
    return name;
}

bool shellRuntimeExportFunction(const char *name) {
    pthread_mutex_lock(&gShellFunctionTableMutex);
    ShellFunctionEntry *entry = shellFindFunctionEntryUnlocked(name);
    if (entry) {
        entry->exported = true;
    }
    pthread_mutex_unlock(&gShellFunctionTableMutex);
    if (entry) {
        shellFunctionPutInEnvironment(name);
    }
    return entry != NULL;
}

void shellRuntimeSetVariable(const char *name, const char *value) {
    (void)shellSetTrackedVariable(name, value, false);
    shellVariableSetExported(name, false);
}

char *shellRuntimeExpandText(const char *text) {
    return shellParamExpandWord(text, strlen(text), true, NULL, NULL);
}

static bool glyphInCodeRanges(uint32_t cp, const GlyphCodeRange *ranges, size_t count) {
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < ranges[mid].lo) {
            hi = mid;
        } else if (cp > ranges[mid].hi) {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    return false;
}

/* The cells a glyph takes and the bytes it is. The terminal decodes UTF-8 whatever this shell's
 * locale says, and the shell runs in the C locale, where mbrtowc hands back each byte and wcwidth
 * calls it unprintable: the terminal gives the prompt's ⚡ two cells, and it used to count as
 * none. A byte that starts no character is one byte and one cell. */
int shellGlyphWidth(const char *s, size_t max_len, size_t *out_bytes) {
    if (out_bytes) {
        *out_bytes = 1;
    }
    if (!s || max_len == 0) {
        return 0;
    }
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80) {
        return (u[0] >= 0x20 && u[0] < 0x7F) ? 1 : 0;
    }
    size_t expected = 0;
    uint32_t cp = 0;
    if (u[0] >= 0xC2 && u[0] <= 0xDF) {
        expected = 2;
        cp = u[0] & 0x1Fu;
    } else if (u[0] >= 0xE0 && u[0] <= 0xEF) {
        expected = 3;
        cp = u[0] & 0x0Fu;
    } else if (u[0] >= 0xF0 && u[0] <= 0xF4) {
        expected = 4;
        cp = u[0] & 0x07u;
    }
    if (expected == 0 || expected > max_len) {
        return 1;
    }
    for (size_t i = 1; i < expected; ++i) {
        if ((u[i] & 0xC0) != 0x80) {
            return 1;
        }
        cp = (cp << 6) | (u[i] & 0x3Fu);
    }
    if (out_bytes) {
        *out_bytes = expected;
    }
    if (cp < 0xA0 ||
        glyphInCodeRanges(cp,
                                kGlyphZeroWidthRanges,
                                sizeof(kGlyphZeroWidthRanges) / sizeof(kGlyphZeroWidthRanges[0]))) {
        return 0;
    }
    return glyphInCodeRanges(cp,
                                   kGlyphWideRanges,
                                   sizeof(kGlyphWideRanges) / sizeof(kGlyphWideRanges[0]))
               ? 2
               : 1;
}
