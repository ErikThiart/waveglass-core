# libmsi2500 build
#
#   make                 library (static + shared) and tools
#   make test            unit tests (no hardware), with AddressSanitizer + UBSan
#   make hwtest          hardware integration tests (needs a receiver attached)
#   make install         install to $(PREFIX) (default /usr/local)
#   make dist            release tarball in dist/
#   make ARCHS="arm64 x86_64"   universal binaries on macOS (needs universal libusb)

VERSION := $(shell sed -n 's/^\#define MSI2500_VERSION *"\(.*\)"/\1/p' include/msi2500.h)
MAJOR   := $(word 1,$(subst ., ,$(VERSION)))
MINOR   := $(word 2,$(subst ., ,$(VERSION)))

PREFIX  ?= /usr/local
LIBDIR  ?= $(PREFIX)/lib
INCDIR  ?= $(PREFIX)/include
BINDIR  ?= $(PREFIX)/bin
DESTDIR ?=

CC      ?= cc
OS      := $(shell uname -s)
USB_CFLAGS := $(shell pkg-config --cflags libusb-1.0)
USB_LIBS   := $(shell pkg-config --libs libusb-1.0)

ARCHFLAGS := $(foreach a,$(ARCHS),-arch $(a))
WARN      := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wconversion -Wno-sign-conversion
# CFLAGS / LDFLAGS from the command line are appended, never replace the essentials
CFLAGS    ?= -O2 -g
ALL_CFLAGS = -std=c11 $(WARN) $(ARCHFLAGS) -Iinclude $(USB_CFLAGS) $(CFLAGS)
LIBCFLAGS  = $(ALL_CFLAGS) -fPIC -fvisibility=hidden
LDLIBS    += $(USB_LIBS) -lpthread -lm

BUILD := build
DSP_LIBS := -lm $(if $(filter Darwin,$(OS)),-framework Accelerate)
SRCS  := src/msi2500.c src/core.c src/dsp.c
OBJS  := $(SRCS:src/%.c=$(BUILD)/%.o)
STATIC := $(BUILD)/libmsi2500.a

ifeq ($(OS),Darwin)
  LDLIBS      += -framework Accelerate
  SHARED      := $(BUILD)/libmsi2500.$(MAJOR).dylib
  SHARED_LINK := $(BUILD)/libmsi2500.dylib
  SHARED_FLAGS = -dynamiclib -install_name @rpath/libmsi2500.$(MAJOR).dylib \
                 -compatibility_version $(MAJOR).$(MINOR) -current_version $(VERSION)
else
  SHARED      := $(BUILD)/libmsi2500.so.$(VERSION)
  SHARED_LINK := $(BUILD)/libmsi2500.so
  SHARED_FLAGS = -shared -Wl,-soname,libmsi2500.so.$(MAJOR)
  SONAME_LINK := libmsi2500.so.$(MAJOR)
endif

TOOLS := $(BUILD)/msi_info $(BUILD)/msi_rx $(BUILD)/msi_psd $(BUILD)/msi_fm $(BUILD)/msi_glitch \
         $(BUILD)/msi_settle $(BUILD)/msi_filters $(BUILD)/msi_monitor

all: $(STATIC) $(SHARED) $(TOOLS) $(BUILD)/libmsi2500.pc

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.c include/msi2500.h include/msi2500_dsp.h src/core.h | $(BUILD)
	$(CC) $(LIBCFLAGS) -c -o $@ $<

$(STATIC): $(OBJS)
	rm -f $@
	ar rcs $@ $^

$(SHARED): $(OBJS)
	$(CC) $(ARCHFLAGS) $(LDFLAGS) $(SHARED_FLAGS) -o $@ $^ $(LDLIBS)
	ln -sf $(notdir $@) $(SHARED_LINK)

$(BUILD)/msi_rx: tools/msi_rx.c $(STATIC)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $< $(STATIC) $(LDLIBS)

# hardware research tools built on the library (docs/research/log.md)
$(BUILD)/msi_settle $(BUILD)/msi_filters $(BUILD)/msi_monitor: $(BUILD)/%: tools/%.c $(STATIC)
	$(CC) $(ALL_CFLAGS) -Wno-conversion -Wno-shadow -Wno-double-promotion $(LDFLAGS) -o $@ $< $(STATIC) $(LDLIBS)

