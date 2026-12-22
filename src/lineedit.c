/* lineedit.c -- 终端行编辑 + 历史记录
 *
 * 原理：终端默认处于"规范模式"(ICANON)，输入要等回车才交给程序，退格/方向键都被内核吃掉。
 * 想自己处理按键，必须用 tcsetattr 关掉 ICANON/ECHO/ISIG 进入"原始模式"(raw mode)，
 * 自己回显、自己解析 ESC [ A/B/C/D 这些转义序列 —— bash 的 readline 就是这么做的。
 *
 * 退出程序或启动子进程前一定要恢复终端属性，否则终端会"坏掉"（看不到输入）。
 */
#include "shell.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

static char          *g_hist[MSH_HIST_MAX];
static int            g_hist_n = 0;
static struct termios g_saved;
static int            g_raw = 0;

/* ---------------- 历史记录 ---------------- */
void history_add(const char *line)
{
    if (!line || !*line) return;
    if (g_hist_n > 0 && strcmp(g_hist[g_hist_n - 1], line) == 0) return; /* 连续重复不记 */

    if (g_hist_n == MSH_HIST_MAX) {
        free(g_hist[0]);
        memmove(g_hist, g_hist + 1, sizeof g_hist[0] * (MSH_HIST_MAX - 1));
        g_hist_n--;
    }
    g_hist[g_hist_n++] = strdup(line);
}

const char *history_get(int i)
{
    return (i >= 0 && i < g_hist_n) ? g_hist[i] : NULL;
}

int history_count(void) { return g_hist_n; }

/* ---------------- 终端模式切换 ---------------- */
static void term_raw(void)
{
    struct termios t;

    if (g_raw || !g_interactive) return;
    if (tcgetattr(STDIN_FILENO, &g_saved) < 0) return;

    t = g_saved;
    t.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG); /* 自回显、按字节交付、Ctrl-C 不产生信号 */
    t.c_iflag &= ~(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
    t.c_cc[VMIN] = 1;   /* 至少 1 字节才返回 */
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSADRAIN, &t);
    g_raw = 1;
}

static void term_cooked(void)
{
    if (!g_raw) return;
    tcsetattr(STDIN_FILENO, TCSADRAIN, &g_saved);
    g_raw = 0;
}

/* ---------------- 输出小工具 ---------------- */
static void put(const char *s)
{
    if (s && *s) {
        ssize_t r = write(STDOUT_FILENO, s, strlen(s));
        (void)r;
    }
}

/* ---------------- 编辑缓冲 ---------------- */
struct ed {
    const char *prompt;
    char        buf[MSH_LINE_MAX];
    int         len;
    int         pos;   /* 光标位置 */
};

static void ed_redraw(const struct ed *e)
{
    char tmp[32];
    int  back = e->len - e->pos;

    put("\r");
    put(e->prompt);
    if (e->len > 0) {
        ssize_t r = write(STDOUT_FILENO, e->buf, (size_t)e->len);
        (void)r;
    }
    put("\033[K");                       /* 清掉本行剩余字符 */
    if (back > 0) {
        snprintf(tmp, sizeof tmp, "\033[%dD", back);
        put(tmp);
    }
}

static void ed_set(struct ed *e, const char *s)
{
    size_t n = strlen(s);
    if (n > MSH_LINE_MAX - 1) n = MSH_LINE_MAX - 1;
    memcpy(e->buf, s, n);
    e->buf[n] = '\0';
    e->len = e->pos = (int)n;
    ed_redraw(e);
}

static void ed_insert(struct ed *e, char c)
{
    if (e->len >= MSH_LINE_MAX - 1) return;
    memmove(e->buf + e->pos + 1, e->buf + e->pos, (size_t)(e->len - e->pos));
    e->buf[e->pos++] = c;
    e->len++;
    e->buf[e->len] = '\0';
    ed_redraw(e);
}

static void ed_backspace(struct ed *e)
{
    if (e->pos == 0) return;
    memmove(e->buf + e->pos - 1, e->buf + e->pos, (size_t)(e->len - e->pos));
    e->pos--;
    e->len--;
    e->buf[e->len] = '\0';
    ed_redraw(e);
}

static void ed_delete(struct ed *e)
{
    if (e->pos >= e->len) return;
    memmove(e->buf + e->pos, e->buf + e->pos + 1, (size_t)(e->len - e->pos - 1));
    e->len--;
    e->buf[e->len] = '\0';
    ed_redraw(e);
}

/* ---------------- 历史上下翻 ---------------- */
static void hist_prev(struct ed *e, int *hpos, char **saved)
{
    if (*hpos <= 0) return;
    if (*hpos == g_hist_n) {                 /* 第一次按 ↑，先把当前输入存起来 */
        free(*saved);
        *saved = strdup(e->buf);
    }
    (*hpos)--;
    ed_set(e, g_hist[*hpos]);
}

