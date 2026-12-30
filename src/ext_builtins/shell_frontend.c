#include "backend_ast/builtin.h"
#include "ext_builtins/registry.h"
#include <string.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(PSCAL_TARGET_IOS) || (defined(TARGET_OS_MACCATALYST) && TARGET_OS_MACCATALYST)
#define PSCAL_MOBILE_PLATFORM 1
#endif

/* What starts, signals or waits on a process or thread, or runs another frontend or shell. */
static const char *const kShellProcBuiltins[] = {
    "kill", "fg", "bg", "wait", "disown", "WaitForThread", "ThreadSpawnBuiltin",
    "ThreadGetResult", "ThreadGetStatus", "ps-threads", "ps", "lps",
    "pascal", "dascal", "clike", "rea", "aether", "exsh", "pscalvm", "pscaljson2bc",
    "pscald", "pscalasm", "sh", "bash",
};

static void registerShellBuiltin(const char *category, const char *group,
                                 const char *name, VmBuiltinFn handler) {
    /* Every shell builtin was FX_PROC|FX_IO, the plumbing of `if`, `&&` and
     * pipelines included, so `exsh --deny proc` refused every command. The
     * shell's own commands and control flow are FX_IO; the ones above are
     * FX_PROC as well; and starting a program (a command that is not a
     * builtin or a function, or `exec prog`) is checked where it starts, in
     * shellProgramDeniedByPolicy. */
    EffectMask mask = FX_IO;
    for (size_t i = 0; i < sizeof(kShellProcBuiltins) / sizeof(kShellProcBuiltins[0]); i++) {
        if (strcmp(kShellProcBuiltins[i], name) == 0) {
            mask |= FX_PROC;
            break;
        }
    }
    registerShellVmBuiltin(name, handler, BUILTIN_TYPE_PROCEDURE, NULL, mask);
    extBuiltinRegisterFunction(category, group, name);
}

