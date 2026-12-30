/* When this shell began. */
static time_t shellStartTime(void) {
    if (gShellRuntime.started_at == 0) {
        gShellRuntime.started_at = time(NULL);
    }
    return gShellRuntime.started_at;
}

/* What hash -p or BASH_CMDS says that a command is. */
static const char *shellHashGivenPath(const char *name) {
    for (size_t i = 0; i < gShellRuntime.hash_count; ++i) {
        const ShellHashEntry *entry = &gShellRuntime.hash_entries[i];
        if (entry->given && entry->name && strcmp(entry->name, name) == 0) {
            return entry->path;
        }
    }
    return NULL;
}

/* What a prompt says: PS0, PS1, PS2, PS4 and ${x@P}. */

#if defined(PSCAL_TARGET_IOS)
/* The app's etc folder, wherever this session has it. */
static const char *shellEtcFilePath(const char *leaf, char *buf, size_t buf_len) {
    const char *direct = getenv("PSCALI_ETC_ROOT");
    if (direct && direct[0] == '/' && snprintf(buf, buf_len, "%s/%s", direct, leaf) < (int)buf_len &&
        access(buf, R_OK) == 0) {
        return buf;
    }
    const char *roots[] = {getenv("PSCALI_CONTAINER_ROOT"), getenv("HOME")};
    const char *folders[] = {"Documents/etc", "etc"};
    for (size_t i = 0; i < 4; ++i) {
        const char *base = roots[i / 2];
        if (base && base[0] == '/' && snprintf(buf, buf_len, "%s/%s/%s", base, folders[i % 2], leaf) < (int)buf_len &&
            access(buf, R_OK) == 0) {
            return buf;
        }
    }
    return NULL;
}

static bool shellPasswdFileName(uid_t uid, char *out, size_t out_len) {
    char path[PATH_MAX];
    const char *passwd_path = shellEtcFilePath("passwd", path, sizeof(path));
    FILE *fp = passwd_path ? fopen(passwd_path, "r") : NULL;
    if (!fp) {
        return false;
    }
    bool found = false;
    char *line = NULL;
    size_t cap = 0;
    while (!found && getline(&line, &cap, fp) != -1) {
        char *password = line[0] == '#' ? NULL : strchr(line, ':');
        char *id = password ? strchr(password + 1, ':') : NULL;
        if (id && (uid_t)strtoul(id + 1, NULL, 10) == uid && isdigit((unsigned char)id[1])) {
            *password = '\0';
            found = *line && snprintf(out, out_len, "%s", line) < (int)out_len;
        }
    }
    free(line);
    fclose(fp);
    return found;
}
#endif

/* Whom the password file has under that number. */
bool shellRuntimeUserName(uid_t uid, char *out, size_t out_len) {
#if defined(PSCAL_TARGET_IOS)
    if (shellPasswdFileName(uid, out, out_len) || (vprocLookupPasswdName(uid, out, out_len) == 0 && out[0])) {
        return true;
    }
#endif
    struct passwd *pw = getpwuid(uid);
    return pw && pw->pw_name && *pw->pw_name && snprintf(out, out_len, "%s", pw->pw_name) < (int)out_len;
}

/* As strftime writes it, in the zone that $TZ names now, exported or not. NULL if there is none such. */
static char *shellTimeText(const char *format, time_t seconds) {
    struct tm when;
    tzset();
    if (!localtime_r(&seconds, &when)) {
        return NULL;
    }
    char *text = NULL;
    for (size_t room = 256; room <= 65536; room *= 4) {
        char *grown = (char *)realloc(text, room);
        if (!grown) {
            break;
        }
        text = grown;
        *text = '\0';
        if (strftime(text, room, format, &when) > 0) {
            break;
        }
    }
    return text;
}

static void shellPromptAddTime(ShellText *out, const char *format) {
    char *text = shellTimeText(format, time(NULL));
    shellTextAdd(out, text);
    free(text);
}