$(BUILD)/msi_info: tools/msi_info.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

$(BUILD)/msi_psd $(BUILD)/msi_fm $(BUILD)/msi_glitch: $(BUILD)/%: tools/%.c | $(BUILD)
	$(CC) $(ALL_CFLAGS) -Wno-conversion -Wno-shadow $(LDFLAGS) -o $@ $< -lm

$(BUILD)/libmsi2500.pc: libmsi2500.pc.in include/msi2500.h | $(BUILD)
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@LIBDIR@|$(LIBDIR)|' -e 's|@INCDIR@|$(INCDIR)|' \
	    -e 's|@VERSION@|$(VERSION)|' -e 's|@EXTRA_LIBS@|$(if $(filter Darwin,$(OS)), -framework Accelerate)|' $< > $@

# ---- tests ----------------------------------------------------------------

SAN := -fsanitize=address,undefined -fno-omit-frame-pointer

$(BUILD)/test_core: tests/test_core.c src/core.c src/core.h include/msi2500.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Wpedantic -O1 -g $(SAN) -Iinclude -o $@ tests/test_core.c src/core.c -lm

$(BUILD)/bench_core: tests/bench_core.c src/core.c src/core.h include/msi2500.h | $(BUILD)
	$(CC) -std=c11 -O2 $(ARCHFLAGS) -Iinclude -o $@ tests/bench_core.c src/core.c -lm

bench: $(BUILD)/bench_core $(BUILD)/bench_dsp
	$(BUILD)/bench_core
	$(BUILD)/bench_dsp

$(BUILD)/test_api: tests/test_api.c $(SRCS) src/core.h include/msi2500.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -O1 -g $(SAN) -Iinclude $(USB_CFLAGS) -o $@ tests/test_api.c $(SRCS) $(LDLIBS)

$(BUILD)/test_hw: tests/test_hw.c $(STATIC)
	$(CC) $(ALL_CFLAGS) -Wno-conversion $(LDFLAGS) -o $@ $< $(STATIC) $(LDLIBS)

$(BUILD)/test_dsp: tests/test_dsp.c src/dsp.c include/msi2500_dsp.h include/msi2500.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Wpedantic -O1 -g $(SAN) -Iinclude -o $@ tests/test_dsp.c src/dsp.c $(DSP_LIBS)

# the portable path (what Linux and Windows run), tested on macOS too
$(BUILD)/test_dsp_portable: tests/test_dsp.c src/dsp.c include/msi2500_dsp.h include/msi2500.h | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Wpedantic -O1 -g $(SAN) -DMSID_NO_ACCELERATE -Iinclude -o $@ tests/test_dsp.c src/dsp.c -lm

$(BUILD)/bench_dsp: tests/bench_dsp.c src/dsp.c include/msi2500_dsp.h | $(BUILD)
	$(CC) -std=c11 -O2 $(ARCHFLAGS) -Iinclude -o $@ tests/bench_dsp.c src/dsp.c $(DSP_LIBS)

test: $(BUILD)/test_core $(BUILD)/test_api $(BUILD)/test_dsp $(BUILD)/test_dsp_portable
	$(BUILD)/test_core
	$(BUILD)/test_api
	$(BUILD)/test_dsp
	$(BUILD)/test_dsp_portable

hwtest: $(BUILD)/test_hw
	$(BUILD)/test_hw

# ---- install / dist -----------------------------------------------------------

install: all
	install -d "$(DESTDIR)$(LIBDIR)/pkgconfig" "$(DESTDIR)$(INCDIR)" "$(DESTDIR)$(BINDIR)"
	install -m 644 include/msi2500.h include/msi2500_dsp.h "$(DESTDIR)$(INCDIR)/"
	install -m 644 $(STATIC) "$(DESTDIR)$(LIBDIR)/"
	install -m 755 $(SHARED) "$(DESTDIR)$(LIBDIR)/"
	ln -sf $(notdir $(SHARED)) "$(DESTDIR)$(LIBDIR)/$(notdir $(SHARED_LINK))"
	$(if $(SONAME_LINK),ln -sf $(notdir $(SHARED)) "$(DESTDIR)$(LIBDIR)/$(SONAME_LINK)")
	install -m 644 $(BUILD)/libmsi2500.pc "$(DESTDIR)$(LIBDIR)/pkgconfig/"
	install -m 755 $(BUILD)/msi_info $(BUILD)/msi_rx $(BUILD)/msi_psd $(BUILD)/msi_fm $(BUILD)/msi_monitor "$(DESTDIR)$(BINDIR)/"

