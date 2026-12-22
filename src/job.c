/* job.c -- 作业表与僵尸进程回收
 *
 * 408 考点对应：
 *   - 子进程结束后内核保留 PCB 和退出码，父进程不 wait() 就变成"僵尸"
 *   - 父进程先于子进程退出，子进程变成"孤儿"，被 init/systemd 收养
 *   本文件用 SIGCHLD 标志 + waitpid(-1, WNOHANG) 双保险，既不会漏收也不会阻塞。
 */
#include "shell.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int job_index(const job_t *j)
{
    for (int i = 0; i < g_njobs; i++)
        if (&g_jobs[i] == j) return i;
    return -1;
}

int job_add(pid_t pgid, const pid_t *pids, int npids, job_state_t st, const char *text)
{
    job_t *j;

    if (g_njobs >= MSH_MAX_JOBS) {  /* 表满：先回收一轮 */
        job_update();
        if (g_njobs >= MSH_MAX_JOBS) return -1;
    }
    j = &g_jobs[g_njobs];
    memset(j, 0, sizeof *j);
    /* 作业号取"最小空闲正整数"：前台命令也会走 job_add，用递增计数会让
     * 第一条后台作业显示成 [3]。改成复用后，前台占的号随作业结束立刻归还。 */
    j->id = 1;
    while (job_find(j->id)) j->id++;
    j->pgid = pgid;
    j->npids = npids > MSH_MAX_CMDS ? MSH_MAX_CMDS : npids;
    for (int i = 0; i < j->npids; i++) j->pids[i] = pids[i];
    j->state = st;
    j->text = strdup(text ? text : "");
    g_njobs++;
    return g_njobs - 1;
}

void job_detach(int idx)
{
    if (idx < 0 || idx >= g_njobs) return;
    free(g_jobs[idx].text);
    for (int m = idx; m < g_njobs - 1; m++) g_jobs[m] = g_jobs[m + 1];
    g_njobs--;
    memset(&g_jobs[g_njobs], 0, sizeof g_jobs[0]);
}

job_t *job_find(int id)
{
    for (int i = 0; i < g_njobs; i++)
        if (g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

job_t *job_last(void)
{
    if (g_njobs <= 0) return NULL;
    return &g_jobs[g_njobs - 1];
}

void job_print_all(void)
{
    for (int i = 0; i < g_njobs; i++) {
        job_t *j = &g_jobs[i];
        printf("[%d]  %-8s  %s\n", j->id,
               j->state == JOB_RUNNING ? "Running" : "Stopped",
               j->text ? j->text : "");
    }
}

/* 收到一个子进程退出：把 pid 从作业里摘掉，全摘完就打印 Done 并删除作业 */
static void job_note_exit(pid_t pid, int status)
{
    for (int i = 0; i < g_njobs; i++) {
        job_t *j = &g_jobs[i];
        int    k;

        for (k = 0; k < j->npids; k++)
            if (j->pids[k] == pid) break;
        if (k == j->npids) continue;   /* 不是这个作业的进程 */

        for (int m = k; m < j->npids - 1; m++) j->pids[m] = j->pids[m + 1];
        j->npids--;
        if (j->npids > 0) return;      /* 管道里还有其他进程没结束 */

        /* 整个作业结束 */
        if (j->state == JOB_STOPPED) {
            printf("\n[%d]+  Stopped                 %s\n", j->id, j->text);
        } else {
            printf("[%d]+  Done                    %s\n", j->id, j->text);
        }
        if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) printf("\n");
        fflush(stdout);
        job_detach(i);
        return;
    }
}

/* 由主循环调用；也可以被 SIGCHLD 之后顺手调用 */
void job_update(void)
{
    int   status;
    pid_t pid;

    g_child_changed = 0;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        job_note_exit(pid, status);
}

/* 前台等待整个进程组；返回 128+信号 或 子进程退出码 */
int job_wait_foreground(job_t *j)
{
    int   status = 0, last = 0, stopped = 0, ret, idx;
    pid_t w;

    if (j->npids <= 0) return 0;
    errno = 0;
    while ((w = waitpid(-j->pgid, &status, WUNTRACED)) > 0) {
        if (w == j->pids[j->npids - 1]) {
            last = status;
            if (WIFSTOPPED(status)) {   /* Ctrl-Z 把前台作业停住了 */
                stopped = 1;
                break;
            }
        }
    }

    if (stopped) {
        j->state = JOB_STOPPED;
        printf("\n[%d]+  Stopped                 %s\n", j->id, j->text ? j->text : "");
        fflush(stdout);
        return 128 + WSTOPSIG(last);
    }

    ret = WIFSIGNALED(last) ? 128 + WTERMSIG(last) : WEXITSTATUS(last);
    idx = job_index(j);
    if (idx >= 0) job_detach(idx);      /* 注意：此后 j 已失效，不能再访问 */
    return ret;
}