/* \w, with ~ for the home folder and no more than PROMPT_DIRTRIM names, and \W, the last of them. */
static void shellPromptAddFolder(ShellText *out, bool last_only) {
    bool is_set = false;
    char *folder = shellLookupParameterValueInternal("PWD", 3, &is_set);
    char cwd[PATH_MAX];
    if ((!folder || !*folder) && SHELL_GETCWD(cwd, sizeof(cwd))) {
        free(folder);
        folder = strdup(cwd);
    }
    char *home = shellLookupParameterValueInternal("HOME", 4, &is_set);
    size_t home_len = home ? strlen(home) : 0;
    while (home_len > 1 && home[home_len - 1] == '/') {
        home_len--;
    }
    const char *rest = folder ? folder : "";
    const char *slash = strrchr(rest, '/');
    const bool at_home = home_len > 1 && strncmp(rest, home, home_len) == 0;
    if (at_home && (!rest[home_len] || (rest[home_len] == '/' && !last_only))) {
        shellTextAdd(out, "~");
        rest += home_len;
    } else if (last_only && slash && slash[1]) {
        rest = slash + 1;
    }
    char *trim = last_only ? NULL : shellLookupParameterValueInternal("PROMPT_DIRTRIM", 14, &is_set);
    const long most = trim ? strtol(trim, NULL, 10) : 0;
    if (most > 0) {
        const char *cut = rest + strlen(rest);
        long names = 0;
        while (cut > rest && names < most) {
            cut--;
            names += *cut == '/' ? 1 : 0;
        }
        if (cut > rest) {
            shellTextAdd(out, *out->text == '~' && rest != folder ? "/..." : "...");
            rest = cut;
        }
    }
    shellTextAdd(out, rest);
    free(trim);
    free(home);
    free(folder);
}

static void shellPromptAddNumber(ShellText *out, unsigned long long number) {
    char text[32];
    snprintf(text, sizeof(text), "%llu", number);
    shellTextAdd(out, text);
}

/* One escape, `text` behind its backslash. Says how much of it was used, 0 if it is none. What it stands for is found
 * and not written, so nothing in it is expanded any more: a folder may be called $(x). */
