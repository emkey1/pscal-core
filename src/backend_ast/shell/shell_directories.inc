/* cd, and the stack of directories: dirs, pushd and popd. */

/* Goes there. With -P, or after `set -P`, by the path without its links. */
static bool shellDirectoryStackGo(VM *vm, const char *name, bool physical, const char *path, char **new_cwd, char **old_cwd) {
    gShellCdPhysical = physical;
    const bool changed = shellDirectoryStackChdir(vm, name, path, new_cwd, old_cwd);
    gShellCdPhysical = false;
    return changed;
}

static bool shellIsDirectory(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode) && access(path, X_OK) == 0;
}

static char *shellCdFindInPath(const char *path, bool *say) {
    const char *first_end = path + strcspn(path, "/");
    const size_t first = (size_t)(first_end - path);
    if (!*path || *path == '/' || (first == 1 && path[0] == '.') || (first == 2 && path[0] == '.' && path[1] == '.')) {
        return NULL;
    }
    char *folders = shellLookupParameterValue("CDPATH", strlen("CDPATH"));
    char *found = NULL;
    for (const char *at = folders && *folders ? folders : NULL; at && !found;) {
        const size_t len = strcspn(at, ":");
        ShellText candidate = {0};
        shellTextAddSlice(&candidate, at, len);
        if (len > 0 && at[len - 1] != '/') {
            shellTextAdd(&candidate, "/");
        }
        shellTextAdd(&candidate, path);
        if (candidate.text && shellIsDirectory(candidate.text)) {
            found = candidate.text;
            *say = *say || len > 0;
        } else {
            free(candidate.text);
        }
        at = at[len] ? at + len + 1 : NULL;
    }
    free(folders);
    return found;
}

/* Where a name leads besides here: to a folder in one of CDPATH's, or, with cdable_vars, to the one that a variable
 * names. *say then: the name doesn't tell where it went. NULL when it means what it says. */
static char *shellCdFind(const char *path, bool *say) {
    char *found = shellCdFindInPath(path, say);
    if (!found && shellShoptOptionEnabled("cdable_vars") && shellIsValidEnvName(path) && !shellIsDirectory(path)) {
        char *value = shellLookupParameterValue(path, strlen(path));
        if (value && *value && shellIsDirectory(value)) {
            printf("%s\n", value);
            return value;
        }
        free(value);
    }
    return found;
}

Value vmBuiltinShellCd(VM *vm, int arg_count, Value *args) {
    const char *path = NULL;
    char *found = NULL;
    bool physical = shellSetOptionIsOn("physical");
    ShellOptions options = {.vm = vm, .name = "cd", .letters = "LPe", .arg_count = arg_count, .args = args};
    int letter;
    while ((letter = shellOptionsNext(&options)) > 0) {
        physical = letter == 'e' ? physical : letter == 'P';
    }
    if (letter < 0) {
        return makeVoid();
    }
    const int arg_index = options.index;
    bool print_new_directory = false;
    if (arg_index < arg_count && VALUE_TYPE(args[arg_index]) == TYPE_STRING && AS_STRING(args[arg_index]) &&
        strcmp(AS_STRING(args[arg_index]), "-") == 0) {
        path = shellSafeGetenv("OLDPWD");
        if (!path) {
            shellReportRecoverableError(vm, true, "cd: OLDPWD not set");
            shellUpdateStatus(1);
            return makeVoid();
        }
        print_new_directory = true;
    }

    int remaining = arg_count - arg_index;
    if (print_new_directory) {
        /* cd -: the path is set above. */
    } else if (remaining <= 0) {
        /* $HOME, as bash: `HOME=/x cd` goes to /x. In the app it is the app's name (/home). */
        path = shellSafeGetenv("HOME");
        if (!path) {
            runtimeError(vm, "cd: HOME not set");
            shellUpdateStatus(1);
            return makeVoid();
        }
    } else if (VALUE_TYPE(args[arg_index]) == TYPE_STRING && AS_STRING(args[arg_index])) {
        if (remaining > 1) {
            runtimeError(vm, "cd: too many arguments");
            shellUpdateStatus(1);
            return makeVoid();
        }
        path = AS_STRING(args[arg_index]);
        found = shellCdFind(path, &print_new_directory);
        path = found ? found : path;
    } else {
        runtimeError(vm, "cd: expected directory path");
        shellUpdateStatus(1);
        return makeVoid();
    }
    char *new_cwd = NULL;
    char *old_cwd = NULL;
    const bool went = shellDirectoryStackEnsureInitialised(vm, "cd") &&
                      shellDirectoryStackGo(vm, "cd", physical, path, &new_cwd, &old_cwd);
    free(found);
    if (!went) {
        return makeVoid();
    }
    if (print_new_directory && new_cwd) {
        printf("%s\n", new_cwd);
        fflush(stdout);
    }

    if (!shellDirectoryStackAssignTopOwned(new_cwd)) {
        shellDirectoryStackReportError(vm, "cd", "out of memory");
        shellUpdateStatus(1);
        if (old_cwd) {
            (void)SHELL_CHDIR(old_cwd);
            shellDirectoryStackEnsureInitialised(vm, "cd");
            (void)shellDirectoryStackUpdateEnvironment(NULL, old_cwd);
        }
        free(old_cwd);
        return makeVoid();
    }

    if (!shellDirectoryStackUpdateEnvironment(old_cwd, gShellRuntime.dir_stack[0])) {
        const char *readonly = shellReadonlyGetErrorName();
        if (old_cwd) {
            (void)SHELL_CHDIR(old_cwd);
            if (!shellDirectoryStackAssignTopOwned(old_cwd)) {
                free(old_cwd);
            }
            old_cwd = NULL;
        } else {
            (void)shellDirectoryStackAssignTopOwned(NULL);
        }
        if (errno == EPERM && readonly && *readonly) {
            runtimeError(vm, "cd: %s: readonly variable", readonly);
        } else if (errno != 0) {
            runtimeError(vm, "cd: %s", strerror(errno));
        } else {
            runtimeError(vm, "cd: failed to update environment");
        }
        shellUpdateStatus(1);
        free(old_cwd);
        return makeVoid();
    }
    free(old_cwd);
    shellUpdateStatus(0);
    return makeVoid();
}

