# =====================================================================
#  cx_http_upload 构建脚本
#
#  产物:
#    lib/libcxhttpupload.a                 静态库 (可直接链进程序/固件)
#    lib/libcxhttpupload.so.1.1.0          动态库实体
#    lib/libcxhttpupload.so.1   -> 实体     SONAME (ABI 版本)
#    lib/libcxhttpupload.so     -> 实体     编译期链接名 (-lcxhttpupload)
#    build/cx_upload                       命令行测试客户端(动态链接本库)
#    build/cx_upload_static                命令行测试客户端(静态链接本库)
#    dist/*.tar.gz                         交付包(库 + 头文件 + 用法说明)
#
#  常用命令见 `make help`, 编译器怎么选见 `make toolchains`.
# =====================================================================

# ---------------------------------------------------------------------
# 1. 编译器选择
#    make                          本机 gcc
#    make CC=clang                 本机 clang
#    make CROSS_COMPILE=aarch64-linux-gnu-      交叉编译(前缀方式)
#    make CC=/opt/gcc/bin/arm-linux-gcc AR=...  完全手指定
#
#    注意: GNU make 自带 CC=cc 这个默认值, 所以必须用 origin 判断,
#          不能用 CC ?= ... (那样永远看不到 CROSS_COMPILE 的效果).
# ---------------------------------------------------------------------
CROSS_COMPILE ?=

ifeq ($(origin CC),default)
  CC := $(CROSS_COMPILE)gcc
endif
ifeq ($(origin AR),default)
  AR := $(CROSS_COMPILE)ar
endif
STRIP ?= $(CROSS_COMPILE)strip

# 目标架构: 交叉时取前缀第一段(aarch64-linux-gnu- -> aarch64), 否则取 uname -m
ifneq ($(strip $(CROSS_COMPILE)),)
  CROSS_BUILD := 1
  ARCH := $(firstword $(subst -, ,$(CROSS_COMPILE)))
else
  CROSS_BUILD := 0
  ARCH := $(shell uname -m 2>/dev/null || echo unknown)
endif

PREFIX   ?= /usr/local
DESTDIR  ?=

# ---------------------------------------------------------------------
# 2. 版本号: 从 cx_http_upload.h 里读, 避免头文件和库版本对不上
# ---------------------------------------------------------------------
VER := $(shell sed -n 's/.*define[[:space:]]*CX_UPLOAD_VERSION[[:space:]]*"\([0-9][0-9.]*\)".*/\1/p' cx_http_upload.h 2>/dev/null | head -1)
ifeq ($(strip $(VER)),)
  VER := 1.1.0
endif
ABI := $(shell sed -n 's/.*define[[:space:]]*CX_UPLOAD_ABI[[:space:]]*\([0-9][0-9]*\).*/\1/p' cx_http_upload.h 2>/dev/null | head -1)
ifeq ($(strip $(ABI)),)
  ABI := 1
endif

BUILD    := build
LIBDIR   := lib
DISTDIR  := dist
SONAME   := libcxhttpupload.so.$(ABI)
REALNAME := libcxhttpupload.so.$(VER)
STATICLIB:= libcxhttpupload.a

# ---------------------------------------------------------------------
# 3. libcurl
#    本机编译: 用 curl-config 探测; 没有 curl-config 时退回 -lcurl.
#    交叉编译: 必须由命令行显式给头文件/库路径, 因为宿主机的 curl-config
#              指向的是 x86 的 libcurl, 用上去会链错架构.
#              make CROSS_COMPILE=arm-linux-gnueabihf- \
#                   CURL_CFLAGS=-I/opt/sysroot/usr/include \
#                   CURL_LIBS="-L/opt/sysroot/usr/lib -lcurl"
# ---------------------------------------------------------------------
ifneq ($(CROSS_BUILD),1)
  CURL_CFLAGS      := $(shell curl-config --cflags 2>/dev/null)
  CURL_LIBS        := $(shell curl-config --libs 2>/dev/null)
  CURL_STATIC_LIBS := $(shell curl-config --static-libs 2>/dev/null)

  # 没有 root 时 bootstrap.sh 会写 .cxenv(里面是 CURL_CFLAGS/CURL_LIBS),
  # 这里在默认值之后读入, 让其覆盖探测结果; 命令行仍可强制覆盖.
  -include .cxenv

  ifeq ($(strip $(CURL_CFLAGS)),)
    ifneq ($(wildcard third_party/curl/usr/include/curl/curl.h),)
      CURL_CFLAGS := -Ithird_party/curl/usr/include
      $(info [make] 使用 third_party/curl 里的 libcurl 头文件)
    endif
  endif
