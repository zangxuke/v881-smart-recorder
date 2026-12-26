# ============================================================================
#  cx_tts_file —— 文本文件 -> AMR 语音文件 (纯软件, 无硬件依赖)
#
#  常用:
#      make            # 编出 build/cx_tts_txt_test / amr_probe / wav2amr
#      make test       # 跑端到端自测 (run_test.sh)
#      make lib        # 出静态库/动态库 (lib/)
#      make dist       # 打交付包 (源码)
#      make clean
#
#  依赖: gcc/clang (C99), 系统 iconv (glibc 自带), 无第三方库.
#        语音合成用外部引擎: edge-tts (推荐, 中文能听懂, 要联网) 或 espeak-ng
#        (纯离线, 机械音). 都没有时用内置假引擎.
#
#      make edge-check  # 检查 edge 这条路通不通
#      make samples     # 重新生成 samples/audio 下的示例音频
# ============================================================================

CC      ?= gcc
AR      ?= ar
# -D_DEFAULT_SOURCE: 打开 fseeko/ftello 等声明
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99 -D_DEFAULT_SOURCE
LDFLAGS ?=
LDLIBS  ?= -lm

BUILD   = build
LIBDIR  = lib
OBJ     = $(BUILD)

VERSION := $(shell sed -n 's/.*CX_TTSF_VERSION[[:space:]]*"\([^"]*\)".*/\1/p' cx_tts_file.h)

