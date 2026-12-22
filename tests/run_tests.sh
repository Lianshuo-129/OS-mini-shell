#!/usr/bin/env bash
# tests/run_tests.sh -- Mini Shell 自动化验收测试
#
# 用法（在项目根目录）：
#   make && bash tests/run_tests.sh
#
# 原理：msh 在标准输入不是终端时会走"非交互模式"，逐行读取并执行，
#       所以可以把一段脚本喂给它，比对输出。
#       注意：Ctrl-C / Ctrl-Z / 方向键这类需要真实终端的行为，脚本测不了，见 README 的手工清单。

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MSH="$ROOT/msh"

if [ ! -x "$MSH" ]; then
    echo "找不到可执行文件 $MSH，请先在项目根目录执行 make"
    exit 1
fi

WORK=$(mktemp -d)
cd "$WORK" || exit 1
# shellcheck disable=SC2064
trap "cd /; rm -rf '$WORK'" EXIT

pass=0
fail=0

pass_line() { printf '\033[32m[PASS]\033[0m %s\n' "$1"; pass=$((pass + 1)); }

fail_line() {
    printf '\033[31m[FAIL]\033[0m %s\n' "$1"
    printf '       期望: %s\n' "$(printf '%q' "$2")"
    printf '       实际: %s\n' "$(printf '%q' "$3")"
    fail=$((fail + 1))
}

# check <用例名> <期望的完整输出>   （命令从标准输入的 heredoc 读入）
check() {
    local name=$1 want=$2 got
    got=$("$MSH" 2>&1)
    if [ "$got" = "$want" ]; then pass_line "$name"; else fail_line "$name" "$want" "$got"; fi
}

# check_grep <用例名> <输出里应包含的子串>
check_grep() {
    local name=$1 pat=$2 got
    got=$("$MSH" 2>&1)
    if printf '%s' "$got" | grep -q -- "$pat"; then
        pass_line "$name"
    else
        fail_line "$name" "包含: $pat" "$got"
    fi
}

echo "== 词法与变量展开 =="

check "echo 基本输出" "hello" <<'EOF'
echo hello
EOF

check "echo 多参数" "a b c" <<'EOF'
echo a b c
EOF

check "双引号保留连续空格" "a  b" <<'EOF'
echo "a  b"
EOF

check "单引号内不展开变量" 'a $HOME' <<'EOF'
echo 'a $HOME'
EOF

check "反斜杠转义空格" "a b" <<'EOF'
echo a\ b
EOF

check "未定义变量展开为空" "" <<'EOF'
echo $NO_SUCH_VAR_12345
EOF

check "\$? 返回上一条命令的退出码" "1" <<'EOF'
false
echo $?
EOF

check "未知命令退出码为 127" "127" <<'EOF'
this_command_does_not_exist 2>/dev/null
echo $?
EOF

echo "== 管道 =="

check "单级管道" "3" <<'EOF'
printf 'a\nb\nc\n' | wc -l
EOF

check "三级管道 + EOF 正确传播" "1" <<'EOF'
printf '3\n1\n2\n' | cat | sort | head -1
EOF

check "管道 + 重定向组合" "123" <<'EOF'
echo "123 456" | cut -d' ' -f1 > p.txt
cat < p.txt
EOF

echo "== 重定向 =="

check "输出重定向 >" "hi" <<'EOF'
echo hi > out.txt
cat < out.txt
EOF

check "追加重定向 >>" "1
2" <<'EOF'
echo 1 > ap.txt
echo 2 >> ap.txt
cat ap.txt
EOF

check "错误重定向 2> 静默" "" <<'EOF'
ls /definitely_not_exist 2>/dev/null
EOF

check "2>&1 合并后进管道" "1" <<'EOF'
ls /definitely_not_exist 2>&1 | wc -l
EOF

echo "== 内建命令 =="

check "cd 改变当前目录且 pwd 生效" "/tmp" <<'EOF'
cd /tmp
pwd
EOF

check "cd 失败保留原目录" "$HOME" <<'EOF'
cd $HOME
cd /definitely_not_exist 2>/dev/null
pwd
EOF

check_grep "help 输出功能列表" "作业控制\|后台作业\|重定向" <<'EOF'
help
EOF

check_grep "history 记录历史命令" "echo first\|echo second" <<'EOF'
echo first
echo second
history
EOF

echo "== 错误处理 =="

check "管道缺右命令报错且不崩溃" "msh: 语法错误：'|' 后面缺少命令
alive" <<'EOF'
ls |
echo alive
EOF

check "引号未闭合报错且不崩溃" "msh: 语法错误：引号未闭合
alive" <<'EOF'
echo "abc
echo alive
EOF

check "重定向缺文件名报错" "msh: 语法错误：'>' 后面缺少文件名
alive" <<'EOF'
echo hi >
echo alive
EOF

echo "== 后台作业 =="

check_grep "& 启动后台作业并显示 Running" "Running" <<'EOF'
sleep 2 &
jobs
EOF

# exit N 应把退出码传给调用者（脚本测不到交互式行为，这里只测退出码）
"$MSH" >/dev/null 2>&1 <<'EOF'
exit 42
EOF
rc=$?
if [ "$rc" -eq 42 ]; then
    pass_line "exit N 传递退出码"
else
    fail_line "exit N 传递退出码" "42" "$rc"
fi

echo
echo "---------------------------------------"
printf '通过 %d 项，失败 %d 项\n' "$pass" "$fail"
[ "$fail" -eq 0 ] && echo "全部通过" || echo "有失败用例，请把上面的 FAIL 行完整贴出来"
exit $((fail > 0 ? 1 : 0))