static void hist_next(struct ed *e, int *hpos, char **saved)
{
    if (*hpos >= g_hist_n) return;
    (*hpos)++;
    if (*hpos == g_hist_n) {
        ed_set(e, *saved ? *saved : "");
        free(*saved);
        *saved = NULL;
    } else {
        ed_set(e, g_hist[*hpos]);
    }
}

/* ---------------- Tab 补全 ---------------- */
/* Tab 补全的本质：取出光标前正在输入的"词"，把它拆成 目录 和 前缀，
 * 用 opendir/readdir 列出目录里以该前缀开头的所有条目：
 *   0 个  -> 响铃
 *   1 个  -> 直接补完，目录再补一个 '/'
 *   多个  -> 补到公共前缀；没有公共前缀就把候选列在下面，再重画当前行
 */
#define CAND_MAX 256

static int word_start(const struct ed *e)
{
    int i = e->pos;
    while (i > 0 && e->buf[i - 1] != ' ' && e->buf[i - 1] != '\t') i--;
    return i;
}

static void ed_insert_str(struct ed *e, const char *s)
{
    size_t n = strlen(s);

    if (n == 0) return;
    if (e->len + (int)n >= MSH_LINE_MAX) n = (size_t)(MSH_LINE_MAX - 1 - e->len);
    if (n == 0) return;

    memmove(e->buf + e->pos + n, e->buf + e->pos, (size_t)(e->len - e->pos));
    memcpy(e->buf + e->pos, s, n);
    e->pos += (int)n;
    e->len += (int)n;
    e->buf[e->len] = '\0';
    ed_redraw(e);
}

static void complete_path(struct ed *e)
{
    int           ws = word_start(e);
    char          word[MSH_LINE_MAX], dir[MSH_LINE_MAX], base[MSH_LINE_MAX];
    char          full[MSH_LINE_MAX];
    char         *slash, *cand[CAND_MAX];
    size_t        wl = (size_t)(e->pos - ws), bl, common_len;
    DIR          *d;
    struct dirent *de;
    struct stat    st;
    int           nc = 0;

    if (wl == 0 || wl >= sizeof word) {   /* 行首直接按 Tab，不处理 */
        put("\a");
        return;
    }
    memcpy(word, e->buf + ws, wl);
    word[wl] = '\0';

    /* 含 '/' 时最后一段是前缀，前面的部分是目录 */
    slash = strrchr(word, '/');
    if (slash) {
        size_t dl = (size_t)(slash - word) + 1;
        memcpy(dir, word, dl);
        dir[dl] = '\0';
        strncpy(base, slash + 1, sizeof base - 1);
        base[sizeof base - 1] = '\0';
    } else {
        strcpy(dir, ".");
        strncpy(base, word, sizeof base - 1);
        base[sizeof base - 1] = '\0';
    }

    d = opendir(dir);
    if (!d) {
        put("\a");
        return;
    }
    bl = strlen(base);
    while ((de = readdir(d)) != NULL && nc < CAND_MAX) {
        if (de->d_name[0] == '.' && base[0] != '.') continue;  /* 隐藏文件不提示 */
        if (strncmp(de->d_name, base, bl) != 0) continue;
        cand[nc] = strdup(de->d_name);
        if (!cand[nc]) break;
        nc++;
    }
    closedir(d);

    if (nc == 0) {
        put("\a");
        return;
    }

    if (nc == 1) {                        /* 唯一候选：补完 */
        snprintf(full, sizeof full, "%s/%s", dir, cand[0]);
        ed_insert_str(e, cand[0] + bl);
        ed_insert_str(e, (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) ? "/" : " ");
    } else {                              /* 多个候选：先补公共前缀 */
        common_len = strlen(cand[0]);
        for (int i = 1; i < nc; i++) {
            size_t k = 0;
            while (k < common_len && cand[i][k] == cand[0][k]) k++;
            common_len = k;
        }
        if (common_len > bl) {
            char add[MSH_LINE_MAX];
            size_t n = common_len - bl;
            if (n >= sizeof add) n = sizeof add - 1;
            memcpy(add, cand[0] + bl, n);
            add[n] = '\0';
            ed_insert_str(e, add);
        } else {
            put("\r\n");
            for (int i = 0; i < nc; i++) {
                put(cand[i]);
                put("  ");
            }
            put("\r\n");
            ed_redraw(e);
        }
    }
    for (int i = 0; i < nc; i++) free(cand[i]);
}