/* pushd and popd have moved by now: bash reports a failed write and still succeeds. */
static void shellDirectoryStackReport(VM *vm, const char *name) {
    shellDirectoryStackPrint();
    (void)shellFlushBuiltinOutput(vm, name);
    shellUpdateStatus(0);
}

static void shellDirectoryStackUsage(VM *vm, const char *name, const char *word, const char *what) {
    static const char *const kUsage[][2] = {
        {"dirs", "dirs [-clpv] [+N] [-N]"}, {"pushd", "pushd [-n] [+N | -N | dir]"}, {"popd", "popd [-n] [+N | -N]"}};
    shellReportRecoverableError(vm, true, "%s: %s: %s", name, word, what);
    for (size_t i = 0; i < sizeof(kUsage) / sizeof(kUsage[0]); ++i) {
        if (strcmp(kUsage[i][0], name) == 0) {
            shellReportRecoverableError(vm, false, "%s: usage: %s", name, kUsage[i][1]);
        }
    }
    shellUpdateStatus(2);
}

/* +N counts from the top of the stack, and -N from its other end. False when the word isn't one of these. */
static bool shellDirectoryStackNumber(const char *word, size_t *index) {
    char *end = NULL;
    if ((*word != '+' && *word != '-') || !isdigit((unsigned char)word[1])) {
        return false;
    }
    errno = 0;
    const unsigned long number = strtoul(word + 1, &end, 10);
    if (*end) {
        return false;
    }
    const size_t count = gShellRuntime.dir_stack_count;
    *index = errno || number >= count ? count : *word == '+' ? number : count - 1 - number;
    return true;
}

static bool shellDirectoryStackHas(VM *vm, const char *name, const char *word, size_t index) {
    if (index < gShellRuntime.dir_stack_count) {
        return true;
    }
    if (gShellRuntime.dir_stack_count < 2) {
        shellReportRecoverableError(vm, true, "%s: directory stack empty", name);
    } else {
        shellReportRecoverableError(vm, true, "%s: %s: directory stack index out of range", name, word);
    }
    shellUpdateStatus(1);
    return false;
}

