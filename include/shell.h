/* shell.h -- Mini Shell 的公共数据结构与接口
 *
 * 分层：
 *   lineedit.c  终端行编辑（raw mode）+ 历史记录
 *   parser.c    词法/语法分析：把一行文本变成 pipeline_t
 *   exec.c      执行：fork/execvp、管道、重定向、进程组、前后台
 *   builtins.c  内建命令：cd/pwd/export/jobs/fg/bg ...
 *   job.c       作业表：僵尸回收、状态维护、作业打印
 *   main.c      REPL 主循环与全局状态
 */
#ifndef MSH_SHELL_H
#define MSH_SHELL_H

#include <signal.h>
#include <stddef.h>
#include <sys/types.h>

#define MSH_MAX_ARGS 128  /* 单条命令最多参数个数 */
#define MSH_MAX_CMDS 32   /* 一个管道最多几级命令 */
#define MSH_MAX_JOBS 64   /* 同时存在的作业上限 */
#define MSH_HIST_MAX 200  /* 历史记录条数 */
#define MSH_LINE_MAX 1024 /* 单行最大长度 */

/* ---------------- 一条简单命令 ---------------- */
/* 例：ls -l /tmp > out.txt 2>&1
 * argv 以 NULL 结尾，可直接交给 execvp */
typedef struct {
    char *argv[MSH_MAX_ARGS + 1];
    int   argc;
    char *infile;      /* < file            */
    char *outfile;     /* > file 或 >> file */
    int   out_append;  /* 1 表示 >>         */
    char *errfile;     /* 2> file           */
    int   err_to_out;  /* 1 表示 2>&1       */
} command_t;

/* ---------------- 一条完整命令行 ---------------- */
/* 例：cat a.txt | grep err > log 2>&1 & */
typedef struct {
    command_t cmds[MSH_MAX_CMDS];
    int       ncmds;   /* 管道里有几条命令；0 表示空行 */
    int       background;
    char      text[MSH_LINE_MAX]; /* 原始文本，jobs 显示用 */
} pipeline_t;

/* ---------------- 作业 ---------------- */
typedef enum { JOB_RUNNING, JOB_STOPPED, JOB_DONE } job_state_t;

typedef struct {
    int     id;    /* 作业号，用户可见，如 [1] */
    pid_t   pgid;  /* 进程组 ID == 组内第一个进程的 pid */
    pid_t   pids[MSH_MAX_CMDS];
    int     npids;
    job_state_t state;
    char   *text;
} job_t;

/* ---------------- 全局状态（定义在 main.c） ---------------- */
extern volatile sig_atomic_t g_child_changed; /* SIGCHLD 标志，处理函数里只置位 */
extern job_t  g_jobs[MSH_MAX_JOBS];
extern int    g_njobs;
extern pid_t  g_shell_pgid;   /* shell 自己所在的进程组 */
extern int    g_interactive;  /* 标准输入是终端才做行编辑/作业控制 */
extern int    g_last_status;  /* $? */
extern int    g_should_exit;

/* ---------------- parser.c ---------------- */
/* 返回 0 成功（ncmds==0 表示空行），-1 语法/内存错误并写入 err */
int  parse_line(const char *line, pipeline_t *pl, char *err, size_t errlen);
void free_pipeline(pipeline_t *pl);

/* ---------------- exec.c ---------------- */
int execute_pipeline(pipeline_t *pl);

/* ---------------- builtins.c ---------------- */
int is_builtin(const char *name);
int run_builtin(command_t *cmd);

/* ---------------- job.c ---------------- */
int    job_add(pid_t pgid, const pid_t *pids, int npids, job_state_t st,
               const char *text);            /* 返回作业在表中的下标 */
void   job_update(void);                     /* 回收已结束的后台作业 */
void   job_print_all(void);
job_t *job_find(int id);
job_t *job_last(void);
int    job_index(const job_t *j);
void   job_detach(int idx);
int    job_wait_foreground(job_t *j);        /* 前台等待；被 Ctrl-Z 停住则置 STOPPED */

/* ---------------- lineedit.c ---------------- */
char       *read_line_edit(const char *prompt); /* 返回 malloc 的行；EOF 返回 NULL */
void        history_add(const char *line);
const char *history_get(int i);
int         history_count(void);

#endif /* MSH_SHELL_H */