endif

ifeq ($(strip $(CURL_LIBS)),)
  CURL_LIBS := -lcurl
endif
ifeq ($(strip $(CURL_STATIC_LIBS)),)
  CURL_STATIC_LIBS := -lcurl -lssl -lcrypto -lz -lpthread -ldl
endif

# ---------------------------------------------------------------------
# 4. 编译选项
#    -D_FILE_OFFSET_BITS=64 : 32 位系统上也支持 >2GB 文件
#    -fPIC                  : .so 必需; .a 加上它也能被链进 .so
#    要换优化等级直接 make CFLAGS="-Os -Wall" 即可(会覆盖下面的默认值)
# ---------------------------------------------------------------------
CFLAGS   ?= -O2 -g -Wall -Wextra
# 必需的编译参数单独放一层: 用户在命令行覆盖 CFLAGS 时(如 make CFLAGS=-Os)
# 这些也不会丢, 否则 -fPIC / -D_FILE_OFFSET_BITS=64 / curl 头文件路径会一起被顶掉.
CX_CFLAGS := $(CFLAGS) -std=gnu99 -D_FILE_OFFSET_BITS=64 -fPIC $(CURL_CFLAGS)
LDFLAGS  ?=

# .so 构建时额外打开符号裁剪, 只导出头文件里标了 CX_API 的函数
SO_CFLAGS := -DCX_UPLOAD_BUILD_SHARED -fvisibility=hidden

OBJ       := $(BUILD)/cx_http_upload.o
OBJ_SO    := $(BUILD)/cx_http_upload.pic.o

.PHONY: all static shared test test-static test-allstatic \
        dist dist-static dist-shared package \
        pkgconfig install uninstall clean distclean \
        help toolchains info check

all: static shared test

# ---------------------------------------------------------------------
# 帮助
# ---------------------------------------------------------------------
help:
	@echo "===== 编译 ====="
	@echo "  make                编出 .a + .so + 测试程序   (默认)"
	@echo "  make static         只编静态库 lib/$(STATICLIB)"
	@echo "  make shared         只编动态库 lib/$(REALNAME)"
	@echo "  make test           测试程序(链接动态库)"
	@echo "  make test-static    测试程序(链接静态库, libcurl 仍动态)"
	@echo "  make test-allstatic 测试程序(全静态, 拷到别的机器能直接跑)"
	@echo ""
	@echo "===== 交付打包 ====="
	@echo "  make dist           同时打静态包和动态包(各含库 + 头文件)"
	@echo "  make dist-static    只要静态包  dist/cxhttpupload-$(VER)-$(ARCH)-static.tar.gz"
	@echo "  make dist-shared    只要动态包  dist/cxhttpupload-$(VER)-$(ARCH)-shared.tar.gz"
	@echo ""
	@echo "===== 编译器 ====="
	@echo "  make CROSS_COMPILE=aarch64-linux-gnu-      交叉编译(前缀方式)"
	@echo "  make CC=clang                              换编译器"
	@echo "  make toolchains                            列出本机有哪些交叉编译器"
	@echo "  make info                                  打印当前编译器/架构/库路径"
	@echo "  make check                                 只做语法检查(-Werror), 不产出文件"
	@echo ""
	@echo "===== 其它 ====="
	@echo "  make install        安装到 $(PREFIX)"
	@echo "  make uninstall      卸载"
	@echo "  make clean          删 build/ lib/"
	@echo "  make distclean      再删 dist/"
	@echo ""
	@echo "当前: CC=$(CC)  ARCH=$(ARCH)  VER=$(VER)  ABI=$(ABI)"

