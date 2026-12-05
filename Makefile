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

all: $(DAEMON)          # 默认目标必须最先声明（否则 make 只构建首个规则）

# 编译次数（「关于…」窗口显示）：build-number.txt → src/buildno_gen.h。
# install.sh pack/pack-deb 每次打包前递增 build-number.txt，头文件内容
# 随之变化 → main.o/settings.o 重编 → 二进制带上新计数。内容未变不重写。
BUILDNO := $(shell cat build-number.txt 2>/dev/null || echo 1)

src/buildno_gen.h: build-number.txt
	@printf '/* 由 Makefile 生成：编译次数（勿手改，来源 build-number.txt） */\n#define MKC_BUILD_NO %s\n#define MKC_BUILD_S "%s"\n' '$(BUILDNO)' '$(BUILDNO)' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(BIN):
	@mkdir -p $(BIN)

$(BIN)/%.o: src/%.c src/mkc.h | $(BIN)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN)/main.o: src/buildno_gen.h
$(BIN)/settings.o: src/buildno_gen.h

# 头文件依赖：IO 层源文件都包含 mkcio.h（缺失会导致改头文件后不重编）
$(IO_OBJ): src/mkcio.h

$(DAEMON): $(CORE_OBJ) $(IO_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TESTS): $(BIN)/tests.o $(filter-out $(BIN)/main.o,$(CORE_OBJ)) | $(BIN)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BIN)/tests.o: src/tests.c src/mkc.h | $(BIN)
	$(CC) $(CFLAGS) -c $< -o $@

test: $(TESTS)
	$(TESTS)

# 手动递增编译次数（发布前执行一次：make buildno && make）——
# 头文件内容随之变化 → main.o/settings.o 重编 → 二进制带上新计数；
# 之后 pack / pack-deb 共用同一二进制，保证 installer 与 deb 一致
buildno:
	@n=$$(cat build-number.txt 2>/dev/null || echo 1); \
	 n=$$((n + 1)); \
	 echo "$$n" > build-number.txt; \
	 echo "编译次数 → $$n"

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

.PHONY: all test buildno check icons install installer clean