Value vmBuiltinShellDirs(VM *vm, int arg_count, Value *args) {
    bool clears = false;
    bool in_full = false;
    bool lines = false;
    bool numbers = false;
    const char *wanted = NULL;
    size_t index = 0;
    if (!shellDirectoryStackEnsureInitialised(vm, "dirs")) {
        return makeVoid();
    }
    for (int i = 0; i < arg_count; ++i) {
        const char *word = shellWordAt(arg_count, args, i);
        if (strcmp(word, "--") == 0) {
            break;
        }
        if (strcmp(word, "-c") == 0) {
            clears = true;
        } else if (strcmp(word, "-l") == 0) {
            in_full = true;
        } else if (strcmp(word, "-p") == 0) {
            lines = true;
        } else if (strcmp(word, "-v") == 0) {
            lines = numbers = true;
        } else if (shellDirectoryStackNumber(word, &index)) {
            wanted = word + 1;
        } else {
            shellDirectoryStackUsage(vm, "dirs", word, *word == '-' || *word == '+' ? "invalid number" : "invalid option");
            return makeVoid();
        }
    }
    if (clears) {
        while (gShellRuntime.dir_stack_count > 1) {
            free(gShellRuntime.dir_stack[--gShellRuntime.dir_stack_count]);
            gShellRuntime.dir_stack[gShellRuntime.dir_stack_count] = NULL;
        }
        shellUpdateStatus(0);
        return makeVoid();
    }
    if (wanted && !shellDirectoryStackHas(vm, "dirs", wanted, index)) {
        return makeVoid();
    }
    const size_t end = wanted ? index + 1 : gShellRuntime.dir_stack_count;
    for (size_t i = wanted ? index : 0; i < end; ++i) {
        const char *entry = gShellRuntime.dir_stack[i] ? gShellRuntime.dir_stack[i] : "";
        if (numbers) {
            printf("%2zu  ", i);
        }
        if (in_full) {
            fputs(entry, stdout);
        } else {
            shellDirectoryStackWriteEntry(entry);
        }
        putchar(lines || i + 1 == end ? '\n' : ' ');
    }
    shellUpdateStatus(0);
    return makeVoid();
}

/* The word that says which entry, or the folder, behind the options. False after a complaint. */
static bool shellDirectoryStackWord(VM *vm, const char *name, int arg_count, Value *args, bool *stays, const char **word) {
    int i = 0;
    *stays = false;
    *word = NULL;
    for (; i < arg_count; ++i) {
        const char *text = shellWordAt(arg_count, args, i);
        if (strcmp(text, "-n") == 0) {
            *stays = true;
        } else if (strcmp(text, "--") == 0) {
            i++;
            break;
        } else {
            break;
        }
    }
    if (i < arg_count) {
        *word = shellWordAt(arg_count, args, i);
        size_t index = 0;
        const bool folder = strcmp(name, "pushd") == 0;
        const bool number = shellDirectoryStackNumber(*word, &index);
        const bool dash = folder && strcmp(*word, "-") == 0;
        if (!number && !dash && (**word == '-' || **word == '+')) {
            shellDirectoryStackUsage(vm, name, *word, "invalid number");
            return false;
        }
        if (!number && !folder) {
            shellDirectoryStackUsage(vm, name, *word, "invalid argument");
            return false;
        }
        if (folder && !number && i + 1 < arg_count) {
            shellReportRecoverableError(vm, true, "%s: too many arguments", name);
            shellUpdateStatus(1);
            return false;
        }
    }
    return true;
}

/* To the entry that is to be the top one. The top then has the name that it came by. */
static bool shellDirectoryStackMove(VM *vm, const char *name, const char *path, char **new_cwd) {
    char *old_cwd = NULL;
    if (!shellDirectoryStackGo(vm, name, shellSetOptionIsOn("physical"), path, new_cwd, &old_cwd)) {
        return false;
    }
    shellDirectoryStackUpdateEnvironment(old_cwd, *new_cwd);
    free(old_cwd);
    return true;
}

static void shellDirectoryStackSet(size_t index, char *path) {
    free(gShellRuntime.dir_stack[index]);
    gShellRuntime.dir_stack[index] = path;
}

/* The entry `index` comes to the top, and those above it go to the end. */
static void shellDirectoryStackRotate(VM *vm, size_t index, bool stays) {
    const size_t count = gShellRuntime.dir_stack_count;
    char *top = NULL;
    if (stays) {
        top = strdup(gShellRuntime.dir_stack[0]);
    } else if (!shellDirectoryStackMove(vm, "pushd", gShellRuntime.dir_stack[index], &top)) {
        return;
    }
    char **turned = top ? (char **)malloc(count * sizeof(char *)) : NULL;
    if (!turned) {
        free(top);
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        turned[i] = gShellRuntime.dir_stack[(index + i) % count];
    }
    memcpy(gShellRuntime.dir_stack, turned, count * sizeof(char *));
    free(turned);
    shellDirectoryStackSet(0, top);
    if (stays) {
        shellUpdateStatus(0);
    } else {
        shellDirectoryStackReport(vm, "pushd");
    }
}

