# asfwhal_ahp.plugin — the Mac OS X 10.6 / 10.5 AudioHardwarePlugIn shim
# (M2.8-D2).
#
# A CFPlugIn bundle for /Library/Audio/Plug-Ins/HAL, loaded by every audio
# client process. Built with the SYSTEM toolchain only (gcc 4.2 / Xcode 3.x
# on 10.6): plain C99, CoreAudio + CoreFoundation, the shared client library
# (../client) and the shared headers (../shared) -- no MacPorts runtime may
# leak into other people's processes (M2.8 plan, decision 10). ppc-only by
# default: 10.6/PPC has no 64-bit userland. On 10.5 add a ppc64 slice with
# `ARCHFLAGS="-arch ppc -arch ppc64"` (interface v4 loads into 64-bit clients);
# `-arch i386 -arch x86_64` on an Intel 10.6.
#
#   make                     build asfwhal_ahp.plugin
#   make install             copy into $(DESTDIR)$(HALDIR) (default
#                            /Library/Audio/Plug-Ins/HAL); restart the apps
#                            (there is no daemon to restart on 10.6 -- each
#                            app loads the plug-in afresh)
#   make check               syntax-only compile of the C sources
#
# Same `?=` contract as the other legacy Makefiles.

CC       ?= cc
CFLAGS   ?= -O2 -g
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=
ARCHFLAGS ?= -arch ppc
MINVER   ?= -mmacosx-version-min=10.5

DESTDIR ?=
HALDIR  ?= /Library/Audio/Plug-Ins/HAL

BUNDLE   = asfwhal_ahp.plugin
EXEC     = asfwhal_ahp
SRCS     = asfwhal_ahp.c ../client/asfw_hal_client.c
HDRS     = ../client/asfw_hal_client.h ../shared/asfw_hal_shm.h ../shared/asfw_hal_proto.h

SHIM_CFLAGS = -std=gnu99 -Wall -Wextra -Wno-unused-parameter
SHIM_LDLIBS = -framework CoreAudio -framework CoreFoundation

ALL_CFLAGS  = $(SHIM_CFLAGS) $(ARCHFLAGS) $(MINVER) $(CPPFLAGS) $(CFLAGS)
ALL_LDFLAGS = $(ARCHFLAGS) $(MINVER) $(LDFLAGS) -bundle
ALL_LDLIBS  = $(SHIM_LDLIBS) $(LDLIBS)

.PHONY: all install check clean

all: $(BUNDLE)/Contents/MacOS/$(EXEC)

$(BUNDLE)/Contents/MacOS/$(EXEC): $(SRCS) $(HDRS) Info.plist
	mkdir -p $(BUNDLE)/Contents/MacOS $(BUNDLE)/Contents/Resources
	$(CC) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $(SRCS) $(ALL_LDLIBS) \
		-Wl,-exported_symbol,_ASFWHAL_AHP_Create
	cp Info.plist $(BUNDLE)/Contents/Info.plist
	printf 'BNDL????' > $(BUNDLE)/Contents/PkgInfo

check:
	$(CC) $(ALL_CFLAGS) -fsyntax-only $(SRCS)

install: all
	mkdir -p $(DESTDIR)$(HALDIR)
	rm -rf $(DESTDIR)$(HALDIR)/$(BUNDLE)
	cp -R $(BUNDLE) $(DESTDIR)$(HALDIR)/$(BUNDLE)
	@echo "installed $(DESTDIR)$(HALDIR)/$(BUNDLE) -- relaunch audio apps to load it"

clean:
	rm -rf $(BUNDLE)
