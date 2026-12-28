# libdatachannel (WebRTC data channels: ICE, DTLS, SCTP over UDP), built from
# source as static libraries: the page's live data over UDP instead of TCP
# (docs/dev/webrtc.md). Without its media and WebSocket parts: only libjuice
# and usrsctp are linked with it, plus the OpenSSL kraken_doa has anyway.
#
# libdatachannel and libjuice are MPL-2.0, usrsctp BSD-3-Clause, plog (headers)
# MIT. The MPL files stay unmodified, so their source is the pinned commit.
#
# Used by the Makefile, CMakeLists.txt and the Dockerfile (`make -f rtc.mk
# rtc`). No -march: nothing in it is worth one, and the archives then fit
# every CPU of the architecture. Override for testing: make RTC_COMMIT=<sha>.

RTC_REPO ?= https://github.com/paullouisageneau/libdatachannel
# v0.24.9 (its submodules are pinned by the commit)
RTC_COMMIT ?= bdd115e4f8f303591cb8d1932efed4375036a112
RTC_DIR := libdatachannel
# one folder a commit: another pin builds beside the old one, nothing is deleted
# (-2: the build's options changed, so that an older build is not taken for it)
RTC_BUILD := $(RTC_DIR)/build-$(RTC_COMMIT)-2
RTC_LOG := $(RTC_BUILD).log
# in link order; libkrakenrtc.a (= libdatachannel.a) is made last: it existing = a complete build
RTC_A := $(RTC_BUILD)/libkrakenrtc.a
RTC_LIBS := $(RTC_A) $(RTC_BUILD)/libjuice.a $(RTC_BUILD)/libusrsctp.a
# (RTC_STATIC: no dllimport on Windows)
RTC_FLAGS := -isystem $(RTC_DIR)/include -DRTC_STATIC -DRTC_ENABLE_WEBSOCKET=0 -DRTC_ENABLE_MEDIA=0

# No DSCP mark on the packets (rtc_no_dscp.h). Not on Windows: the header does
# nothing there, and MSYS2 leaves its path inside the flags as /d/..., which the
# native compiler can't open.
RTC_WINDOWS := $(if $(findstring mingw,$(shell $(CC) -dumpmachine 2>/dev/null)),1,)
RTC_CFLAGS := $(if $(RTC_WINDOWS),,-include $(CURDIR)/include/networking/rtc_no_dscp.h)

.PHONY: rtc
rtc: $(RTC_A)

# `+`: its own make joins this make's jobserver (-j3 stays -j3)
$(RTC_A):
	@echo "libdatachannel: building $(RTC_COMMIT) (static; log: $(RTC_LOG))"
	@if ! git -C $(RTC_DIR) cat-file -e $(RTC_COMMIT)^{commit} 2>/dev/null; then \
		{ [ -d $(RTC_DIR)/.git ] || { git init -q $(RTC_DIR) && git -C $(RTC_DIR) remote add origin $(RTC_REPO); }; } && \
		git -C $(RTC_DIR) fetch -q --depth 1 origin $(RTC_COMMIT) || \
		{ echo "could not fetch libdatachannel $(RTC_COMMIT) - delete $(RTC_DIR) and run make again"; exit 1; }; \
	fi
	@git -C $(RTC_DIR) -c advice.detachedHead=false -c core.autocrlf=false checkout -q --force $(RTC_COMMIT)
	@git -C $(RTC_DIR) -c core.autocrlf=false submodule update -q --init --depth 1 deps/plog deps/usrsctp deps/libjuice || \
		{ echo "could not fetch libdatachannel's submodules - run make again"; exit 1; }
	@cmake -S $(RTC_DIR) -B $(RTC_BUILD) -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DNO_WEBSOCKET=ON -DNO_MEDIA=ON \
		-DCMAKE_C_FLAGS="$(CFLAGS) $(RTC_CFLAGS)" \
		-DNO_EXAMPLES=ON -DNO_TESTS=ON $(if $(OPENSSL_PREFIX),-DOPENSSL_ROOT_DIR=$(OPENSSL_PREFIX)) > $(RTC_LOG) 2>&1 || \
		{ tail -20 $(RTC_LOG); exit 1; }
	+@cmake --build $(RTC_BUILD) --target datachannel >> $(RTC_LOG) 2>&1 || \
		{ grep -E 'error|Error' $(RTC_LOG) | head -20; tail -5 $(RTC_LOG); exit 1; }
	@cp -f $(RTC_BUILD)/deps/libjuice/libjuice*.a $(RTC_BUILD)/libjuice.a
	@cp -f $(RTC_BUILD)/deps/usrsctp/usrsctplib/libusrsctp*.a $(RTC_BUILD)/libusrsctp.a
	@cp -f $(RTC_BUILD)/libdatachannel*.a $@.tmp && mv -f $@.tmp $@
	@echo "libdatachannel: $@"
