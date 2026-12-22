/* builtins.c -- 内建命令
 *
 * 哪些命令必须内建？改变 shell 自身状态的：cd / exit / export ...
 * 如果 cd 交给子进程执行，子进程 chdir 后立刻退出，父进程的 cwd 一点没变。
 */
#include "shell.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

/* ---------------- cd ---------------- */
static int builtin_cd(command_t *cmd)
{
    const char *path = (cmd->argc > 1) ? cmd->argv[1] : getenv("HOME");
    char       *old  = getcwd(NULL, 0);
    char       *now;

    if (!path) {
        fprintf(stderr, "msh: cd: HOME 未设置\n");
        free(old);
        return 1;
    }
    if (strcmp(path, "-") == 0) {
        path = getenv("OLDPWD");
        if (!path) {
            fprintf(stderr, "msh: cd: OLDPWD 未设置\n");
            free(old);
            return 1;
        }
        printf("%s\n", path);
    }
    if (chdir(path) < 0) {
        fprintf(stderr, "msh: cd: %s: %s\n", path, strerror(errno));
        free(old);
        return 1;
    }
    now = getcwd(NULL, 0);
    if (now) {
        setenv("PWD", now, 1);
        if (old) setenv("OLDPWD", old, 1);
        free(now);
    }
    free(old);
    return 0;
}

/* ---------------- pwd ---------------- */
static int builtin_pwd(command_t *cmd)
{
    char *cwd = getcwd(NULL, 0);
    if (!cwd) {
        perror("msh: pwd");
        return 1;
    }
    printf("%s\n", cwd);
    free(cwd);
    return 0;
}

/* ---------------- echo ---------------- */
static int builtin_echo(command_t *cmd)
{
    int i = 1, newline = 1;
    if (cmd->argc > 1 && strcmp(cmd->argv[1], "-n") == 0) {
        newline = 0;
        i = 2;
    }
    for (; i < cmd->argc; i++) {
        printf("%s", cmd->argv[i]);
        if (i + 1 < cmd->argc) printf(" ");
    }
    if (newline) printf("\n");
    return 0;
}

/* ---------------- export / unset / env ---------------- */
static int builtin_export(command_t *cmd)
{
    if (cmd->argc == 1) {
        for (char **e = environ; *e; e++) printf("%s\n", *e);
        return 0;
    }
    for (int i = 1; i < cmd->argc; i++) {
        char *eq = strchr(cmd->argv[i], '=');
        if (eq) {
            char *name = strndup(cmd->argv[i], (size_t)(eq - cmd->argv[i]));
            if (!name) return 1;
            if (setenv(name, eq + 1, 1) < 0) {
                fprintf(stderr, "msh: export: %s: %s\n", name, strerror(errno));
                free(name);
                return 1;
            }
            free(name);
        }
        /* 形如 "export PATH"：本实现所有变量都在环境里，无需额外处理 */
    }
    return 0;
}

static int builtin_unset(command_t *cmd)
{
    for (int i = 1; i < cmd->argc; i++) unsetenv(cmd->argv[i]);
    return 0;
}

static int builtin_env(command_t *cmd)
{
    for (char **e = environ; *e; e++) printf("%s\n", *e);
    return 0;
}

/* ---------------- history ---------------- */
static int builtin_history(command_t *cmd)
{
    int n = history_count();
    for (int i = 0; i < n; i++) printf("%4d  %s\n", i + 1, history_get(i));
    return 0;
}

/* ---------------- jobs / fg / bg ---------------- */
static int builtin_jobs(command_t *cmd)
{
    job_update();
    job_print_all();
    return 0;
}

static int builtin_fg(command_t *cmd)
{
    job_t *j;
    int    st;

    job_update();
    j = (cmd->argc > 1) ? job_find(atoi(cmd->argv[1])) : job_last();
    if (!j) {
        fprintf(stderr, "msh: fg: 没有这样的作业\n");
        return 1;
    }
    printf("%s\n", j->text ? j->text : "");
    fflush(stdout);

    if (g_interactive) tcsetpgrp(STDIN_FILENO, j->pgid);
    kill(-j->pgid, SIGCONT);       /* 负号 = 发给整个进程组 */
    j->state = JOB_RUNNING;

    st = job_wait_foreground(j);   /* 内部可能在结束时把 j 从作业表摘除 */

    if (g_interactive) tcsetpgrp(STDIN_FILENO, g_shell_pgid);
    return st;
}

static int builtin_bg(command_t *cmd)
{
    job_t *j;

    job_update();
    j = (cmd->argc > 1) ? job_find(atoi(cmd->argv[1])) : job_last();
    if (!j) {
        fprintf(stderr, "msh: bg: 没有这样的作业\n");
        return 1;
    }
    if (kill(-j->pgid, SIGCONT) < 0) {
        fprintf(stderr, "msh: bg: %s\n", strerror(errno));
        return 1;
    }
    j->state = JOB_RUNNING;
    printf("[%d]+ %s &\n", j->id, j->text ? j->text : "");
    return 0;
}

/* ---------------- exit / help ---------------- */
static int builtin_exit(command_t *cmd)
{
    g_should_exit = 1;
    if (cmd->argc > 1) return atoi(cmd->argv[1]) & 0xFF;
    return g_last_status;
}

static int builtin_help(command_t *cmd)
{
    printf(
        "Mini Shell -- 支持的功能\n"
        "  管道          a | b | c\n"
        "  重定向        cmd > file, cmd >> file, cmd < file, cmd 2>&1\n"
        "  后台作业      cmd &\n"
        "  变量展开      $VAR  ${VAR}  $?  $$\n"
        "  行编辑        ← → 移动, ↑ ↓ 历史, Ctrl-A/E/U/K/W/L, Ctrl-C 取消, Ctrl-D 退出\n"
        "  内建命令      cd pwd echo export unset env history jobs fg bg help exit\n"
        "  非内建命令    fork + execvp 到 PATH 中查找\n");
    return 0;
}

/* ---------------- 查表分发 ---------------- */
typedef struct {
    const char *name;
    int (*fn)(command_t *);
} builtin_entry_t;

static const builtin_entry_t g_builtins[] = {
    { "cd",      builtin_cd      },
    { "pwd",     builtin_pwd     },
    { "echo",    builtin_echo    },
    { "export",  builtin_export  },
    { "unset",   builtin_unset   },
    { "env",     builtin_env     },
    { "history", builtin_history },
    { "jobs",    builtin_jobs    },
    { "fg",      builtin_fg      },
    { "bg",      builtin_bg      },
    { "exit",    builtin_exit    },
    { "quit",    builtin_exit    },
    { "help",    builtin_help    },
};

#define N_BUILTINS ((int)(sizeof g_builtins / sizeof g_builtins[0]))

int is_builtin(const char *name)
{
    if (!name) return 0;
    for (int i = 0; i < N_BUILTINS; i++)
        if (strcmp(name, g_builtins[i].name) == 0) return 1;
    return 0;
}

int run_builtin(command_t *cmd)
{
    if (!cmd || cmd->argc == 0) return 0;
    for (int i = 0; i < N_BUILTINS; i++)
        if (strcmp(cmd->argv[0], g_builtins[i].name) == 0)
            return g_builtins[i].fn(cmd);
    fprintf(stderr, "msh: %s: 不是内建命令\n", cmd->argv[0]);
    return 127;
}