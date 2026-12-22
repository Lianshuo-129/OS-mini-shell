/* parser.c -- 词法分析 + 语法分析
 *
 * 分两步：
 *   1) tokenize()：把 "cat a.txt|grep x >o &" 切成 token 序列
 *      同时处理单引号（字面）、双引号（允许 $ 展开）、反斜杠转义、$VAR/$?/$$ 展开
 *   2) parse_line()：把 token 序列装进 pipeline_t（每条命令的 argv / 重定向 / &）
 */
#include "shell.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------- 词法单元 ---------------- */
typedef enum {
    TK_WORD,     /* 普通参数 */
    TK_PIPE,     /* |      */
    TK_IN,       /* <      */
    TK_OUT,      /* >      */
    TK_APPEND,   /* >>     */
    TK_ERR2OUT,  /* 2>&1   */
    TK_ERR2FILE, /* 2>     */
    TK_SEMI,     /* ;      */
    TK_BG        /* &      */
} tk_type_t;

typedef struct {
    tk_type_t type;
    char     *text; /* TK_WORD 时的字符串，其余为 NULL */
} token_t;

#define TK_MAX (MSH_MAX_ARGS * 4)

typedef struct {
    token_t t[TK_MAX];
    int     n;
} toklist_t;

/* ---------------- 可增长字符串缓冲 ---------------- */
typedef struct {
    char  *p;
    size_t len;
    size_t cap;
} sbuf_t;

static int sbuf_add(sbuf_t *b, const char *s, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 32;
        char  *np;
        while (cap < b->len + n + 1) cap *= 2;
        np = realloc(b->p, cap);
        if (!np) return -1;
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
    return 0;
}

static int sbuf_ch(sbuf_t *b, char c) { return sbuf_add(b, &c, 1); }

/* ---------------- 变量展开 ----------------
 * *i 指向 '$' 的下一个字符（即变量名首字符）。
 * 支持 $VAR、${VAR}、$?、$$；未定义变量展开为空串（与 bash 行为一致）。
 */
static int expand_var(const char *s, size_t *i, sbuf_t *b)
{
    size_t j = *i;
    char   name[256];
    char   num[24];
    size_t n = 0;
    const char *v;

    if (s[j] == '{') {                       /* ${VAR} */
        j++;
        while (s[j] && s[j] != '}' && n < sizeof name - 1) name[n++] = s[j++];
        if (s[j] != '}') return sbuf_ch(b, '$'); /* 不完整，按字面处理 */
        name[n] = '\0';
        *i = j + 1;
        v = getenv(name);
        return v ? sbuf_add(b, v, strlen(v)) : 0;
    }
    if (s[j] == '?') {                       /* $? 上一条命令退出码 */
        snprintf(num, sizeof num, "%d", g_last_status);
        *i = j + 1;
        return sbuf_add(b, num, strlen(num));
    }
    if (s[j] == '$') {                       /* $$ 当前 shell 的 pid */
        snprintf(num, sizeof num, "%d", (int)getpid());
        *i = j + 1;
        return sbuf_add(b, num, strlen(num));
    }
    while ((isalnum((unsigned char)s[j]) || s[j] == '_') && n < sizeof name - 1)
        name[n++] = s[j++];
    if (n == 0) {                            /* 单独一个 '$'，字面保留 */
        *i = j;
        return sbuf_ch(b, '$');
    }
    name[n] = '\0';
    *i = j;
    v = getenv(name);
    return v ? sbuf_add(b, v, strlen(v)) : 0;
}

/* ---------------- 读一个"词" ----------------
 * 返回 malloc 的字符串；返回 NULL 表示引号未闭合或内存不足。
 */
