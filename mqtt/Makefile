# =====================================================================
#  cx_mqtt —— Paho MQTT 心跳上报 (独立于 SIP)
#
#  常用:
#      make                       本机编译
#      make CROSS_COMPILE=riscv32-unknown-linux-musl- \
#           PAHO_INC=-I<staging>/usr/include \
#           PAHO_LIBDIR=-L<staging>/usr/lib
#      bash build_board.sh        板端一键交叉编译 (自动找 SDK 路径)
#      make clean
#
#  产物:
#      lib/libcxmqtt.a            静态库
#      build/cx_mqtt_test         命令行测试程序
# =====================================================================

CROSS_COMPILE ?=

ifeq ($(origin CC),default)
  CC := $(CROSS_COMPILE)gcc
endif
ifeq ($(origin AR),default)
  AR := $(CROSS_COMPILE)ar
endif

BUILD   := build
LIBDIR  := lib

# Paho 头文件/库路径。板子上通常是 staging_dir/target/usr/{include,lib}
# 写法示例: make PAHO_INC=-I/opt/sdk/usr/include PAHO_LIBDIR=-L/opt/sdk/usr/lib
PAHO_INC    ?=
PAHO_LIBDIR ?=
PAHO_LIBS   ?= -lpaho-mqtt3c

CFLAGS   ?= -O2 -g -Wall -Wextra
CX_CFLAGS := $(CFLAGS) -std=gnu99 -fPIC $(PAHO_INC)
LDFLAGS  ?=
LDLIBS   := $(PAHO_LIBS) -lpthread -lm

# Paho 静态库编入 SSLSocket.c 后需要链接 OpenSSL。
# 交叉编译时 staging 的 libssl/libcrypto 在 MPP_STAGING/usr/lib 下;
# 本机编译时靠系统默认路径。检测到库才加链接参数。
SSL_LIB_DIR := $(if $(MPP_STAGING),$(MPP_STAGING)/usr/lib,/usr/lib)
SSL_LIB     := $(firstword $(wildcard $(SSL_LIB_DIR)/libssl.so))
ifneq ($(SSL_LIB),)
ifneq ($(MPP_STAGING),)
LDFLAGS  += -L$(SSL_LIB_DIR) -Wl,-rpath,/usr/lib
endif
LDLIBS   += -lssl -lcrypto
endif

# 有 alsa-lib 才编进麦克风音量控制; 没有也能编, 音量接口返回失败
# 交叉编译时头文件/库都在 staging_dir/target/usr 下, 必须显式加 -I/-L,
# 否则交叉 gcc 只会找到宿主机的 /usr/include, 编译期就报缺 alsa/asoundlib.h。
MPP_STAGING ?=
ALSA_INC_DIR := $(if $(MPP_STAGING),$(MPP_STAGING)/usr/include,/usr/include)
ALSA_LIB_DIR := $(if $(MPP_STAGING),$(MPP_STAGING)/usr/lib,)
ALSA_HDR := $(wildcard $(ALSA_INC_DIR)/alsa/asoundlib.h)
ifeq ($(MPP_STAGING),)
ALSA_READY := $(if $(ALSA_HDR),yes,)
else
ALSA_READY := $(if $(wildcard $(ALSA_LIB_DIR)/libasound.so),$(if $(ALSA_HDR),yes,),)
endif
ifeq ($(ALSA_READY),yes)
CX_CFLAGS += -DCX_HAVE_ALSA -I$(ALSA_INC_DIR)
ifneq ($(ALSA_LIB_DIR),)
LDFLAGS   += -L$(ALSA_LIB_DIR) -Wl,-rpath,/usr/lib
endif
LDLIBS    += -lasound
endif

INC := -I.

.PHONY: all lib test clean help toolchains

all: lib test

lib: $(LIBDIR)/libcxmqtt.a

$(LIBDIR)/libcxmqtt.a: $(BUILD)/cx_mqtt.o $(BUILD)/cx_rec_ctl.o
	@mkdir -p $(LIBDIR)
	$(AR) rcs $@ $^

test: $(BUILD)/cx_mqtt_test

$(BUILD)/cx_mqtt_test: $(BUILD)/cx_mqtt_test.o $(LIBDIR)/libcxmqtt.a
	$(CC) $(LDFLAGS) $(PAHO_LIBDIR) -o $@ $^ $(LDLIBS)

$(BUILD)/cx_mqtt.o: cx_mqtt.c cx_mqtt.h
	@mkdir -p $(BUILD)
	$(CC) $(CX_CFLAGS) $(INC) -c -o $@ $<

$(BUILD)/cx_rec_ctl.o: cx_rec_ctl.c cx_rec_ctl.h
	@mkdir -p $(BUILD)
	$(CC) $(CX_CFLAGS) $(INC) -c -o $@ $<

$(BUILD)/cx_mqtt_test.o: cx_mqtt_test.c cx_mqtt.h cx_rec_ctl.h
	@mkdir -p $(BUILD)
	$(CC) $(CX_CFLAGS) $(INC) -c -o $@ $<

clean:
	rm -rf $(BUILD) $(LIBDIR)

help:
	@sed -n '1,25p' Makefile

toolchains:
	@echo "CC     = $(CC)"
	@echo "AR     = $(AR)"
	@echo "Paho   = $(PAHO_INC) $(PAHO_LIBDIR) $(PAHO_LIBS)"
	@echo "CFLAGS = $(CX_CFLAGS)"