void registerShellFrontendBuiltins(void) {
    const char *category = "shell";
    const char *runtime_group = "runtime";
    const char *command_group = "commands";
    const char *thread_group = "threading";

    extBuiltinRegisterCategory(category);
    extBuiltinRegisterGroup(category, runtime_group);
    extBuiltinRegisterGroup(category, command_group);
    extBuiltinRegisterGroup(category, thread_group);

    registerShellBuiltin(category, runtime_group, "__shell_exec", vmBuiltinShellExec);
    registerShellBuiltin(category, runtime_group, "__shell_exec_body", vmBuiltinShellExecBody);
    registerShellBuiltin(category, runtime_group, "__shell_hold_words", vmBuiltinShellHoldWords);
    registerShellBuiltin(category, runtime_group, "__shell_job_text", vmBuiltinShellJobText);
    registerShellBuiltin(category, runtime_group, "__shell_time_begin", vmBuiltinShellTimeBegin);
    registerShellBuiltin(category, runtime_group, "__shell_time_end", vmBuiltinShellTimeEnd);
    registerShellBuiltin(category, runtime_group, "__shell_pipeline", vmBuiltinShellPipeline);
    registerShellBuiltin(category, runtime_group, "__shell_arithmetic", vmBuiltinShellArithmetic);
    registerShellBuiltin(category, runtime_group, "__shell_and", vmBuiltinShellAnd);
    registerShellBuiltin(category, runtime_group, "__shell_or", vmBuiltinShellOr);
    registerShellBuiltin(category, runtime_group, "__shell_subshell", vmBuiltinShellSubshell);
    registerShellBuiltin(category, runtime_group, "__shell_loop", vmBuiltinShellLoop);
    registerShellBuiltin(category, runtime_group, "__shell_loop_end", vmBuiltinShellLoopEnd);
    registerShellBuiltin(category, runtime_group, "__shell_enter_condition", vmBuiltinShellEnterCondition);
    registerShellBuiltin(category, runtime_group, "__shell_leave_condition", vmBuiltinShellLeaveCondition);
    registerShellBuiltin(category, runtime_group, "__shell_leave_condition_preserve",
                        vmBuiltinShellLeaveConditionPreserve);
    registerShellBuiltin(category, runtime_group, "__shell_if", vmBuiltinShellIf);
    registerShellBuiltin(category, runtime_group, "__shell_case", vmBuiltinShellCase);
    registerShellBuiltin(category, runtime_group, "__shell_case_clause", vmBuiltinShellCaseClause);
    registerShellBuiltin(category, runtime_group, "__shell_case_end", vmBuiltinShellCaseEnd);
    registerShellBuiltin(category, runtime_group, "__shell_define_function", vmBuiltinShellDefineFunction);
    registerShellBuiltin(category, runtime_group, "__shell_double_bracket", vmBuiltinShellDoubleBracket);

    registerShellBuiltin(category, command_group, "test", vmBuiltinShellTest);
    registerShellBuiltin(category, command_group, "cd", vmBuiltinShellCd);
    registerShellBuiltin(category, command_group, "pwd", vmBuiltinShellPwd);
    registerShellBuiltin(category, command_group, "dirs", vmBuiltinShellDirs);
    registerShellBuiltin(category, command_group, "pushd", vmBuiltinShellPushd);
    registerShellBuiltin(category, command_group, "popd", vmBuiltinShellPopd);
    registerShellBuiltin(category, command_group, "source", vmBuiltinShellSource);
    registerShellBuiltin(category, command_group, "read", vmBuiltinShellRead);
    registerShellBuiltin(category, command_group, "printf", vmBuiltinShellPrintf);
    registerShellBuiltin(category, command_group, "getopts", vmBuiltinShellGetopts);
    registerShellBuiltin(category, command_group, "mapfile", vmBuiltinShellMapfile);
    registerShellBuiltin(category, command_group, "readarray", vmBuiltinShellMapfile);
    registerShellBuiltin(category, command_group, "eval", vmBuiltinShellEval);
    registerShellBuiltin(category, command_group, "let", vmBuiltinShellLet);
    registerShellBuiltin(category, command_group, "exit", vmBuiltinShellExit);
    registerShellBuiltin(category, command_group, "exec", vmBuiltinShellExecCommand);
    registerShellBuiltin(category, command_group, "shift", vmBuiltinShellShift);
    registerShellBuiltin(category, command_group, "set", vmBuiltinShellSet);
    registerShellBuiltin(category, command_group, "setenv", vmBuiltinShellSetenv);
    registerShellBuiltin(category, command_group, "declare", vmBuiltinShellDeclare);
    registerShellBuiltin(category, command_group, "typeset", vmBuiltinShellDeclare);
    registerShellBuiltin(category, command_group, "readonly", vmBuiltinShellReadonly);
    registerShellBuiltin(category, command_group, "command", vmBuiltinShellCommand);
    registerShellBuiltin(category, command_group, "export", vmBuiltinShellExport);
    registerShellBuiltin(category, command_group, "unset", vmBuiltinShellUnset);
    registerShellBuiltin(category, command_group, "unsetenv", vmBuiltinShellUnsetenv);
    registerShellBuiltin(category, command_group, "return", vmBuiltinShellReturn);
    registerShellBuiltin(category, command_group, "logout", vmBuiltinShellLogout);
    registerShellBuiltin(category, command_group, "finger", vmBuiltinShellFinger);
    registerShellBuiltin(category, command_group, "trap", vmBuiltinShellTrap);
    registerShellBuiltin(category, command_group, "local", vmBuiltinShellLocal);
    registerShellBuiltin(category, command_group, "break", vmBuiltinShellBreak);
    registerShellBuiltin(category, command_group, "continue", vmBuiltinShellContinue);
    registerShellBuiltin(category, command_group, "alias", vmBuiltinShellAlias);
    registerShellBuiltin(category, command_group, "unalias", vmBuiltinShellUnalias);
    registerShellBuiltin(category, command_group, "caller", vmBuiltinShellCaller);
    registerShellBuiltin(category, command_group, "history", vmBuiltinShellHistory);
    registerShellBuiltin(category, command_group, "jobs", vmBuiltinShellJobs);
    registerShellBuiltin(category, command_group, "disown", vmBuiltinShellDisown);
    registerShellBuiltin(category, command_group, "kill", vmBuiltinShellKill);
    registerShellBuiltin(category, command_group, "fg", vmBuiltinShellFg);
    registerShellBuiltin(category, command_group, "bg", vmBuiltinShellBg);
    registerShellBuiltin(category, command_group, "wait", vmBuiltinShellWait);
    registerShellBuiltin(category, command_group, "WaitForThread", vmBuiltinShellWaitForThread);
    registerShellBuiltin(category, thread_group, "ps-threads", vmBuiltinShellPsThreads);
    registerShellBuiltin(category, thread_group, "ThreadSpawnBuiltin", vmBuiltinThreadSpawnBuiltin);
    registerShellBuiltin(category, thread_group, "ThreadGetResult", vmBuiltinThreadGetResult);
    registerShellBuiltin(category, thread_group, "ThreadGetStatus", vmBuiltinThreadGetStatus);
    registerShellBuiltin(category, command_group, "hash", vmBuiltinShellHash);
    registerShellBuiltin(category, command_group, "enable", vmBuiltinShellEnable);
    registerShellBuiltin(category, command_group, "help", vmBuiltinShellHelp);
    registerShellBuiltin(category, command_group, "type", vmBuiltinShellType);
    registerShellBuiltin(category, command_group, "builtin", vmBuiltinShellBuiltin);
    registerShellBuiltin(category, command_group, ":", vmBuiltinShellColon);
    registerShellBuiltin(category, command_group, "bind", vmBuiltinShellBind);
    registerShellBuiltin(category, command_group, "shopt", vmBuiltinShellShopt);
    registerShellBuiltin(category, command_group, "umask", vmBuiltinShellUmask);
    registerShellBuiltin(category, command_group, "ulimit", vmBuiltinShellUlimit);
    registerShellBuiltin(category, command_group, "times", vmBuiltinShellTimes);
    registerShellBuiltin(category, command_group, "echo", vmBuiltinShellEcho);
    registerShellBuiltin(category, command_group, "true", vmBuiltinShellTrue);
    registerShellBuiltin(category, command_group, "false", vmBuiltinShellFalse);
#ifdef PSCAL_MOBILE_PLATFORM
    /* On a host `which` is the system's program, as under bash. */
    registerShellBuiltin(category, command_group, "which", vmBuiltinShellWhich);
    registerShellBuiltin(category, command_group, "pascal", vmBuiltinShellPascal);
#ifdef BUILD_DASCAL
    registerShellBuiltin(category, command_group, "dascal", vmBuiltinShellDascal);
#endif
    registerShellBuiltin(category, command_group, "clike", vmBuiltinShellClike);
    registerShellBuiltin(category, command_group, "rea", vmBuiltinShellRea);
    registerShellBuiltin(category, command_group, "aether", vmBuiltinShellAether);
    registerShellBuiltin(category, command_group, "exsh", vmBuiltinShellExshTool);
    registerShellBuiltin(category, command_group, "pscalvm", vmBuiltinShellPscalVm);
    registerShellBuiltin(category, command_group, "pscaljson2bc", vmBuiltinShellPscalJson2bc);
#ifdef BUILD_PSCALD
    registerShellBuiltin(category, command_group, "pscald", vmBuiltinShellPscald);
    registerShellBuiltin(category, command_group, "pscalasm", vmBuiltinShellPscalasm);
#endif
    registerShellBuiltin(category, command_group, "resize", vmBuiltinShellResize);
#ifndef PSCAL_TARGET_IOS
    registerShellBuiltin(category, command_group, "gwin", vmBuiltinShellGwin);
#endif
    registerShellBuiltin(category, command_group, "ps", vmBuiltinShellPs);
    registerShellBuiltin(category, command_group, "lps", vmBuiltinShellPs);
    registerShellBuiltin(category, command_group, "sh", vmBuiltinShellExshTool);
    registerShellBuiltin(category, command_group, "bash", vmBuiltinShellExshTool);
#endif
#if defined(PSCAL_TAB_TITLE_SUPPORT)
    registerShellBuiltin(category, command_group, "tabname", vmBuiltinShellTabName);
    registerShellBuiltin(category, command_group, "tname", vmBuiltinShellTabName);
    registerShellBuiltin(category, command_group, "tscommand", vmBuiltinShellTabStartupCommand);
    registerShellBuiltin(category, command_group, "tabscommand", vmBuiltinShellTabStartupCommand);
#endif
    registerShellBuiltin(category, command_group, "stdioinfo", vmBuiltinShellStdioInfo);
}