Value vmBuiltinShellPushd(VM *vm, int arg_count, Value *args) {
    bool stays = false;
    const char *word = NULL;
    size_t index = 0;
    if (!shellDirectoryStackEnsureInitialised(vm, "pushd") ||
        !shellDirectoryStackWord(vm, "pushd", arg_count, args, &stays, &word)) {
        return makeVoid();
    }
    const size_t count = gShellRuntime.dir_stack_count;
    if (!word) {
        if (stays) {
            shellUpdateStatus(0);
            return makeVoid();
        }
        if (count < 2) {
            shellReportRecoverableError(vm, true, "pushd: no other directory");
            shellUpdateStatus(1);
            return makeVoid();
        }
        char *top = NULL;
        if (shellDirectoryStackMove(vm, "pushd", gShellRuntime.dir_stack[1], &top)) {
            char *was_top = gShellRuntime.dir_stack[0];
            gShellRuntime.dir_stack[0] = NULL;
            shellDirectoryStackSet(0, top);
            shellDirectoryStackSet(1, was_top);
            shellDirectoryStackReport(vm, "pushd");
        }
        return makeVoid();
    }
    if (shellDirectoryStackNumber(word, &index)) {
        if (shellDirectoryStackHas(vm, "pushd", word, index)) {
            shellDirectoryStackRotate(vm, index, stays);
        }
        return makeVoid();
    }
    char *entry = NULL;
    char *found = NULL;
    if (stays) {
        entry = strdup(word);
    } else {
        bool say = strcmp(word, "-") == 0;
        const char *path = say ? shellSafeGetenv("OLDPWD") : word;
        if (!path) {
            shellReportRecoverableError(vm, true, "pushd: OLDPWD not set");
            shellUpdateStatus(1);
            return makeVoid();
        }
        found = say ? strdup(path) : shellCdFind(path, &say);
        const bool went = shellDirectoryStackMove(vm, "pushd", found ? found : path, &entry);
        free(found);
        if (!went) {
            return makeVoid();
        }
        if (say) {
            printf("%s\n", entry);
        }
    }
    if (!entry || !shellDirectoryStackEnsureCapacity(count + 1)) {
        free(entry);
        runtimeError(vm, "pushd: out of memory");
        shellUpdateStatus(1);
        return makeVoid();
    }
    const size_t at = stays ? 1 : 0;
    memmove(&gShellRuntime.dir_stack[at + 1], &gShellRuntime.dir_stack[at], (count - at) * sizeof(char *));
    gShellRuntime.dir_stack[at] = entry;
    gShellRuntime.dir_stack_count = count + 1;
    shellDirectoryStackReport(vm, "pushd");
    return makeVoid();
}

Value vmBuiltinShellPopd(VM *vm, int arg_count, Value *args) {
    bool stays = false;
    const char *word = NULL;
    size_t index = 0;
    if (!shellDirectoryStackEnsureInitialised(vm, "popd") ||
        !shellDirectoryStackWord(vm, "popd", arg_count, args, &stays, &word)) {
        return makeVoid();
    }
    if (gShellRuntime.dir_stack_count < 2) {
        index = gShellRuntime.dir_stack_count;
    } else if (word) {
        (void)shellDirectoryStackNumber(word, &index);
    }
    if (!shellDirectoryStackHas(vm, "popd", word, index)) {
        return makeVoid();
    }
    if (index == 0 && stays) {
        index = 1; /* the first one below the folder that this stays in */
    }
    if (index == 0) {
        char *top = NULL;
        if (!shellDirectoryStackMove(vm, "popd", gShellRuntime.dir_stack[1], &top)) {
            return makeVoid();
        }
        shellDirectoryStackSet(1, top);
    }
    free(gShellRuntime.dir_stack[index]);
    const size_t left = --gShellRuntime.dir_stack_count;
    memmove(&gShellRuntime.dir_stack[index], &gShellRuntime.dir_stack[index + 1], (left - index) * sizeof(char *));
    gShellRuntime.dir_stack[left] = NULL;
    shellDirectoryStackReport(vm, "popd");
    return makeVoid();
}
