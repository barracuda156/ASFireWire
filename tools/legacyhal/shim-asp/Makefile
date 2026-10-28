# asfwhal_asp.driver — the macOS 10.15 AudioServerPlugIn shim (M2.8-D1).
#
# A CFPlugIn bundle for /Library/Audio/Plug-Ins/HAL, loaded by coreaudiod.
# Plain C99 over CoreAudio + CoreFoundation, plus the shared client library
# (../client) and the shared plane/protocol headers (../shared). Needs the
# macOS SDK (10.15 or later); ad-hoc code signing is applied so the bundle
# loads on a Gatekeeper-enabled host (`CODESIGN=` to skip).
#
#   make                     build asfwhal_asp.driver
#   make install             copy into $(DESTDIR)$(HALDIR) (default
#                            /Library/Audio/Plug-Ins/HAL); then
#                            `sudo killall coreaudiod` to reload
#   make check               syntax-only compile of the C sources
#
# Same `?=` contract as the other legacy Makefiles.

CC       ?= cc
CFLAGS   ?= -O2 -g
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=
ARCHFLAGS ?= -arch x86_64
MINVER   ?= -mmacosx-version-min=10.15
CODESIGN ?= codesign -s -

DESTDIR ?=
HALDIR  ?= /Library/Audio/Plug-Ins/HAL

BUNDLE   = asfwhal_asp.driver
EXEC     = asfwhal_asp
SRCS     = asfwhal_asp.c ../client/asfw_hal_client.c
HDRS     = ../client/asfw_hal_client.h ../shared/asfw_hal_shm.h ../shared/asfw_hal_proto.h

SHIM_CFLAGS = -std=gnu99 -Wall -Wextra -Wno-unused-parameter -fvisibility=hidden
SHIM_LDLIBS = -framework CoreAudio -framework CoreFoundation

ALL_CFLAGS  = $(SHIM_CFLAGS) $(ARCHFLAGS) $(MINVER) $(CPPFLAGS) $(CFLAGS)
ALL_LDFLAGS = $(ARCHFLAGS) $(MINVER) $(LDFLAGS) -bundle
ALL_LDLIBS  = $(SHIM_LDLIBS) $(LDLIBS)

.PHONY: all install check clean

all: $(BUNDLE)/Contents/MacOS/$(EXEC)

$(BUNDLE)/Contents/MacOS/$(EXEC): $(SRCS) $(HDRS) Info.plist
	mkdir -p $(BUNDLE)/Contents/MacOS $(BUNDLE)/Contents/Resources
	$(CC) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $(SRCS) $(ALL_LDLIBS) \
		-Wl,-exported_symbol,_ASFWHAL_ASP_Create
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	printf 'BNDL????' > $(BUNDLE)/Contents/PkgInfo
	@if [ -n "$(CODESIGN)" ]; then $(CODESIGN) -f $(BUNDLE) || echo "codesign skipped"; fi

check:
	$(CC) $(ALL_CFLAGS) -fsyntax-only $(SRCS)

install: all
	mkdir -p $(DESTDIR)$(HALDIR)
	rm -rf $(DESTDIR)$(HALDIR)/$(BUNDLE)
	cp -R $(BUNDLE) $(DESTDIR)$(HALDIR)/$(BUNDLE)
	@echo "installed $(DESTDIR)$(HALDIR)/$(BUNDLE) -- run: sudo killall coreaudiod"

clean:
	rm -rf $(BUNDLE)