uninstall:
	rm -f "$(DESTDIR)$(INCDIR)/msi2500.h" "$(DESTDIR)$(INCDIR)/msi2500_dsp.h" "$(DESTDIR)$(LIBDIR)"/libmsi2500.* \
	      "$(DESTDIR)$(LIBDIR)/pkgconfig/libmsi2500.pc" \
	      "$(DESTDIR)$(BINDIR)/msi_info" "$(DESTDIR)$(BINDIR)/msi_rx" "$(DESTDIR)$(BINDIR)/msi_psd" "$(DESTDIR)$(BINDIR)/msi_fm" "$(DESTDIR)$(BINDIR)/msi_monitor"

DISTNAME := libmsi2500-$(VERSION)-$(shell uname -s | tr A-Z a-z)-$(if $(ARCHS),$(subst $() ,-,$(ARCHS)),$(shell uname -m))

dist: all
	rm -rf dist/$(DISTNAME)
	$(MAKE) install DESTDIR="$(CURDIR)/dist/$(DISTNAME)" PREFIX=
	cp LICENSE README.md CHANGELOG.md dist/$(DISTNAME)/
	cd dist && tar czf $(DISTNAME).tar.gz $(DISTNAME) && shasum -a 256 $(DISTNAME).tar.gz > $(DISTNAME).tar.gz.sha256
	@echo "dist/$(DISTNAME).tar.gz"

clean:
	rm -rf $(BUILD) dist

# SoapySDR module without CMake (CMake build: see soapy/CMakeLists.txt).
#   make soapy && SOAPY_SDR_PLUGIN_PATH=$$PWD/build/soapy SoapySDRUtil --find
SOAPY_CFLAGS := $(shell pkg-config --cflags SoapySDR 2>/dev/null)
SOAPY_LIBS   := $(shell pkg-config --libs SoapySDR 2>/dev/null)
# On macOS the Command Line Tools ship a partial libc++ header set that shadows the SDK's
ifeq ($(shell uname -s),Darwin)
CXXSTD := -nostdinc++ -isystem $(shell xcrun --show-sdk-path)/usr/include/c++/v1
endif
soapy: $(BUILD)/soapy/libmsi2500Support.so

$(BUILD)/soapy/libmsi2500Support.so: soapy/SoapyMSi2500.cpp $(SRCS) include/msi2500.h src/core.h
	mkdir -p $(BUILD)/soapy
	$(CC) $(ALL_CFLAGS) -fPIC -Isrc -c src/core.c -o $(BUILD)/soapy/core.o
	$(CC) $(ALL_CFLAGS) -fPIC -Isrc -c src/msi2500.c -o $(BUILD)/soapy/msi2500.o
	$(CC) $(ALL_CFLAGS) -fPIC -Isrc -c src/dsp.c -o $(BUILD)/soapy/dsp.o
	$(CXX) $(CXXSTD) -O2 -std=c++11 -fPIC -shared -Iinclude $(SOAPY_CFLAGS) soapy/SoapyMSi2500.cpp \
	  $(BUILD)/soapy/core.o $(BUILD)/soapy/msi2500.o $(BUILD)/soapy/dsp.o $(SOAPY_LIBS) $(LDLIBS) -o $@

.PHONY: bench all test hwtest install uninstall dist clean soapy

# Waveglass Station: always-on logger with a web dashboard (Linux; see station/README.md)
STATION_SRCS := $(wildcard station/src/*.c)
STATION_WEB  := $(wildcard station/web/*)
$(BUILD)/waveglass-station: $(STATION_SRCS) station/src/*.h $(STATION_WEB) $(STATIC)
	$(CC) $(ALL_CFLAGS) -Wno-conversion -Wno-double-promotion -Wno-pedantic -DWEB_DIR='"station/web"' \
	  $(LDFLAGS) -o $@ $(STATION_SRCS) $(STATIC) $(LDLIBS) -ldl

station: $(BUILD)/waveglass-station
.PHONY: station
