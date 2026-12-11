# 并行图像处理系统 —— 构建脚本
#
# 目标平台：Linux（gcc / glibc），课程要求的核心实现语言为 C。
# 在 Windows 上可用便携版 Cygwin 编译验证（见 scripts/cygbuild.sh）。
#
# 常用命令：
#   make            构建全部可执行文件到 build/bin
#   make test       运行单元测试（文件系统 / 图像 / 进程通信）
#   make e2e        运行端到端测试（需要先 make）
#   make clean      清理构建产物

CC       ?= gcc
CFLAGS   ?= -std=c11 -O2 -g -Wall -Wextra -Wno-unused-parameter -pthread
CPPFLAGS += -Iinclude -D_GNU_SOURCE
LDFLAGS  ?= -pthread
LDLIBS   ?=
LDLIBS   += -lpng -ljpeg

# Homebrew may keep jpeg-turbo outside the compiler's default search paths.
ifeq ($(shell uname -s),Darwin)
BREW_PREFIX := $(shell brew --prefix 2>/dev/null)
ifneq ($(BREW_PREFIX),)
CPPFLAGS += -I$(BREW_PREFIX)/opt/libpng/include -I$(BREW_PREFIX)/opt/jpeg-turbo/include
LDFLAGS  += -L$(BREW_PREFIX)/opt/libpng/lib -L$(BREW_PREFIX)/opt/jpeg-turbo/lib
endif
endif

BUILD := build
OBJ   := $(BUILD)/obj
BIN   := $(BUILD)/bin

LIB_SRCS := $(wildcard src/common/*.c) \
            $(wildcard src/fs/*.c) \
            $(wildcard src/image/*.c) \
            $(wildcard src/core/*.c) \
            $(wildcard src/net/*.c)
LIB_OBJS := $(patsubst %.c,$(OBJ)/%.o,$(LIB_SRCS))
LIB      := $(BUILD)/liboslab.a

TOOLS := mkfs fsck imgtool serial_ref backup bench_cache
BINS  := server client $(TOOLS)

UNIT_TESTS := test_fs test_image test_ipc test_recovery

.PHONY: all clean test e2e unit dirs web-test timeline-test bench-schedule

all: dirs $(LIB) $(addprefix $(BIN)/,$(BINS)) $(addprefix $(BIN)/,$(UNIT_TESTS))

web-test:
	node --test tests/test_tile_view.js tests/test_timeline_view.js tests/test_filesystem_view.js tests/test_queue_view.js tests/test_fs_overview.js tests/test_fs_overview_page.js tests/test_app_async.js tests/test_fs_workspace.js

timeline-test: all
	node tests/check_timeline.js

dirs:
	@mkdir -p $(OBJ) $(BIN)

$(OBJ)/%.o: %.c | dirs
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(LIB): $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(BIN)/%: tools/%.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/server: src/server/main.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/client: src/client/client.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/test_fs: tests/test_fs.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/test_image: tests/test_image.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/test_ipc: tests/test_ipc.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

$(BIN)/test_recovery: tests/test_recovery.c $(LIB) | dirs
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LIB) $(LDFLAGS) $(LDLIBS) -o $@

unit: $(addprefix $(BIN)/,$(UNIT_TESTS))
	@echo "===== 单元测试 ====="
	@mkdir -p $(BUILD)/test_tmp
	@$(BIN)/test_fs $(BUILD)/test_tmp
	@$(BIN)/test_image $(BUILD)/test_tmp
	@$(BIN)/test_ipc $(BUILD)/test_tmp
	@$(BIN)/test_recovery $(BUILD)/test_tmp

test: unit

e2e: all
	@bash tests/run_e2e.sh

bench-schedule: $(addprefix $(BIN)/,server client imgtool)
	@python3 tests/bench_schedule.py

clean:
	rm -rf $(BUILD)