toolchains:
	@echo "当前使用: CC=$(CC)"
	@echo ""
	@echo "本机可用的交叉编译器(有哪个用哪个):"
	@for p in aarch64-linux-gnu arm-linux-gnueabihf arm-linux-gnueabi \
	          arm-none-linux-gnueabihf mips-linux-gnu mipsel-linux-gnu \
	          riscv64-linux-gnu x86_64-linux-gnu i686-linux-gnu; do \
	    if command -v $$p-gcc >/dev/null 2>&1; then \
	        printf '  [有] %-26s %s\n' "$$p-gcc" "$$($$p-gcc -dumpmachine)"; \
	    else \
	        printf '  [无] %-26s\n' "$$p-gcc"; \
	    fi; \
	done
	@echo ""
	@echo "用法: make CROSS_COMPILE=<上面某一行的前缀>"
	@echo "例如: make CROSS_COMPILE=aarch64-linux-gnu- CURL_CFLAGS=-I/opt/sysroot/usr/include CURL_LIBS='-L/opt/sysroot/usr/lib -lcurl'"
	@echo ""
	@echo "也可以不用前缀, 直接指定完整路径:"
	@echo "  make CC=/opt/gcc-arm/bin/arm-linux-gcc AR=/opt/gcc-arm/bin/arm-linux-ar"

info:
	@echo "CC          : $(CC)"
	@echo "CC 版本     : $(shell $(CC) --version 2>/dev/null | head -1)"
	@echo "目标架构    : $(ARCH)   (交叉编译: $(if $(filter 1,$(CROSS_BUILD)),是,否))"
	@echo "CROSS_COMPILE: $(if $(strip $(CROSS_COMPILE)),$(CROSS_COMPILE),(空))"
	@echo "CFLAGS      : $(CFLAGS)"
	@echo "实际编译参数: $(CX_CFLAGS)"
	@echo "CURL_CFLAGS : $(if $(strip $(CURL_CFLAGS)),$(CURL_CFLAGS),(空))"
	@echo "CURL_LIBS   : $(CURL_LIBS)"
	@echo "版本        : $(VER)  (ABI $(ABI))"
	@echo "产物目录    : $(LIBDIR)/  $(BUILD)/  $(DISTDIR)/"
	@if [ -f $(LIBDIR)/$(STATICLIB) ]; then ls -lh $(LIBDIR)/$(STATICLIB); fi
	@if [ -f $(LIBDIR)/$(REALNAME) ]; then ls -lh $(LIBDIR)/$(REALNAME); fi

# 只做语法检查: 交叉工具链没配好 libcurl 时, 用它先确认代码本身没问题
check:
	$(CC) $(CX_CFLAGS) -Werror -fsyntax-only cx_http_upload.c
	$(CC) $(CX_CFLAGS) -Werror -fsyntax-only cx_http_upload_test.c
	@echo "[OK] 语法检查通过 (-Werror)"

# ---------------------------------------------------------------------
# 目录
# ---------------------------------------------------------------------
$(BUILD) $(LIBDIR) $(DISTDIR):
	@mkdir -p $@

# ---------------------------------------------------------------------
# 静态库
# ---------------------------------------------------------------------
$(OBJ): cx_http_upload.c cx_http_upload.h | $(BUILD)
	$(CC) $(CX_CFLAGS) -c cx_http_upload.c -o $@

static: $(LIBDIR)/$(STATICLIB)

$(LIBDIR)/$(STATICLIB): $(OBJ) | $(LIBDIR)
	$(AR) rcs $@ $^
	@echo "[OK] 静态库: $@"

# ---------------------------------------------------------------------
# 动态库
# ---------------------------------------------------------------------
$(OBJ_SO): cx_http_upload.c cx_http_upload.h | $(BUILD)
	$(CC) $(CX_CFLAGS) $(SO_CFLAGS) -c cx_http_upload.c -o $@

shared: $(LIBDIR)/$(REALNAME) | $(LIBDIR)
	@cd $(LIBDIR) && ln -sf $(REALNAME) $(SONAME) && ln -sf $(REALNAME) libcxhttpupload.so
	@echo "[OK] 动态库: $(LIBDIR)/$(REALNAME)  (SONAME=$(SONAME))"

$(LIBDIR)/$(REALNAME): $(OBJ_SO) | $(LIBDIR)
	$(CC) -shared -Wl,-soname,$(SONAME) -o $@ $^ $(LDFLAGS) $(CURL_LIBS) -Wl,--no-undefined

# ---------------------------------------------------------------------
# 测试程序
# ---------------------------------------------------------------------
test: $(BUILD)/cx_upload