static char *read_word(const char *line, size_t *i)
{
    sbuf_t b = { NULL, 0, 0 };
    int    started = 0;
    size_t j = *i;

    for (;;) {
        char c = line[j];
        if (c == '\0' || c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
            c == '|' || c == '<' || c == '>' || c == '&' || c == ';')
            break;

        if (c == '\\') {                      /* 转义：\空格、\| 等 */
            if (line[j + 1] == '\0') {        /* 行尾反斜杠，忽略 */
                j++;
                break;
            }
            if (sbuf_ch(&b, line[j + 1]) < 0) goto oom;
            j += 2;
            started = 1;
        } else if (c == '\'') {               /* 单引号：里面全是字面量 */
            j++;
            while (line[j] && line[j] != '\'') {
                if (sbuf_ch(&b, line[j++]) < 0) goto oom;
            }
            if (line[j] != '\'') goto bad_quote;
            j++;
            started = 1;
        } else if (c == '"') {                /* 双引号：允许 $ 与 \" \\ \$ */
            j++;
            while (line[j] && line[j] != '"') {
                if (line[j] == '\\' &&
                    (line[j + 1] == '"' || line[j + 1] == '\\' || line[j + 1] == '$')) {
                    if (sbuf_ch(&b, line[j + 1]) < 0) goto oom;
                    j += 2;
                } else if (line[j] == '$') {
                    j++;
                    if (expand_var(line, &j, &b) < 0) goto oom;
                } else {
                    if (sbuf_ch(&b, line[j++]) < 0) goto oom;
                }
            }
            if (line[j] != '"') goto bad_quote;
            j++;
            started = 1;
        } else if (c == '$') {                /* 不加引号的变量展开 */
            j++;
            if (expand_var(line, &j, &b) < 0) goto oom;
            started = 1;
        } else {
            if (sbuf_ch(&b, c) < 0) goto oom;
            j++;
            started = 1;
        }
    }

    if (!started) {                           /* 理论上不会发生 */
        free(b.p);
        *i = j;
        return NULL;
    }
    if (!b.p) b.p = strdup("");
    *i = j;
    return b.p;

bad_quote:
    free(b.p);
    return NULL;
oom:
    free(b.p);
    return NULL;
}

/* ---------------- 词法分析：整行 -> token 序列 ---------------- */
static void toklist_free(toklist_t *tl)
{
    for (int k = 0; k < tl->n; k++) {
        free(tl->t[k].text);
        tl->t[k].text = NULL;
    }
    tl->n = 0;
}

static int tokenize(const char *line, toklist_t *tl, char *err, size_t errlen)
{
    size_t i = 0;

    tl->n = 0;
    while (line[i]) {
        char     c = line[i];
        token_t *t;

        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            i++;
            continue;
        }
        if (tl->n >= TK_MAX) {
            snprintf(err, errlen, "命令行太长（token 超过 %d 个）", TK_MAX);
            return -1;
        }
        t = &tl->t[tl->n];
        t->text = NULL;

        if (c == '|') {
            /* 也接受 ||，但这里当作错误提示更友好 */
            t->type = TK_PIPE;
            i++;
            tl->n++;
        } else if (c == '<') {
            t->type = TK_IN;
            i++;
            tl->n++;
        } else if (c == '>') {
            if (line[i + 1] == '>') {
                t->type = TK_APPEND;
                i += 2;
            } else {
                t->type = TK_OUT;
                i++;
            }
            tl->n++;
        } else if (c == '&') {
            if (line[i + 1] == '&') {
                snprintf(err, errlen, "暂不支持 && （请用 ; 或分开执行）");
                return -1;
            }
            t->type = TK_BG;
            i++;
            tl->n++;
        } else if (c == ';') {
            t->type = TK_SEMI;
            i++;
            tl->n++;
        } else if (c == '2' && line[i + 1] == '>') {  /* 2>&1 */
            size_t k = i + 2;
            while (line[k] == ' ') k++;
            if (line[k] == '&' && line[k + 1] == '1') {
                t->type = TK_ERR2OUT;
                i = k + 2;
                tl->n++;
                continue;
            }
            /* 不是 2>&1，那就是 2> 文件 重定向 */
            t->type = TK_ERR2FILE;
            i += 2;
            tl->n++;
            continue;
        } else {
            t->text = read_word(line, &i);
            if (!t->text) {
                snprintf(err, errlen, "语法错误：引号未闭合");
                return -1;
            }
            t->type = TK_WORD;
            tl->n++;
        }
    }
    return 0;
}

