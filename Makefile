# Mini Shell 构建脚本
# 用法：
#   make          编译出 ./msh
#   make run      编译并运行
#   make clean    清理
#
# 注意：本项目依赖 POSIX（fork/execvp/termios/进程组），只能在 Linux / macOS / WSL 下编译运行，
#       Windows 原生 MinGW 无法编译（没有 termios 和作业控制）。

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Wno-unused-parameter -O2 -g \
           -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Iinclude
LDFLAGS ?=

TARGET  := msh
SRCS    := src/main.c src/parser.c src/exec.c src/builtins.c src/job.c src/lineedit.c
OBJS    := $(SRCS:.c=.o)

.PHONY: all run clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

%.o: %.c include/shell.h
	$(CC) $(CFLAGS) -c -o $@ $<

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(OBJS) $(TARGET)