/* ---------------- 主入口 ---------------- */
char *read_line_edit(const char *prompt)
{
    struct ed e;
    char     *saved = NULL;
    int       hpos;

    memset(&e, 0, sizeof e);
    e.prompt = prompt ? prompt : "";

    /* 非交互（脚本 / 管道输入）：老老实实按行读，方便自动化测试 */
    if (!g_interactive) {
        int c, n = 0;
        while ((c = getchar()) != EOF && c != '\n') {
            if (n < MSH_LINE_MAX - 1) e.buf[n++] = (char)c;
        }
        if (c == EOF && n == 0) return NULL;
        if (n > 0 && e.buf[n - 1] == '\r') n--;
        e.buf[n] = '\0';
        return strdup(e.buf);
    }

    hpos = g_hist_n;
    term_raw();
    put(e.prompt);

    for (;;) {
        unsigned char c;
        ssize_t       r = read(STDIN_FILENO, &c, 1);

        if (r == 0) {                    /* 标准输入 EOF */
            term_cooked();
            put("\n");
            return NULL;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            term_cooked();
            return NULL;
        }

        if (c == '\r' || c == '\n') {    /* 回车：一行结束 */
            put("\r\n");
            break;
        }
        if (c == 4) {                    /* Ctrl-D */
            if (e.len == 0) {
                term_cooked();
                put("\n");
                return NULL;
            }
            ed_delete(&e);
            continue;
        }
        if (c == 3) {                    /* Ctrl-C：放弃当前行 */
            put("^C\r\n");
            e.len = e.pos = 0;
            e.buf[0] = '\0';
            hpos = g_hist_n;
            put(e.prompt);
            continue;
        }
        if (c == 1) { e.pos = 0; ed_redraw(&e); continue; }           /* Ctrl-A */
        if (c == 5) { e.pos = e.len; ed_redraw(&e); continue; }        /* Ctrl-E */
        if (c == 11) { e.len = e.pos; e.buf[e.len] = '\0'; ed_redraw(&e); continue; } /* Ctrl-K */
        if (c == 21) {                                                 /* Ctrl-U */
            if (e.pos > 0) {
                memmove(e.buf, e.buf + e.pos, (size_t)(e.len - e.pos));
                e.len -= e.pos;
                e.pos = 0;
                e.buf[e.len] = '\0';
                ed_redraw(&e);
            }
            continue;
        }
        if (c == 23) {                                                 /* Ctrl-W：删一个单词 */
            int p = e.pos;
            while (p > 0 && e.buf[p - 1] == ' ') p--;
            while (p > 0 && e.buf[p - 1] != ' ') p--;
            if (p < e.pos) {
                memmove(e.buf + p, e.buf + e.pos, (size_t)(e.len - e.pos));
                e.len -= e.pos - p;
                e.pos = p;
                e.buf[e.len] = '\0';
                ed_redraw(&e);
            }
            continue;
        }
        if (c == 12) { put("\033[2J\033[H"); ed_redraw(&e); continue; } /* Ctrl-L 清屏 */
        if (c == 9) { complete_path(&e); continue; }                    /* Tab 补全 */
        if (c == 127 || c == 8) { ed_backspace(&e); continue; }         /* 退格 */

        if (c == 27) {                    /* ESC 转义序列 */
            unsigned char s1 = 0, s2 = 0;
            char          params[8];
            int           pn = 0, got = 0;

            if (read(STDIN_FILENO, &s1, 1) != 1) continue;
            if (s1 != '[' && s1 != 'O') continue;
            for (;;) {
                unsigned char ch;
                if (read(STDIN_FILENO, &ch, 1) != 1) break;
                if (ch >= '0' && ch <= '9' && pn < (int)sizeof params - 1) {
                    params[pn++] = (char)ch;
                    continue;
                }
                s2 = ch;
                got = 1;
                break;
            }
            params[pn] = '\0';
            if (!got) continue;

            if (s2 == 'A') hist_prev(&e, &hpos, &saved);               /* ↑ */
            else if (s2 == 'B') hist_next(&e, &hpos, &saved);          /* ↓ */
            else if (s2 == 'C') {                                      /* → */
                if (e.pos < e.len) { e.pos++; ed_redraw(&e); }
            } else if (s2 == 'D') {                                    /* ← */
                if (e.pos > 0) { e.pos--; ed_redraw(&e); }
            } else if (s2 == 'H' || (s2 == '~' && (strcmp(params, "1") == 0 || strcmp(params, "7") == 0))) {
                e.pos = 0;                                             /* Home */
                ed_redraw(&e);
            } else if (s2 == 'F' || (s2 == '~' && (strcmp(params, "4") == 0 || strcmp(params, "8") == 0))) {
                e.pos = e.len;                                         /* End */
                ed_redraw(&e);
            } else if (s2 == '~' && strcmp(params, "3") == 0) {
                ed_delete(&e);                                         /* Delete */
            }
            continue;
        }

        if (c >= 32) ed_insert(&e, (char)c);   /* 普通可见字符 */
    }

    term_cooked();
    free(saved);
    e.buf[e.len] = '\0';
    return strdup(e.buf);
}