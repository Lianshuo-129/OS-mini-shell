/* exec.c -- 执行引擎
 *
 * 核心知识点：
 *   1. fork() 之后子进程执行 execvp()，父进程负责 waitpid()
 *   2. 管道：pipe() 产生一对 fd，前一条命令的写端 -> 后一条命令的读端
 *   3. 重定向：dup2() 把文件 fd 复制到 0/1/2，然后关掉原 fd（否则管道不会 EOF）
 *   4. 进程组：每条命令行一个 pgid，Ctrl-C 时终端把 SIGINT 发给整个组
 *   5. tcsetpgrp()：把前台进程组从 shell 切换到作业，作业结束后再还回来
 */
#include "shell.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 内建命令在 shell 进程里执行，但同样要支持重定向：先备份/替换 fd，执行完再恢复 */
static int run_builtin_with_redirect(command_t *cmd)
{
    int saved_in = -1, saved_out = -1, saved_err = -1;
    int rc = 0;

    fflush(stdout);

    if (cmd->infile) {
        int fd = open(cmd->infile, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->infile, strerror(errno));
            return 1;
        }
        saved_in = dup(STDIN_FILENO);
        dup2(fd, STDIN_FILENO);
        close(fd);
    }
    if (cmd->outfile) {
        int flags = O_WRONLY | O_CREAT | (cmd->out_append ? O_APPEND : O_TRUNC);
        int fd = open(cmd->outfile, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->outfile, strerror(errno));
            rc = 1;
            goto restore;
        }
        saved_out = dup(STDOUT_FILENO);
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    if (cmd->errfile) {
        int fd = open(cmd->errfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->errfile, strerror(errno));
            rc = 1;
            goto restore;
        }
        if (saved_err == -1) saved_err = dup(STDERR_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
    }
    if (cmd->err_to_out) {
        if (saved_err == -1) saved_err = dup(STDERR_FILENO);
        dup2(STDOUT_FILENO, STDERR_FILENO);
    }

    rc = run_builtin(cmd);
    fflush(stdout);

restore:
    if (saved_err != -1) {
        dup2(saved_err, STDERR_FILENO);
        close(saved_err);
    }
    if (saved_out != -1) {
        dup2(saved_out, STDOUT_FILENO);
        close(saved_out);
    }
    if (saved_in != -1) {
        dup2(saved_in, STDIN_FILENO);
        close(saved_in);
    }
    return rc;
}

/* 子进程里做重定向；失败直接 _exit（不能用 exit，否则会刷新父进程的 stdio 缓冲） */
static void child_redirect(command_t *cmd)
{
    if (cmd->infile) {
        int fd = open(cmd->infile, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->infile, strerror(errno));
            _exit(1);
        }
        dup2(fd, STDIN_FILENO);
        close(fd);
    }
    if (cmd->outfile) {
        int flags = O_WRONLY | O_CREAT | (cmd->out_append ? O_APPEND : O_TRUNC);
        int fd = open(cmd->outfile, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->outfile, strerror(errno));
            _exit(1);
        }
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    if (cmd->errfile) {
        int fd = open(cmd->errfile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            fprintf(stderr, "msh: %s: %s\n", cmd->errfile, strerror(errno));
            _exit(1);
        }
        dup2(fd, STDERR_FILENO);
        close(fd);
    }
    if (cmd->err_to_out)
        dup2(STDOUT_FILENO, STDERR_FILENO);
}

int execute_pipeline(pipeline_t *pl)
{
    pid_t pids[MSH_MAX_CMDS];
    pid_t pgid = 0;
    int   n, in_fd = -1, idx, st;
    job_t  local_job;
    job_t *jp;

    if (pl->ncmds == 0) return 0;

    /* 单条内建命令、非后台：不用 fork，直接执行（cd/exit 这类必须影响 shell 本身） */
    if (pl->ncmds == 1 && !pl->background && is_builtin(pl->cmds[0].argv[0]))
        return run_builtin_with_redirect(&pl->cmds[0]);

    n = pl->ncmds;
    fflush(stdout);

    for (int i = 0; i < n; i++) {
        command_t *cmd = &pl->cmds[i];
        int        pipefd[2] = { -1, -1 };
        pid_t      pid;

        if (i < n - 1 && pipe(pipefd) < 0) {
            perror("msh: pipe");
            if (in_fd != -1) close(in_fd);
            return 1;
        }

        pid = fork();
        if (pid < 0) {
            perror("msh: fork");
            if (in_fd != -1) close(in_fd);
            if (pipefd[0] != -1) { close(pipefd[0]); close(pipefd[1]); }
            return 1;
        }

        if (pid == 0) {
            /* ---------- 子进程 ---------- */
            setpgid(0, pgid);   /* pgid==0 时以自己为组长，之后的命令加入同一组 */

            /* 恢复默认信号处理，Ctrl-C / Ctrl-Z 才能作用到子进程 */
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);

            if (in_fd != -1) {
                dup2(in_fd, STDIN_FILENO);
                close(in_fd);
            }
            if (pipefd[1] != -1) {
                dup2(pipefd[1], STDOUT_FILENO);
                close(pipefd[1]);
            }
            if (pipefd[0] != -1) close(pipefd[0]);

            child_redirect(cmd);

            execvp(cmd->argv[0], cmd->argv);
            /* 只有 exec 失败才会走到这里 */
            fprintf(stderr, "msh: %s: %s\n", cmd->argv[0], strerror(errno));
            _exit(errno == ENOENT ? 127 : 126);
        }

        /* ---------- 父进程 ---------- */
        if (pgid == 0) pgid = pid;
        setpgid(pid, pgid);           /* 父子都设一次，避免 setpgid 竞态 */
        if (in_fd != -1) close(in_fd);
        if (pipefd[1] != -1) close(pipefd[1]); /* 关键：不关写端，读端永远等不到 EOF */
        in_fd = pipefd[0];
        pids[i] = pid;
    }
    if (in_fd != -1) close(in_fd);

    idx = job_add(pgid, pids, n, JOB_RUNNING, pl->text);
    if (idx >= 0) {
        jp = &g_jobs[idx];
    } else {
        /* 作业表满（极少见）：用一个局部作业结构顶上，不影响正确性 */
        memset(&local_job, 0, sizeof local_job);
        local_job.id = 0;
        local_job.pgid = pgid;
        local_job.npids = n;
        for (int i = 0; i < n; i++) local_job.pids[i] = pids[i];
        local_job.text = pl->text;
        jp = &local_job;
    }

    if (pl->background) {
        printf("[%d] %d\n", jp->id, (int)pgid);
        return 0;
    }

    /* 前台作业：把终端交给它，它才能读键盘、收 Ctrl-C */
    if (g_interactive)
        tcsetpgrp(STDIN_FILENO, pgid);

    st = job_wait_foreground(jp);

    if (g_interactive)
        tcsetpgrp(STDIN_FILENO, g_shell_pgid); /* 抢回终端 */

    return st;
}