# ============================================================================
#  cx_sip —— SIP 语音/视频通话封装 (基于 baresip)
#
#  常用:
#      make deps       # 查 baresip 装没装、模块在不在
#      make            # 编出 build/cx_sip_test
#      make lib        # 出静态库/动态库 (lib/)
#      make clean
#
#  依赖:
#      baresip 4.x (libre 已含 rem + baresip core) + 运行时模块 alsa/avcodec/v4l2/x11
#      没装的话先跑:  bash scripts/build_baresip.sh
#
#  指定安装位置:
#      make BARESIP_PREFIX=~/opt/baresip
# ============================================================================

CC      ?= gcc
AR      ?= ar
BARESIP_PREFIX ?= /usr/local

CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu99
# baresip 4.x: baresip.h 在 include/, re.h 在 include/re/ (baresip.h 自己不 include re.h)
CFLAGS  += -D_DEFAULT_SOURCE -D_GNU_SOURCE -I$(BARESIP_PREFIX)/include -I$(BARESIP_PREFIX)/include/re
# 模块目录在编译期写死: baresip 的 module_load(path,..) 传 NULL 只会拼出 "/xxx.so",
# 它自己不会去读配置文件里的 module_path, 所以必须由我们给出绝对路径
CFLAGS  += -DCX_SIP_MODULE_PATH='"$(BARESIP_PREFIX)/lib/baresip/modules"'
LDFLAGS += -L$(BARESIP_PREFIX)/lib -Wl,-rpath,$(BARESIP_PREFIX)/lib
# re 4.x 起 librem 已并入 libre, 不再需要 -lrem
LDLIBS  += -lbaresip -lre -lpthread -lm

# baresip 编进了 TLS 就要带 openssl；纯 UDP 局域网可以 make OPENSSL=0
OPENSSL ?= 1
ifeq ($(OPENSSL),1)
LDLIBS += -lssl -lcrypto
endif

BUILD = build
LIBDIR = lib
VERSION := $(shell sed -n 's/.*CX_SIP_VERSION[[:space:]]*"\([^"]*\)".*/\1/p' cx_sip.h)

INC = -I.
WARN = -Wall -Wextra -Wno-unused-parameter

BTN_SRCS = cx_sip.c cx_sip_vidisp.c cx_sip_mpp.c cx_sip_vol.c cx_sip_vneg.c

# ---------------------------------------------------------------- 板端 (全志 MPP)
# 板子上摄像头只能走 MPP 的 VI->VENC, 打开这个开关会把 cx_sip_mpp.c 编进
# 真正的实现 (否则它是几个空函数, PC 构建零负担)。
#
#   make WITH_MPP=1 CC=riscv64-unknown-linux-gnu-gcc \
#        MPP_STAGING=~/.../out/v861/bga_foxpi/openwrt/staging_dir/target
#
# MPP_STAGING 就是 Tina 的 staging_dir/target: 头文件在 usr/include/eyesee-mpp,
# 静态库在 usr/lib (libaw_mpp.a / libISP.a / libvenc_*.a ...)。
WITH_MPP ?= 0
ifeq ($(WITH_MPP),1)
MPP_STAGING ?= /opt/v881-sdk/tina-v861/out/v861/bga_foxpi/openwrt/staging_dir/target
MPP_INC = $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/media \
          $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/utils \
          $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include

# mm_comm_vi.h 会 include sunxi_camera_v2.h (Allwinner 的 V4L2 私有 uapi 头),
# 而 sunxi_camera_v2.h 又 include <isp_comm.h>, 两者不在同一个目录:
#   sunxi_camera_v2.h -> usr/include/libisp/include/V4l2Camera/
#   isp_comm.h        -> usr/include/libisp/include/
# 各 SDK 版本摆放位置不一样, 所以这里按候选目录挨个探测, 存在的全部加进 -I。
MPP_CAND_DIRS = \
    $(MPP_STAGING)/usr/include \
    $(MPP_STAGING)/usr/include/linux \
    $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/media \
    $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/utils \
    $(MPP_STAGING)/usr/include/eyesee-mpp/system/public/include \
    $(MPP_STAGING)/usr/include/libisp \
    $(MPP_STAGING)/usr/include/libisp/include \
    $(MPP_STAGING)/usr/include/libisp/include/V4l2Camera