static size_t shellPromptEscape(const char *text, ShellText *out) {
    char name[256];
    switch (text[0]) {
        case '[':
        case ']':
            return 1;
        case 'a': shellTextAdd(out, "\a"); return 1;
        case 'e':
        case 'E': shellTextAdd(out, "\033"); return 1;
        case 'n': shellTextAdd(out, "\n"); return 1;
        case 'r': shellTextAdd(out, "\r"); return 1;
        case 't': shellPromptAddTime(out, "%H:%M:%S"); return 1;
        case 'T': shellPromptAddTime(out, "%I:%M:%S"); return 1;
        case '@': shellPromptAddTime(out, "%I:%M %p"); return 1;
        case 'A': shellPromptAddTime(out, "%H:%M"); return 1;
        case 'd': shellPromptAddTime(out, "%a %b %d"); return 1;
        case 'D': {
            const char *end = text[1] == '{' ? strchr(text, '}') : NULL;
            if (!end) {
                shellPromptAddTime(out, "%m/%d/%y"); /* exsh's own: bash wants the braces */
                return 1;
            }
            char *format = strndup(text + 2, (size_t)(end - text) - 2);
            shellPromptAddTime(out, format && *format ? format : "%X");
            free(format);
            return (size_t)(end - text) + 1;
        }
        case 'w': shellPromptAddFolder(out, false); return 1;
        case 'W': shellPromptAddFolder(out, true); return 1;
        case 'u': {
            const char *user = shellRuntimeUserName(getuid(), name, sizeof(name)) ? name : getenv("USER");
            shellTextAdd(out, user ? user : "");
            return 1;
        }
        case 'h':
        case 'H':
            if (gethostname(name, sizeof(name)) == 0) {
                name[sizeof(name) - 1] = '\0';
                if (text[0] == 'h') {
                    name[strcspn(name, ".")] = '\0';
                }
                shellTextAdd(out, name);
            }
            return 1;
        case 's': shellTextAdd(out, "exsh"); return 1;
        case 'v': shellTextAdd(out, "5.2"); return 1; /* as BASH_VERSION has it */
        case 'V': shellTextAdd(out, "5.2.0"); return 1;
        case 'j': shellPromptAddNumber(out, gShellJobCount); return 1;
        case 'l': {
            const char *terminal = isatty(STDIN_FILENO) ? ttyname(STDIN_FILENO) : NULL;
            const char *slash = terminal ? strrchr(terminal, '/') : NULL;
            shellTextAdd(out, slash ? slash + 1 : terminal ? terminal : "tty");
            return 1;
        }
        case '!':
            shellPromptAddNumber(out, gShellHistory.dropped + gShellHistory.count + !gShellRuntime.prompt_line_runs);
            return 1;
        case '#': shellPromptAddNumber(out, gShellRuntime.prompt_commands + !gShellRuntime.prompt_line_runs); return 1;
        case '$': shellTextAdd(out, geteuid() == 0 ? "#" : "$"); return 1;
        default: break;
    }
    size_t digits = 0;
    int value = 0;
    if (text[0] >= '0' && text[0] <= '7') {
        for (; digits < 3 && text[digits] >= '0' && text[digits] <= '7'; ++digits) {
            value = value * 8 + (text[digits] - '0');
        }
    } else if ((text[0] == 'x' || text[0] == 'X') && isxdigit((unsigned char)text[1])) {
        const char hex[3] = {text[1], isxdigit((unsigned char)text[2]) ? text[2] : '\0', '\0'};
        value = (int)strtol(hex, NULL, 16); /* exsh's own */
        digits = 1 + strlen(hex);
    }
    const char byte = (char)value;
    shellTextAddSlice(out, &byte, byte ? 1 : 0);
    return digits;
}

char *shellRuntimeExpandPrompt(const char *text) {
    const bool expands = shellShoptOptionEnabled("promptvars");
    ShellText out = {0};
    shellTextAdd(&out, "");
    for (const char *cursor = text ? text : ""; *cursor;) {
        ShellText found = {0};
        if (cursor[0] != '\\' || !cursor[1]) {
            /* A backslash at the end is itself. */
            shellTextAdd(&out, cursor[0] == '\\' && expands ? "\\" : "");
            shellTextAddSlice(&out, cursor, 1);
            cursor++;
            continue;
        }
        if (cursor[1] == '\\') {
            shellTextAdd(&out, "\\"); /* and it guards what follows: \\$HOME is $HOME */
            cursor += 2;
            continue;
        }
        shellTextAdd(&found, "");
        const size_t used = shellPromptEscape(cursor + 1, &found);
        if (used == 0) {
            shellTextAddSlice(&out, cursor, 2);
            cursor += 2;
        } else {
            for (const char *c = found.text; c && *c; ++c) {
                if (expands && strchr("$`\\\"", *c)) {
                    shellTextAdd(&out, "\\");
                }
                shellTextAddSlice(&out, c, 1);
            }
            cursor += 1 + used;
        }
        free(found.text);
    }
    if (!expands || !out.text || !strpbrk(out.text, "$`\\")) {
        return out.text;
    }
    /* What runs in it isn't shown, and leaves $? as it was. */
    const int status = gShellRuntime.last_status;
    const bool traced = gShellRuntime.xtrace_enabled;
    const ShellWordContext outer = gShellWordContext;
    gShellWordContext.nounset_suppressed = true;
    gShellRuntime.xtrace_enabled = false;
    char *expanded = shellParamExpandWord(out.text, strlen(out.text), true, NULL, NULL);
    gShellRuntime.xtrace_enabled = traced;
    gShellWordContext = outer;
    gShellRuntime.last_status = status;
    if (expanded) {
        free(out.text);
        return expanded;
    }
    return out.text;
}
