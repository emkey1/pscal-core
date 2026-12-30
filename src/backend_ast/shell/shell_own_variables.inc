/* The variables that the shell keeps itself. Reading one works its value out, assigning to one does what bash does with
 * it, and once it is unset the name is like any other. A local of that name hides it. */

typedef enum {
    SHELL_OWN_BASHOPTS,
    SHELL_OWN_BASHPID,
    SHELL_OWN_ALIASES,
    SHELL_OWN_ARGC,
    SHELL_OWN_ARGV,
    SHELL_OWN_ARGV0,
    SHELL_OWN_CMDS,
    SHELL_OWN_COMMAND,
    SHELL_OWN_LINES,
    SHELL_OWN_SOURCE,
    SHELL_OWN_SUBSHELL,
    SHELL_OWN_VERSINFO,
    SHELL_OWN_WORDBREAKS,
    SHELL_OWN_DIRSTACK,
    SHELL_OWN_EPOCHREALTIME,
    SHELL_OWN_EPOCHSECONDS,
    SHELL_OWN_EUID,
    SHELL_OWN_EXSH_VERSINFO,
    SHELL_OWN_FUNCNAME,
    SHELL_OWN_GROUPS,
    SHELL_OWN_HISTCMD,
    SHELL_OWN_LINENO,
    SHELL_OWN_OPTIND,
    SHELL_OWN_PIPESTATUS,
    SHELL_OWN_PPID,
    SHELL_OWN_RANDOM,
    SHELL_OWN_SECONDS,
    SHELL_OWN_SHELLOPTS,
    SHELL_OWN_SRANDOM,
    SHELL_OWN_UID,
    SHELL_OWN_COUNT
} ShellOwnVariable;

enum {
    SHELL_OWN_IS_ARRAY = 1,
    SHELL_OWN_KEEPS_VALUE = 2, /* what is assigned to it goes nowhere */
    SHELL_OWN_STAYS = 4,       /* unset is refused */
    SHELL_OWN_NOT_LOCAL = 8,   /* a local of that name gets no value */
    SHELL_OWN_LISTED = 16,     /* `set` shows it from the start, the others once they are asked for by name */
    SHELL_OWN_PLAIN = 32       /* its value is kept as any other's, only its attributes are given */
};

typedef struct {
    const char *name;
    unsigned attributes;
    unsigned ways;
} ShellOwnVariableInfo;

/* In the order of the enum, which is that of the names' first letters. */
static const ShellOwnVariableInfo kShellOwnVariables[SHELL_OWN_COUNT] = {
    {"BASHOPTS", SHELL_VAR_ATTR_READONLY, SHELL_OWN_LISTED},
    {"BASHPID", SHELL_VAR_ATTR_INTEGER, SHELL_OWN_KEEPS_VALUE},
    {"BASH_ALIASES", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_LISTED},
    {"BASH_ARGC", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_STAYS | SHELL_OWN_NOT_LOCAL | SHELL_OWN_LISTED},
    {"BASH_ARGV", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_STAYS | SHELL_OWN_NOT_LOCAL | SHELL_OWN_LISTED},
    {"BASH_ARGV0", 0, 0},
    {"BASH_CMDS", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_LISTED},
    {"BASH_COMMAND", 0, SHELL_OWN_KEEPS_VALUE},
    {"BASH_LINENO", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_STAYS | SHELL_OWN_NOT_LOCAL | SHELL_OWN_LISTED},
    {"BASH_SOURCE", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_STAYS | SHELL_OWN_NOT_LOCAL | SHELL_OWN_LISTED},
    {"BASH_SUBSHELL", 0, 0},
    {"BASH_VERSINFO", SHELL_VAR_ATTR_READONLY, SHELL_OWN_IS_ARRAY | SHELL_OWN_LISTED},
    {"COMP_WORDBREAKS", 0, SHELL_OWN_PLAIN},
    {"DIRSTACK", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_LISTED},
    {"EPOCHREALTIME", 0, SHELL_OWN_KEEPS_VALUE},
    {"EPOCHSECONDS", 0, SHELL_OWN_KEEPS_VALUE},
    {"EUID", SHELL_VAR_ATTR_INTEGER | SHELL_VAR_ATTR_READONLY, SHELL_OWN_LISTED},
    {"EXSH_VERSINFO", 0, SHELL_OWN_IS_ARRAY},
    {"FUNCNAME", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_NOT_LOCAL},
    {"GROUPS", 0, SHELL_OWN_IS_ARRAY | SHELL_OWN_KEEPS_VALUE | SHELL_OWN_NOT_LOCAL | SHELL_OWN_LISTED},
    {"HISTCMD", SHELL_VAR_ATTR_INTEGER, SHELL_OWN_KEEPS_VALUE},
    {"LINENO", 0, SHELL_OWN_KEEPS_VALUE},
    {"OPTIND", SHELL_VAR_ATTR_INTEGER, SHELL_OWN_PLAIN | SHELL_OWN_LISTED},
    {"PIPESTATUS", 0, SHELL_OWN_IS_ARRAY},
    {"PPID", SHELL_VAR_ATTR_INTEGER | SHELL_VAR_ATTR_READONLY, SHELL_OWN_LISTED},
    {"RANDOM", SHELL_VAR_ATTR_INTEGER, 0},
    {"SECONDS", SHELL_VAR_ATTR_INTEGER, 0},
    {"SHELLOPTS", SHELL_VAR_ATTR_READONLY, SHELL_OWN_LISTED},
    {"SRANDOM", SHELL_VAR_ATTR_INTEGER, SHELL_OWN_KEEPS_VALUE},
    {"UID", SHELL_VAR_ATTR_INTEGER | SHELL_VAR_ATTR_READONLY, SHELL_OWN_LISTED},
};

/* Which one the name is now, or -1. Every look at a variable comes by here. */
static int shellOwnVariableFind(const char *name, size_t len) {
    if (len < 3 || len > 15 || !strchr("BCDEFGHLOPRSU", name[0])) {
        return -1;
    }
    for (int i = 0; i < SHELL_OWN_COUNT; ++i) {
        const char *own = kShellOwnVariables[i].name;
        if (own[0] == name[0] && strncmp(own, name, len) == 0 && !own[len]) {
            const bool gone = (gShellRuntime.own_unset >> i) & 1u;
            return gone || (gShellLocalScopeDepth > 0 && shellLocalScopeFind(own)) ? -1 : i;
        }
    }
    return -1;
}

static unsigned shellOwnVariableAttributes(const char *name) {
    const int own = shellOwnVariableFind(name, strlen(name));
    return own < 0 ? 0 : kShellOwnVariables[own].attributes;
}

static bool shellOwnVariableIs(const char *name, unsigned way) {
    const int own = shellOwnVariableFind(name, strlen(name));
    return own >= 0 && (kShellOwnVariables[own].ways & way) != 0;
}

/* unset: from now on it is a name like any other. */
static void shellOwnVariableForget(const char *name) {
    const int own = shellOwnVariableFind(name, strlen(name));
    if (own >= 0 && own != SHELL_OWN_PIPESTATUS) { /* that one comes back with the next command */
        gShellRuntime.own_unset |= (uint64_t)1 << own;
    }
}