# eyesee-mpp 的头分得很散 (mm_comm_rc.h 要 vencoder.h, 后者不在 media 里),
# 干脆把它下面的一级子目录全展开, 省得一个头一个头补。
MPP_CAND_DIRS += \
    $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/* \
    $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/include/media/* \
    $(MPP_STAGING)/usr/include/eyesee-mpp/middleware/sample \
    $(MPP_STAGING)/usr/include/eyesee-mpp/system/public/* \
    $(MPP_STAGING)/usr/include/eyesee-mpp/system/private/* \
    $(MPP_STAGING)/usr/include/libcedarc \
    $(MPP_STAGING)/usr/include/libcedarc/include \
    $(MPP_STAGING)/usr/include/libcedarc/*

# wildcard 对存在的目录原样返回, 不存在的返回空 —— 正好当"存在性过滤"用
MPP_INC += $(wildcard $(MPP_CAND_DIRS))

# libcedarc 的头分了好几层 (include/ base/include/ ve/ ...), sc_interface.h 里
# 就 include 了 base/include 下的 UserKernelAdapter.h, 一层层补太慢, 直接全加。
# eyesee-mpp 同理: mpi_venc.h 还要 media/ 下面更深的 ComponentCommon.h。
# 但必须排除 external/: 那是第三方库 (jsoncpp 等), 它下面的 include/json 一旦进了 -I,
# musl 的 stdio.h 里 "#include <features.h>" 就会命中 json/features.h, 接着去找
# C++ 的 <string>, 整条标准头链当场炸掉。
MPP_INC += $(shell find $(MPP_STAGING)/usr/include/libcedarc -type d 2>/dev/null)
MPP_INC += $(shell find $(MPP_STAGING)/usr/include/eyesee-mpp -type d -not -path '*/external/*' 2>/dev/null)
MPP_INC += $(shell find $(MPP_STAGING)/usr/include/libisp -type d 2>/dev/null)
ifneq ($(MPP_EXTRA_INC),)
MPP_INC += $(MPP_EXTRA_INC)
endif

SUNXI_CAM_H := $(firstword $(wildcard $(addsuffix /sunxi_camera_v2.h,$(MPP_CAND_DIRS))))
ifeq ($(SUNXI_CAM_H),)
$(warning 没找到 sunxi_camera_v2.h — 用 MPP_EXTRA_INC=/那个目录 补上, 例如:)
$(warning   find $(MPP_STAGING) -name sunxi_camera_v2.h)
endif

# 显式给芯片型号, 否则 plat_defines.h 每条编译单元都 #warning 一次
CFLAGS  += -DCX_WITH_MPP -DAWCHIP=AW_V861 $(addprefix -I,$(MPP_INC))
# -L 只负责解析我方 -lxxx; 共享库自己的 DT_NEEDED (libbaresip.so -> libz.so.1 之类)
# 不查 -L, 只查 -rpath-link / -rpath, 不给就会刷 "libz.so.1 ... not found (try using -rpath-link)"。
LDFLAGS += -L$(MPP_STAGING)/usr/lib -L$(MPP_STAGING)/usr/lib/eyesee-mpp \
           -Wl,-rpath-link,$(MPP_STAGING)/usr/lib \
           -Wl,-rpath-link,$(MPP_STAGING)/usr/lib/eyesee-mpp \
           -Wl,-rpath-link,$(MPP_STAGING)/lib \
           -Wl,-rpath-link,$(BARESIP_PREFIX)/lib
# MPP 这一堆静态库互相引用, 必须整组循环解析; 顺序由 --start-group 兜住。
# gdc 见下面 WITH_GDC 段: 我们不用它的功能, 但链接期必须给它符号。
# 不链接 liblog.a / liblog.so:
#   liblog.a 里的 log_printf 会拉进 glog_helper.cpp (C++ glog 包装),
#   进而要 google::LogMessage + libstdc++, 而板上是 musl、没有 C++ 运行时。
#   log_printf 由 cx_sip_mpp.c 自己实现一份 (只打调试日志), 见该文件里的说明。
MPP_LIBS = aw_mpp media_utils awion \
           ISP isp_dev isp_ini isp_ae isp_af isp_afs isp_awb isp_base \
           isp_gtm isp_iso isp_math isp_md isp_pltm isp_rolloff iniparser \
           vencoder venc_common venc_base venc_h264 \
           VE cdc_base MemAdapter \
           z

# eyesee-mpp 的静态库没有按需裁剪, 上面手写的那批只是"核心", 还缺两类外围库:
#
# 1) 编码器 plugin —— libvencoder.a 里的 VideoEncoderList 是无条件全量注册的,
#    即使我们只用 H.264, 链接期也要求 h265 / jpeg 的符号同时在:
#      video_encoder_h265 / video_encoder_jpeg      (对象, 在 .data 段 → libvenc_*.a)
#      CedarPluginVENCInit_h265 / _jpeg             (函数)
#
# 2) 解复用/解析 —— libaw_mpp.a 里的 Demux_Component.o 会引 CEDAR parser:
#      DemuxType2ParserType / clearCdxMediaInfoT   → libcdx_*.a
#
# 库名各版本不统一 (venc_h265 / ve_h265 / libCdxMediaInfo / libcedarxdemuxer),
# 而且有的装在 usr/lib 根下、有的在 usr/lib/eyesee-mpp/ 下, 所以这里以目录为外层、
# 库族为内层全扫一遍: 存在就带上, 已经在 MPP_LIBS 里的会被 filter-out 掉, sort 去重。
# 静态库没被引用到的成员不会进最终产物, 多列几族是安全的。
MPP_LIB_DIRS = $(MPP_STAGING)/usr/lib $(MPP_STAGING)/usr/lib/eyesee-mpp

MPP_AUTO := $(sort $(filter-out $(MPP_LIBS), \
    $(patsubst lib%.a,%,$(notdir $(foreach d,$(MPP_LIB_DIRS),$(wildcard \
        $(d)/libvenc*.a \
        $(d)/libcedarx*.a \
        $(d)/lib*dx*.a \
        $(d)/lib*demux*.a \
        $(d)/lib*mux*.a \
        $(d)/libdmx*.a \
        $(d)/libsbm*.a \
        $(d)/libFs*.a \
        $(d)/lib*Writer*.a \
        $(d)/libsft*.a))))))
ifneq ($(MPP_AUTO),)
$(info 自动补入 MPP 外围库: $(MPP_AUTO))
endif
MPP_LIBS += $(MPP_AUTO)

# 兜底开关: MPP_ALL_LIBS=1 时把两个目录下所有 lib*.a 都塞进 --start-group。
# 静态库没被引用到的成员不会进最终产物, 所以这样是安全的, 只是链接稍慢。
# 必须排除 liblog (里面的 log_printf 会拉进 C++ glog 包装 + libstdc++),
# 我们自己实现了 log_printf, 所以它不该被拉进来。
#
# 默认必须是 1。原因: libaw_mpp.a 的 MuxerComp/Recorder 成员无条件引用了全部
# 封装器 (mpeg2ts / mp4 / aac / mp3 / raw / wav / heif), 而这些封装器又引
#   mpeg2ts -> create_outstream_handle  (libcedarxstream.a)
#   mp4     -> av_free                 (libffavutil.a)
#   aac/mp4 -> CreateAudioDecoder 等    (libadecoder.a / libvdecoder.a / libuapi.a)
# 靠通配符一个个猜永远猜不全, 每漏一个就多一轮编译。全量塞进 group 后由链接器
# 按需拉成员, 产物大小不受影响。
MPP_ALL_LIBS ?= 1
ifeq ($(MPP_ALL_LIBS),1)
MPP_ALL_A := $(filter-out $(MPP_LIBS) log glog gdc stdc++ supc++ c++abi, \
    $(sort $(patsubst lib%.a,%,$(notdir $(foreach d,$(MPP_LIB_DIRS),\
        $(wildcard $(d)/lib*.a))))))
$(info MPP_ALL_LIBS=1: 除核心库外再链入 $(words $(MPP_ALL_A)) 个静态库)
MPP_LIBS += $(MPP_ALL_A)
endif

# GDC / EIS 是 C++ 实现的算法库 (libgdc.a 里的 gdc_warping.o 用了 iostream),
# 但 libvenc_common.a(isp.c / gdc_calLut.c) 和 libvenc_h264.a / libvenc_h265.a
# 里都有它们的调用点 —— 即使我们从不启用几何校正和防抖, 链接期也必须有人给符号。
#
# C++ 运行时怎么进来: 用 gcc 驱动去链一堆 .c 时, 驱动**不会**自动加 -lstdc++
# (-static-libstdc++ 只改"加的时候怎么加", 不加的时候就什么也不做), 于是 ld 报:
#   libgdc.a(gdc_warping.o): undefined reference to _ZSt21ios_base_library_initv
#   libstdc++.so.6: error adding symbols: DSO missing from command line
# 所以必须自己显式写 -lstdc++, 而且要放在 --end-group 之后(产物需要它的符号)。
# 走动态: libstdc++.so.6 本来就会作为 libncurses++w / glib 等的 NEEDED 出现,
# 不算新增板上依赖; deploy_board.sh 拷库时一起带上就行。
# 想静态并进去 (板上不用拷 so) 就: make CXX_RUNTIME=-l:libstdc++.a
WITH_GDC ?= 1
ifeq ($(WITH_GDC),1)
MPP_LIBS    += gdc
CXX_RUNTIME ?= -lstdc++
endif

# libaw_mpp.a 里的 alsa_interface.o 会引 snd_pcm_* (音频组件被强制牵进来)。
# 板上没有声卡, 但这些符号在链接期必须存在, 且 libasound 会成为 NEEDED 依赖。
ifeq ($(wildcard $(MPP_STAGING)/usr/lib/libasound.*)$(wildcard $(MPP_STAGING)/usr/lib/eyesee-mpp/libasound.*),)
$(warning 没找到 libasound — alsa_interface.o 的 snd_pcm_* 会链接失败)
else
MPP_LIBS += asound
endif

# ---------------- 必须走动态的库 ----------------
# staging 里绝大多数库同时提供 .a 和 .so, 而 -lxxx 默认优先挑 .so。对我们的用法这是错的:
#   * 板上凭空多出一堆 NEEDED (libselinux / libglib-2.0 / libcom_err / librgb_ctrl ...);
#   * 这些 .so 自己的依赖在 staging 里可能根本不存在, 直接导致链接失败:
#       libselinux.so  -> libfts.so.0 not found -> fts_open/fts_read/fts_close undefined
#       libcom_err.so  -> libuuid.so.1 not found
#       librgb_ctrl.so -> liblog.so not found
# 所以 MPP 这一堆一律用 .a 的绝对路径(静态成员按需拉取, 没引用到的成员不会进产物),
# 只有下面这几个找不到 .a 或必须共享的才用 -l。
MPP_DYN_LIBS = asound ssl crypto dl pthread rt m

# 把库名翻译成参数: 有 lib<name>.a 就给绝对路径, 否则退回 -l<name>
mpp_lib_arg = $(if $(filter $(MPP_DYN_LIBS),$(1)),-l$(1),\
                $(or $(firstword $(wildcard $(addsuffix /lib$(1).a,$(MPP_LIB_DIRS)))),-l$(1)))

LDLIBS  += -Wl,--start-group $(foreach l,$(MPP_LIBS),$(call mpp_lib_arg,$(l))) \
           -Wl,--end-group $(CXX_RUNTIME)
endif

# ---------------------------------------------------------------- 音量控制
# cx_sip_vol.c 用 ALSA mixer 调喇叭/麦克风的硬件音量 (现场"音量+/-"按键用)。
# 交叉编时 staging 里一定有 alsa/asoundlib.h; PC 上没装 libasound-dev 时
# 自动退化 —— 那部分接口返回 CX_SIP_ERR_UNSUP, 其余功能不受影响。
ALSA_HDR := $(firstword $(wildcard $(MPP_STAGING)/usr/include/alsa/asoundlib.h) \
                        $(wildcard /usr/include/alsa/asoundlib.h))
ifneq ($(ALSA_HDR),)
CFLAGS += -DCX_HAVE_ALSA
LDLIBS += -lasound
$(info volume control: enabled ($(ALSA_HDR)))
else
$(warning alsa/asoundlib.h not found -- volume API will return CX_SIP_ERR_UNSUP)
endif

.PHONY: all lib test deps clean dist info

all: $(BUILD)/cx_sip_test

$(BUILD)/%.o: %.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(WARN) $(INC) -c $< -o $@

$(BUILD)/cx_sip_test: $(BUILD)/cx_sip_test.o $(BUILD)/cx_sip.o $(BUILD)/cx_sip_vidisp.o $(BUILD)/cx_sip_mpp.o $(BUILD)/cx_sip_vol.o $(BUILD)/cx_sip_vneg.o
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LDLIBS)

# ---------------------------------------------------------------- 库
lib: $(LIBDIR)/libcxsip.a $(LIBDIR)/libcxsip.so.$(VERSION)

$(LIBDIR)/libcxsip.a: $(BUILD)/cx_sip.o $(BUILD)/cx_sip_vidisp.o $(BUILD)/cx_sip_mpp.o $(BUILD)/cx_sip_vol.o $(BUILD)/cx_sip_vneg.o
	@mkdir -p $(LIBDIR)
	@rm -f $@
	$(AR) rcs $@ $^

$(LIBDIR)/libcxsip.so.$(VERSION): $(BTN_SRCS) cx_sip.h cx_sip_mpp.h cx_sip_vneg.h
	@mkdir -p $(LIBDIR)
	$(CC) $(CFLAGS) $(WARN) $(INC) -fPIC -shared \
		-Wl,-soname,libcxsip.so.1 -o $@ $(BTN_SRCS) $(LDFLAGS) $(LDLIBS)
	@ln -sf libcxsip.so.$(VERSION) $(LIBDIR)/libcxsip.so.1
	@ln -sf libcxsip.so.1 $(LIBDIR)/libcxsip.so

# ---------------------------------------------------------------- 自检
# 环境体检: 声卡 / DISPLAY / 端口 / 解码器, 只读不改
#   make check PEER=192.168.1.50
check:
	@bash scripts/pc_check.sh $(PEER)

# 没有 root 时补编译依赖: 把 .deb 解到 third_party/sysroot, 生成 third_party/env.sh
#   make deps-noroot        # 补齐缺的
#   make deps-noroot ARGS=--check
deps-noroot:
	@bash scripts/deps_noroot.sh $(ARGS)

# 只查"能不能编", 不连网、不发声, 用来快速确认 baresip 装对了
deps:
	@echo "BARESIP_PREFIX = $(BARESIP_PREFIX)"
	@printf "baresip.h      : "; [ -f $(BARESIP_PREFIX)/include/baresip.h ] && echo OK || echo "缺失 -> 跑 ./scripts/build_baresip.sh"
	@printf "re.h           : "; [ -f $(BARESIP_PREFIX)/include/re/re.h ] && echo OK || echo "缺失 (baresip 4.x 装在 include/re/)"
	@printf "libbaresip     : "; ls $(BARESIP_PREFIX)/lib/libbaresip.* >/dev/null 2>&1 && echo OK || echo 缺失
	@printf "libre          : "; ls $(BARESIP_PREFIX)/lib/libre.* >/dev/null 2>&1 && echo OK || echo 缺失
	@printf "模块 g711      : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/g711.so >/dev/null 2>&1 && echo OK || echo "缺失 (没它就没有音频 codec, 呼叫会被 488 拒)"
	@printf "模块 auconv    : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/auconv.so >/dev/null 2>&1 && echo OK || echo 缺失
	@printf "模块 auresamp  : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/auresamp.so >/dev/null 2>&1 && echo OK || echo 缺失
	@printf "模块 alsa      : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/alsa.so >/dev/null 2>&1 && echo OK || echo 缺失
	@printf "模块 avcodec   : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/avcodec.so >/dev/null 2>&1 && echo OK || echo "缺失 (缺 libavformat/avfilter/avdevice/libpostproc-dev)"
	@printf "模块 v4l2      : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/v4l2.so >/dev/null 2>&1 && echo "OK (可选)" || echo "缺失 (只影响本机摄像头)"
	@printf "模块 x11       : "; ls $(BARESIP_PREFIX)/lib/baresip/modules/x11.so >/dev/null 2>&1 && echo OK || echo "缺失 (缺 libxext-dev/XShm, 会看不到画面)"

test: all
	@echo "编译通过。联调用:"
	@echo "  ./build/cx_sip_test -s <服务器> -u <用户> -p <密码> -v -l"
	@echo "详见 docs/03-手机联调.md"

info:
	@echo "CC       = $(CC)"
	@echo "VERSION  = $(VERSION)"
	@echo "PREFIX   = $(BARESIP_PREFIX)"
	@echo "OPENSSL  = $(OPENSSL)"

clean:
	@rm -rf $(BUILD) $(LIBDIR)
	@echo "clean done"

dist: clean
	@mkdir -p $(BUILD)/dist/cx_sip-$(VERSION)
	@cp cx_sip.h cx_sip.c cx_sip_vidisp.c cx_sip_mpp.c cx_sip_mpp.h cx_sip_test.c \
		readme.md Makefile $(BUILD)/dist/cx_sip-$(VERSION)/
	@cp -r scripts docs $(BUILD)/dist/cx_sip-$(VERSION)/
	@cd $(BUILD)/dist && tar czf cx_sip-$(VERSION).tar.gz cx_sip-$(VERSION)
	@echo "交付包: $(BUILD)/dist/cx_sip-$(VERSION).tar.gz"