$(BUILD)/cx_upload: cx_http_upload_test.c $(LIBDIR)/$(REALNAME) | $(BUILD)
	$(CC) $(CX_CFLAGS) -o $@ cx_http_upload_test.c \
	  -L$(LIBDIR) -lcxhttpupload \
	  -Wl,-rpath,'$$ORIGIN/../$(LIBDIR)' $(LDFLAGS) $(CURL_LIBS)
	@echo "[OK] 测试程序: $@  (ldd 查看是否链接到 $(SONAME))"

# 链接 .a, libcurl 仍走动态
test-static: $(BUILD)/cx_upload_static

$(BUILD)/cx_upload_static: cx_http_upload_test.c $(LIBDIR)/$(STATICLIB) | $(BUILD)
	$(CC) $(CX_CFLAGS) -o $@ cx_http_upload_test.c $(LIBDIR)/$(STATICLIB) \
	  $(LDFLAGS) $(CURL_LIBS)
	@echo "[OK] 测试程序(静态本库): $@"

# 全静态: 本库 + libcurl + openssl/zlib 全部链进来, 便于拷到无依赖的机器上跑
test-allstatic: $(BUILD)/cx_upload_allstatic

$(BUILD)/cx_upload_allstatic: cx_http_upload_test.c $(LIBDIR)/$(STATICLIB) | $(BUILD)
	$(CC) $(CX_CFLAGS) -o $@ cx_http_upload_test.c $(LIBDIR)/$(STATICLIB) \
	  $(LDFLAGS) -static $(CURL_STATIC_LIBS)
	@echo "[OK] 测试程序(全静态): $@"

# ---------------------------------------------------------------------
# 交付打包: 库 + 头文件 + 用法说明
#   dist/cxhttpupload-<版本>-<架构>-static/
#       include/cx_http_upload.h
#       lib/libcxhttpupload.a
#       USE.txt  README.md
#   中间目录只用于打包, 打完即删, dist/ 里只留 tar.gz
# ---------------------------------------------------------------------
DISTBASE := cxhttpupload-$(VER)-$(ARCH)
DST_STATIC := $(DISTDIR)/$(DISTBASE)-static
DST_SHARED := $(DISTDIR)/$(DISTBASE)-shared