/* ---------------- 语法分析：token 序列 -> pipeline_t ---------------- */
int parse_line(const char *line, pipeline_t *pl, char *err, size_t errlen)
{
    toklist_t tl;
    int       cur = 0;

    memset(pl, 0, sizeof *pl);
    if (tokenize(line, &tl, err, errlen) < 0) {
        toklist_free(&tl);
        return -1;
    }
    if (tl.n == 0) {          /* 空行 / 全是空白 */
        toklist_free(&tl);
        return 0;
    }

    pl->ncmds = 1;
    for (int k = 0; k < tl.n; k++) {
        token_t  *t = &tl.t[k];
        command_t *cmd = &pl->cmds[cur];

        switch (t->type) {
        case TK_WORD:
            if (cmd->argc >= MSH_MAX_ARGS) {
                snprintf(err, errlen, "参数过多（上限 %d 个）", MSH_MAX_ARGS);
                goto fail;
            }
            cmd->argv[cmd->argc++] = t->text;
            t->text = NULL;          /* 所有权移交给 pipeline */
            break;

        case TK_PIPE:
            if (cmd->argc == 0) {
                snprintf(err, errlen, "语法错误：'|' 前面缺少命令");
                goto fail;
            }
            if (pl->ncmds >= MSH_MAX_CMDS) {
                snprintf(err, errlen, "管道级数过多（上限 %d 级）", MSH_MAX_CMDS);
                goto fail;
            }
            cur++;
            pl->ncmds++;
            break;

        case TK_BG:
            if (k != tl.n - 1) {
                snprintf(err, errlen, "语法错误：'&' 只能出现在行尾");
                goto fail;
            }
            pl->background = 1;
            break;

        case TK_IN:
            if (k + 1 >= tl.n || tl.t[k + 1].type != TK_WORD) {
                snprintf(err, errlen, "语法错误：'<' 后面缺少文件名");
                goto fail;
            }
            k++;
            cmd->infile = tl.t[k].text;
            tl.t[k].text = NULL;
            break;

        case TK_OUT:
        case TK_APPEND:
            if (k + 1 >= tl.n || tl.t[k + 1].type != TK_WORD) {
                snprintf(err, errlen, "语法错误：'%s' 后面缺少文件名",
                         t->type == TK_OUT ? ">" : ">>");
                goto fail;
            }
            k++;
            cmd->outfile = tl.t[k].text;
            tl.t[k].text = NULL;
            cmd->out_append = (t->type == TK_APPEND);
            break;

        case TK_ERR2OUT:
            cmd->err_to_out = 1;
            break;

        case TK_SEMI:
            snprintf(err, errlen, "暂不支持 ';' 连接多条命令，请分行执行");
            goto fail;

        case TK_ERR2FILE:
            if (k + 1 >= tl.n || tl.t[k + 1].type != TK_WORD) {
                snprintf(err, errlen, "语法错误：'2>' 后面缺少文件名");
                goto fail;
            }
            k++;
            cmd->errfile = tl.t[k].text;
            tl.t[k].text = NULL;
            break;
        }
    }

    if (pl->cmds[pl->ncmds - 1].argc == 0) {
        snprintf(err, errlen, "语法错误：'|' 后面缺少命令");
        goto fail;
    }

    for (int i = 0; i < pl->ncmds; i++)
        pl->cmds[i].argv[pl->cmds[i].argc] = NULL;

    toklist_free(&tl);
    return 0;

fail:
    toklist_free(&tl);
    free_pipeline(pl);
    return -1;
}

void free_pipeline(pipeline_t *pl)
{
    for (int i = 0; i < pl->ncmds && i < MSH_MAX_CMDS; i++) {
        command_t *c = &pl->cmds[i];
        for (int j = 0; j < c->argc; j++) free(c->argv[j]);
        free(c->infile);
        free(c->outfile);
        free(c->errfile);
    }
    memset(pl, 0, sizeof *pl);
}