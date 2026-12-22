/* main.c -- Mini Shell 的 REPL 主循环与全局状态
 *
 * 主循环：打印提示符 -> 读一行 -> 解析 -> 执行 -> 回收子进程 -> 循环
 *
 * 编译：make       运行：./msh
 */
#include "shell.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

/* ---------------- 全局状态 ---------------- */
volatile sig_atomic_t g_child_changed = 0;
job_t  g_jobs[MSH_MAX_JOBS];
int    g_njobs = 0;
pid_t  g_shell_pgid = 0;
int    g_interactive = 0;
int    g_last_status = 0;
int    g_should_exit = 0;

/* SIGCHLD 处理函数里只允许做一件事：置标志位。
 * 真正的 waitpid 放到主循环做，避免在信号处理函数里调用不可重入函数。 */
static void on_sigchld(int sig) { (void)sig; g_child_changed = 1; }

static void setup_signals(void)
{
    struct sigaction sa;

    /* shell 自己不能被 Ctrl-C / Ctrl-Z 杀掉 */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigchld;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP; /* 不关心"暂停"事件，只关心退出 */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);
}

/* 提示符：msh:~/code$ ，把 $HOME 前缀缩成 ~ */
static const char *make_prompt(void)
{
    static char p[MSH_LINE_MAX];
    char        cwd[512];
    const char *home = getenv("HOME");
    size_t      hl   = home ? strlen(home) : 0;

    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "?");
    if (home && hl > 0 && strncmp(cwd, home, hl) == 0)
        snprintf(p, sizeof p, "msh:~%s$ ", cwd + hl);
    else
        snprintf(p, sizeof p, "msh:%s$ ", cwd);
    return p;
}

/* 退出前把后台作业全部结束，避免留下孤儿进程 */
static void kill_all_jobs(void)
{
    for (int i = 0; i < g_njobs; i++) {
        if (g_jobs[i].pgid > 0) kill(-g_jobs[i].pgid, SIGHUP);
    }
}

int main(void)
{
    g_interactive = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);

    if (g_interactive) {
        g_shell_pgid = getpgrp();
        /* 防止 shell 被放到后台时收到 SIGTTIN 而暂停 */
        signal(SIGTTOU, SIG_IGN);
        tcsetpgrp(STDIN_FILENO, g_shell_pgid);
    }
    setup_signals();

    if (g_interactive) {
        printf("Mini Shell v1.0   help 查看用法, exit 退出\n");
        fflush(stdout);
    }

    for (;;) {
        pipeline_t pl;
        char       err[256];
        char      *line;

        job_update();                       /* 回收已结束的后台作业（防僵尸） */
        line = read_line_edit(g_interactive ? make_prompt() : NULL);
        if (!line) break;                   /* Ctrl-D / EOF */

        if (*line) {
            history_add(line);
            err[0] = '\0';
            if (parse_line(line, &pl, err, sizeof err) == 0) {
                if (pl.ncmds > 0) {
                    snprintf(pl.text, sizeof pl.text, "%s", line);
                    g_last_status = execute_pipeline(&pl);
                    free_pipeline(&pl);
                }
            } else {
                fprintf(stderr, "msh: %s\n", err);
                g_last_status = 2;
            }
        }
        free(line);

        if (g_should_exit) break;
    }

    kill_all_jobs();
    if (g_interactive) printf("bye\n");
    return g_last_status;
}