package: dist
dist: dist-static dist-shared
	@echo ""
	@echo "[OK] 交付包:"
	@ls -lh $(DISTDIR)/*.tar.gz

dist-static: static | $(DISTDIR)
	@rm -rf $(DST_STATIC)
	@mkdir -p $(DST_STATIC)/include $(DST_STATIC)/lib
	@cp cx_http_upload.h $(DST_STATIC)/include/
	@cp $(LIBDIR)/$(STATICLIB) $(DST_STATIC)/lib/
	@if [ -f README.md ]; then cp README.md $(DST_STATIC)/; fi
	@printf '%s\n' \
	  'cx_http_upload 静态库交付包' \
	  '' \
	  '内容' \
	  '  include/cx_http_upload.h   接口头文件(只需要这一个)' \
	  '  lib/libcxhttpupload.a      静态库' \
	  '' \
	  '怎么用' \
	  '  1) 编译时把 include/ 加到 -I' \
	  '  2) 链接 lib/libcxhttpupload.a, 同时链接 libcurl 和 pthread:' \
	  '       gcc your_app.c -Iinclude lib/libcxhttpupload.a -lcurl -lpthread -D_FILE_OFFSET_BITS=64' \
	  '  3) 目标机只需要 libcurl 运行库, 本库不再需要任何文件' \
	  '' \
	  '要求' \
	  '  libcurl >= 7.56 (用到 curl_mime_* 接口)' \
	  '  头文件必须与库配套, 不同版本的结构体布局不通用' \
	  > $(DST_STATIC)/USE.txt
	@rm -f $(DISTDIR)/$(DISTBASE)-static.tar.gz
	@cd $(DISTDIR) && tar czf $(DISTBASE)-static.tar.gz $(DISTBASE)-static
	@rm -rf $(DST_STATIC)
	@echo "[OK] 静态包: $(DISTDIR)/$(DISTBASE)-static.tar.gz"

dist-shared: shared | $(DISTDIR)
	@rm -rf $(DST_SHARED)
	@mkdir -p $(DST_SHARED)/include $(DST_SHARED)/lib
	@cp cx_http_upload.h $(DST_SHARED)/include/
	@cp $(LIBDIR)/$(REALNAME) $(DST_SHARED)/lib/
	@cp -P $(LIBDIR)/$(SONAME) $(LIBDIR)/libcxhttpupload.so $(DST_SHARED)/lib/ 2>/dev/null || true
	@if [ -f README.md ]; then cp README.md $(DST_SHARED)/; fi
	@printf '%s\n' \
	  'cx_http_upload 动态库交付包' \
	  '' \
	  '内容' \
	  '  include/cx_http_upload.h   接口头文件(只需要这一个)' \
	  '  lib/$(REALNAME)    动态库实体' \
	  '  lib/$(SONAME)      软链(SONAME)' \
	  '  lib/libcxhttpupload.so     软链(编译期 -lcxhttpupload 用)' \
	  '' \
	  '怎么用' \
	  '  1) 编译:  gcc your_app.c -Iinclude -Llib -lcxhttpupload -lcurl' \
	  '  2) 运行前把 lib/ 放进库搜索路径, 三选一:' \
	  '       export LD_LIBRARY_PATH=<包目录>/lib:$LD_LIBRARY_PATH' \
	  '       拷到 /usr/lib 并 ldconfig' \
	  '       链接时加 -Wl,-rpath,/opt/cxhttpupload/lib' \
	  '  3) 升级只替换 $(REALNAME), 主程序不用重编(ABI 不变的前提下)' \
	  '' \
	  '要求' \
	  '  libcurl >= 7.56' \
	  '  三个文件要一起拷, 只拷实体缺少软链也能跑, 但 -l 链接会找不到' \
	  > $(DST_SHARED)/USE.txt
	@rm -f $(DISTDIR)/$(DISTBASE)-shared.tar.gz
	@cd $(DISTDIR) && tar czf $(DISTBASE)-shared.tar.gz $(DISTBASE)-shared
	@rm -rf $(DST_SHARED)
	@echo "[OK] 动态包: $(DISTDIR)/$(DISTBASE)-shared.tar.gz"

# ---------------------------------------------------------------------
# pkg-config
# ---------------------------------------------------------------------
pkgconfig: | $(LIBDIR)
	@printf '%s\n' \
	  'prefix=$(PREFIX)' \
	  'exec_prefix=$${prefix}' \
	  'libdir=$${exec_prefix}/lib' \
	  'includedir=$${prefix}/include/cxhttpupload' \
	  '' \
	  'Name: libcxhttpupload' \
	  'Description: HTTP large file upload wrapper based on libcurl' \
	  'Version: $(VER)' \
	  'Requires: libcurl' \
	  'Libs: -L$${libdir} -lcxhttpupload' \
	  'Cflags: -I$${includedir}' > $(LIBDIR)/libcxhttpupload.pc
	@echo "[OK] $(LIBDIR)/libcxhttpupload.pc"

# ---------------------------------------------------------------------
# 安装 / 卸载
# ---------------------------------------------------------------------
install: all pkgconfig
	install -d $(DESTDIR)$(PREFIX)/lib $(DESTDIR)$(PREFIX)/include/cxhttpupload \
	           $(DESTDIR)$(PREFIX)/lib/pkgconfig
	install -m 644 $(LIBDIR)/$(STATICLIB) $(DESTDIR)$(PREFIX)/lib/
	install -m 755 $(LIBDIR)/$(REALNAME) $(DESTDIR)$(PREFIX)/lib/
	ln -sf $(REALNAME) $(DESTDIR)$(PREFIX)/lib/$(SONAME)
	ln -sf $(REALNAME) $(DESTDIR)$(PREFIX)/lib/libcxhttpupload.so
	install -m 644 cx_http_upload.h $(DESTDIR)$(PREFIX)/include/cxhttpupload/
	install -m 644 $(LIBDIR)/libcxhttpupload.pc $(DESTDIR)$(PREFIX)/lib/pkgconfig/
	-ldconfig 2>/dev/null || true

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/lib/$(STATICLIB) \
	      $(DESTDIR)$(PREFIX)/lib/$(REALNAME) \
	      $(DESTDIR)$(PREFIX)/lib/$(SONAME) \
	      $(DESTDIR)$(PREFIX)/lib/libcxhttpupload.so \
	      $(DESTDIR)$(PREFIX)/lib/pkgconfig/libcxhttpupload.pc
	rm -rf $(DESTDIR)$(PREFIX)/include/cxhttpupload

clean:
	rm -rf $(BUILD) $(LIBDIR)

distclean: clean
	rm -rf $(DISTDIR)
