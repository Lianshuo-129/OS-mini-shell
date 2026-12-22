# OS-mini-shell

用 C 从零实现的 Linux 迷你 shell（命令行解释器），支持管道、重定向、前后台作业控制与交互式行编辑。不依赖 `readline` 等第三方库，只用 POSIX 系统调用。

```
msh:~/OS-mini-shell$ ls -l | grep msh > out.txt 2>&1
msh:~/OS-mini-shell$ sleep 100 &
[1] 24173
msh:~/OS-mini-shell$ jobs
[1]  Running    sleep 100 &
msh:~/OS-mini-shell$ fg
sleep 100 &
^C
msh:~/OS-mini-shell$
```

## 功能特性

| 类别 | 支持内容 |
|---|---|
| 执行 | 通过 `fork` + `execvp` 执行外部命令，按 `PATH` 查找 |
| 管道 | `a \| b \| c`，最多 32 级 |
| 重定向 | `> file`、`>> file`、`< file`、`2> file`、`2>&1` |
| 后台作业 | 行尾 `&`、`jobs`、`fg`、`bg`、`Ctrl-Z` 暂停后恢复 |
| 变量 | `$VAR`、`${VAR}`、`$?`、`$$`（单引号内不展开） |
| 引用 | 单引号字面量、双引号（允许 `$` 与 `\"` `\\` `\$`）、反斜杠转义 |
| 行编辑 | `←` `→`、`Home`/`End`、`Delete`、`↑` `↓` 历史、**`Tab` 路径补全**、`Ctrl-A/E/U/K/W/L/C/D` |
| 内建命令 | `cd` `pwd` `echo` `export` `unset` `env` `history` `jobs` `fg` `bg` `help` `exit` |
| 健壮性 | shell 免疫 `SIGINT`/`SIGTSTP`，`SIGCHLD` + `waitpid(WNOHANG)` 回收子进程，无僵尸 |

## 快速开始

环境要求：Linux / macOS / WSL，gcc（或 clang）与 make。

```bash
make            # 生成可执行文件 msh
./msh           # 启动
make clean      # 清理
```

Windows 用户（WSL）也可以直接双击项目里的 `启动MiniShell.bat` 自动编译并运行，`编译并测试.bat` 一步完成编译加跑测试，`2-查看状态.bat` 用来确认 WSL 是否正常。

## 运行测试

```bash
bash tests/run_tests.sh
```

脚本会把命令通过管道喂给 `msh`（非交互模式），逐项比对输出，覆盖词法、管道、重定向、内建命令、错误处理与后台作业共 24 项。

> 交互行为（`Ctrl-C`、`Ctrl-Z`、方向键）需要真实终端，无法用脚本测试，请手工验证：`sleep 100` 后按 `Ctrl-C`，shell 应存活；按 `Ctrl-Z` 后 `jobs` 应显示 `Stopped`。

## 架构

```
             ┌──────────────┐
  键盘 ─────▶│  lineedit.c  │  termios 原始模式，手写行编辑 + 历史
             └──────┬───────┘
                    │ 一行字符串
             ┌──────▼───────┐
             │  parser.c    │  词法（引号/转义/变量）→ 语法（管道/重定向/&）
             └──────┬───────┘
                    │ pipeline_t：commands[0..n] + background
             ┌──────▼───────┐
             │   exec.c     │  pipe → fork → dup2 → execvp
             └──────┬───────┘
                    │ 作业（进程组）
             ┌──────▼───────┐
             │   job.c      │  作业表、waitpid 回收、前后台切换
             └──────────────┘
```

| 文件 | 职责 |
|---|---|
| `include/shell.h` | 公共数据结构（`command_t` / `pipeline_t` / `job_t`）与接口声明 |
| `src/main.c` | REPL 主循环、全局状态、信号安装 |
| `src/parser.c` | 词法分析 + 语法分析，把一行文本变成 `pipeline_t` |
| `src/exec.c` | 建管道、fork、子进程重定向后 exec、前台等待 |
| `src/job.c` | 作业表维护、僵尸回收、前台作业等待 |
| `src/builtins.c` | 内建命令（含内建命令的重定向支持） |
| `src/lineedit.c` | 原始模式行编辑与历史记录 |
| `tests/run_tests.sh` | 自动化验收测试 |

## 关键设计

**1. 两层数据结构。** `pipeline_t` 表示一条完整命令行，内部包含 `command_t` 数组，每条 `command_t` 对应管道中的一段。因此 `ls -l | grep x > o 2>&1 &` 这种混合结构可以一次解析完成。

**2. 内建命令不走 fork。** `cd`、`exit`、`export` 修改的是 shell 自身状态，交给子进程执行等于白做。单条内建命令由 shell 直接执行；需要重定向时用「备份 fd → `dup2` → 执行 → 恢复」实现。

**3. 父进程必须关闭管道写端。** 读端只有在所有写端 fd 关闭后才会返回 EOF。父进程若保留一份写端，下游命令会永远阻塞。

**4. 进程组 + 终端控制。** 每条命令行对应一个进程组（`setpgid`），前台作业通过 `tcsetpgrp` 获得终端控制权。终端会把 `Ctrl-C` 产生的 `SIGINT` 只发给前台进程组，因此 shell 自身把 `SIGINT` 设为 `SIG_IGN` 不受影响，子进程继承时再恢复为 `SIG_DFL`。

**5. 异步回收防僵尸。** `SIGCHLD` 处理函数只置 `volatile sig_atomic_t` 标志（信号处理函数里不能调用 `printf`/`malloc` 这类非异步信号安全函数），真正的 `waitpid(-1, WNOHANG)` 放在主循环执行。

**6. 子进程用 `_exit` 而非 `exit`。** `exit` 会刷新 stdio 缓冲，导致父进程缓冲区内容被重复输出。

**7. 作业号复用最小空闲号。** 前台命令同样要进作业表（等待、回收都靠它），若用单调递增计数器发号，两次前台命令就把号吃到了 `[3]`。改为每次取最小的空闲正整数，作业结束后号立刻归还，`jobs` 的输出才和 bash 一样从 `[1]` 开始。

## 已知限制

以下特性**尚未实现**，遇到时请使用对应替代方式：

| 不支持 | 说明 / 替代 |
|---|---|
| `;`、`&&`、`\|\|` | 暂不支持多条命令连接，请分行执行（输入 `;` 会给出明确报错） |
| 通配符 `*` `?` | 未做 glob 展开，`ls *.c` 会把 `*.c` 原样传给 `ls`；请用 `ls \| grep '\.c$'` |
| `~` 展开 | `cd ~` 无效，请用 `cd $HOME` |
| Tab 补全其他内容 | 只补全文件名/目录名，不补全命令名与参数 |
| 命令替换 `$(...)`、`Here Doc` | 未实现 |
| 子 shell `( )`、函数、`alias` | 未实现 |

## 可拓展方向

- 命令名与参数的 Tab 补全（文件名补全已实现，见 `lineedit.c` 的 `complete_path`）
- `;` 与 `&&`、`||` 的命令列表支持
- `alias` 与内建 `type` 命令
- 通配符 glob 展开
- 作业控制完善：`disown`、`SIGHUP` 转发、`wait` 内建命令

## License

MIT