TWAMR_SRC_DIR = third_party/libtwamr
TWAMR_SRCS    = $(wildcard $(TWAMR_SRC_DIR)/*.c)
TWAMR_OBJS    = $(patsubst $(TWAMR_SRC_DIR)/%.c,$(OBJ)/twamr/%.o,$(TWAMR_SRCS))

CORE_SRCS = cx_tts_file.c cx_tts_engine.c cx_amr_enc.c
CORE_OBJS = $(OBJ)/cx_tts_file.o $(OBJ)/cx_tts_engine.o $(OBJ)/cx_amr_enc.o

INCS  = -I. -I$(TWAMR_SRC_DIR)
WARN  = -Wall -Wextra -Wno-unused-parameter

.PHONY: all lib tools test clean dist info twamr engine edge-check edge-setup samples

all: tools

tools: $(OBJ)/cx_tts_txt_test $(OBJ)/amr_probe $(OBJ)/wav2amr

# ---------------------------------------------------------------- 库对象
$(OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCS) -c $< -o $@

# 工具源码在 tools/ 下, 单独一条规则 (通用规则只找当前目录)
$(OBJ)/amr_probe.o: tools/amr_probe.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCS) -c $< -o $@

$(OBJ)/%.o: tools/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(WARN) $(INCS) -c $< -o $@

# ---------------------------------------------------------------- libtwamr
twamr: $(OBJ)/libtwamr.a

$(OBJ)/libtwamr.a: $(TWAMR_OBJS)
	@mkdir -p $(OBJ)
	$(AR) rcs $@ $(TWAMR_OBJS)

# 3GPP 参考代码, 老式 C, 屏蔽告警
$(OBJ)/twamr/%.o: $(TWAMR_SRC_DIR)/%.c
	@mkdir -p $(OBJ)/twamr
	$(CC) -O2 -w -std=gnu89 -I$(TWAMR_SRC_DIR) -c $< -o $@

# ---------------------------------------------------------------- 工具
$(OBJ)/cx_tts_txt_test: $(OBJ)/cx_tts_txt_test.o $(CORE_OBJS) $(OBJ)/libtwamr.a
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LDLIBS)

$(OBJ)/amr_probe: $(OBJ)/amr_probe.o $(OBJ)/libtwamr.a
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ -lm

# 独立小工具: 任意 wav(8k/16k, 8/16bit) -> amr, 复用 cx_amr_enc
$(OBJ)/wav2amr: $(OBJ)/wav2amr.o $(OBJ)/cx_amr_enc.o $(OBJ)/libtwamr.a
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ -lm

# ---------------------------------------------------------------- 库
lib: $(LIBDIR)/libcx_ttsfile.a $(LIBDIR)/libcx_ttsfile.so.$(VERSION)

$(LIBDIR)/libcx_ttsfile.a: $(CORE_OBJS) $(OBJ)/libtwamr.a
	@mkdir -p $(LIBDIR)
	@rm -f $@
	$(AR) rcs $@ $(CORE_OBJS) $(TWAMR_OBJS)

$(LIBDIR)/libcx_ttsfile.so.$(VERSION): $(CORE_SRCS)
	@mkdir -p $(LIBDIR)
	$(CC) $(CFLAGS) $(WARN) $(INCS) -fPIC -shared \
		-DCX_TTSF_BUILD_SHARED -fvisibility=hidden \
		-Wl,-soname,libcx_ttsfile.so.1 \
		-o $@ $(CORE_SRCS) $(TWAMR_SRCS) $(LDLIBS)
	@ln -sf libcx_ttsfile.so.$(VERSION) $(LIBDIR)/libcx_ttsfile.so.1
	@ln -sf libcx_ttsfile.so.1 $(LIBDIR)/libcx_ttsfile.so

# ---------------------------------------------------------------- 自测
# 用 bash 显式调用: 共享目录拷过来常常没有 x 位
test: tools
	@bash run_test.sh

# ---------------------------------------------------------------- 无 root 装引擎
# 把 espeak-ng 解到 ~/opt/espeak-ng, 再用 --engine 指过去。
# 先 tr -d '\r': 共享目录/Windows 编辑器常把脚本转成 CRLF, dash 会报
# "set: Illegal option -", 拷到 build/ 里去掉 CR 再执行就免疫。
engine:
	@mkdir -p $(BUILD)
	@tr -d '\r' < tools/install_espeak_local.sh > $(BUILD)/install_espeak.sh
	@sh $(BUILD)/install_espeak.sh

# 检查 edge 这条路通不通 (python3 + edge-tts + mp3 解码器)
edge-check:
	@[ -x .venv/bin/python ] && P=.venv/bin/python || P=python3; \
	 $$P tools/edge_tts_bridge.py --probe && echo "edge 可用 ($$P)"

# 一次装好 edge-tts: 建 .venv 再 pip install, 绕开 PEP 668 (不用 root)
edge-setup:
	@mkdir -p $(BUILD)
	@tr -d '\r' < tools/setup_edge.sh > $(BUILD)/setup_edge.sh
	@bash $(BUILD)/setup_edge.sh

# 用本库自己重生成 samples/audio 下那批示例音频
samples: tools
	@mkdir -p $(BUILD)
	@tr -d '\r' < tools/gen_samples.sh > $(BUILD)/gen_samples.sh
	@bash $(BUILD)/gen_samples.sh

# ---------------------------------------------------------------- 交付包
dist: clean
	@mkdir -p $(BUILD)/dist/cx_tts_file-$(VERSION)
	@cp cx_tts_file.h cx_tts_file.c cx_tts_engine.h cx_tts_engine.c \
		cx_amr_enc.h cx_amr_enc.c readme.md \
		$(BUILD)/dist/cx_tts_file-$(VERSION)/
	@cp -r tools $(BUILD)/dist/cx_tts_file-$(VERSION)/
	@cp Makefile cx_tts_txt_test.c run_test.sh $(BUILD)/dist/cx_tts_file-$(VERSION)/
	@cp -r samples $(BUILD)/dist/cx_tts_file-$(VERSION)/ 2>/dev/null || true
	@cd $(BUILD)/dist && tar czf cx_tts_file-$(VERSION).tar.gz cx_tts_file-$(VERSION)
	@echo "交付包: $(BUILD)/dist/cx_tts_file-$(VERSION).tar.gz"
	@echo "集成只需 cx_tts_file.h/.c + cx_tts_engine.h/.c + cx_amr_enc.h/.c + libtwamr"

# ---------------------------------------------------------------- 其它
info:
	@echo "CC        = $(CC)"
	@echo "VERSION   = $(VERSION)"
	@echo "TWAMR_SRC = $(words $(TWAMR_SRCS)) 个 .c"
	@echo "edge      = $(shell [ -x .venv/bin/python ] && .venv/bin/python tools/edge_tts_bridge.py --probe >/dev/null 2>&1 && echo '可用(推荐)' || echo '不可用 -> 中文听不清; 跑 make edge-setup')"
	@echo "espeak    = $(shell command -v espeak-ng 2>/dev/null || echo '未安装')"

clean:
	@rm -rf $(BUILD) $(LIBDIR)
	@echo "clean done"
