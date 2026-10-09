# MouseKeyControl (Linux/deepin) — 纯 C11，零第三方依赖
#
#   make          编译守护进程 bin/mousekeycontrold
#   make test     编译并运行纯逻辑单元测试（无 /dev 依赖，容器可用）
#   make check    运行环境自检（输入设备 / uinput / 总线 / 托盘宿主）
#   make icons    从 ../assets 生成多尺寸主题图标（需 ImageMagick）
#   make install    安装二进制 + 图标 + 自启动
#   make installer  生成自包含安装包（新电脑只需复制这一个文件）

CC      ?= gcc
CFLAGS  ?= -O2 -std=c11 -Wall -Wextra -Wshadow -D_DEFAULT_SOURCE
LDFLAGS ?=
LDLIBS   = -lm -ldl

SRC_CORE = src/util.c src/log.c src/config.c src/engine.c
SRC_IO   = src/evdev.c src/uinput.c src/tray.c src/settings.c src/xstate.c src/main.c

BIN      = bin
DAEMON   = $(BIN)/mousekeycontrold
TESTS    = $(BIN)/mkc-tests

CORE_OBJ = $(patsubst src/%.c,$(BIN)/%.o,$(SRC_CORE))
IO_OBJ   = $(patsubst src/%.c,$(BIN)/%.o,$(SRC_IO))

all: $(DAEMON)

$(BIN):
	@mkdir -p $(BIN)

$(BIN)/%.o: src/%.c src/mkc.h | $(BIN)
	$(CC) $(CFLAGS) -c $< -o $@

$(DAEMON): $(CORE_OBJ) $(IO_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TESTS): $(BIN)/tests.o $(filter-out $(BIN)/main.o,$(CORE_OBJ)) | $(BIN)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BIN)/tests.o: src/tests.c src/mkc.h | $(BIN)
	$(CC) $(CFLAGS) -c $< -o $@

test: $(TESTS)
	$(TESTS)

$(BIN)/inject-check: tools/inject-check.c $(filter-out $(BIN)/main.o,$(CORE_OBJ)) $(BIN)/uinput.o | $(BIN)
	$(CC) $(CFLAGS) -I src -o $@ $^ -lm -ldl

check: $(DAEMON) $(BIN)/inject-check
	$(DAEMON) --check
	@echo
	@echo "== 指针注入链路实机验证（指针会短暂移动） =="
	$(BIN)/inject-check

icons:
	bash tools/install.sh icons

install: $(DAEMON)
	bash tools/install.sh

installer: $(DAEMON)
	bash tools/install.sh pack

clean:
	rm -rf $(BIN)

.PHONY: all test check icons install installer clean
