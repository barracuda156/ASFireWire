# tools/legacyhal — the M2.8 CoreAudio HAL integration for the legacy-macOS
# port: one streaming daemon (daemon/asfwaudiod, C++23 over libasfwlegacy.a)
# and two per-OS HAL shims over shared memory + Mach IPC (shim-asp for 10.15
# AudioServerPlugIn, shim-ahp for 10.6 AudioHardwarePlugIn), sharing the C99
# headers in shared/ and the client library in client/. See README.md and
# ASFWDriver/Async/Legacy/BUILD_PLAN.md ("M2.8 plan", "M2.8-C/D output").
#
# The shims are per-OS: build the one for the machine you are on.
#
#   make daemon              build asfwaudiod (needs a macOS SDK)
#   make shim-asp            build the 10.15 .driver bundle
#   make shim-ahp            build the 10.6 .plugin bundle (system gcc)
#   make check               host checks (daemon math + shared headers; any OS)
#   make install-daemon      install asfwaudiod + the launchd plist template
#   make install-shim-asp / install-shim-ahp
#
# Tunables pass through to each sub-make (`?=` contract).

CXX      ?= c++
CC       ?= cc
CXXSTD   ?= c++23
CXXFLAGS ?= -O2 -g
CFLAGS   ?= -O2 -g
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=
ARCHFLAGS ?=
PREFIX  ?= /usr/local
DESTDIR ?=
INSTALL ?= install

SUBMAKE_VARS = CXX="$(CXX)" CC="$(CC)" CXXSTD="$(CXXSTD)" CXXFLAGS="$(CXXFLAGS)" \
               CFLAGS="$(CFLAGS)" CPPFLAGS="$(CPPFLAGS)" LDFLAGS="$(LDFLAGS)" \
               LDLIBS="$(LDLIBS)" PREFIX="$(PREFIX)" DESTDIR="$(DESTDIR)" \
               INSTALL="$(INSTALL)"
DAEMON_VARS = $(SUBMAKE_VARS) ARCHFLAGS="$(ARCHFLAGS)"

.PHONY: all daemon shim-asp shim-ahp halplay check install-daemon install-shim-asp install-shim-ahp clean

all: daemon

daemon:
	$(MAKE) -C daemon $(DAEMON_VARS)

# The shims keep their own ARCHFLAGS defaults (x86_64 / ppc); pass
# ARCHFLAGS explicitly to override.
shim-asp:
	$(MAKE) -C shim-asp $(SUBMAKE_VARS)

shim-ahp:
	$(MAKE) -C shim-ahp $(SUBMAKE_VARS)

# CoreAudio test client for either shim (system compiler, like the shims).
halplay: check/halplay
check/halplay: check/halplay.c
	$(CC) -O2 -Wall $(ARCHFLAGS) -o $@ $< -framework CoreAudio -framework CoreFoundation -lm

check:
	$(MAKE) -C daemon check $(DAEMON_VARS)

install-daemon:
	$(MAKE) -C daemon install $(DAEMON_VARS)

install-shim-asp:
	$(MAKE) -C shim-asp install $(SUBMAKE_VARS)

install-shim-ahp:
	$(MAKE) -C shim-ahp install $(SUBMAKE_VARS)

clean:
	$(MAKE) -C daemon clean $(DAEMON_VARS)
	$(MAKE) -C shim-asp clean $(SUBMAKE_VARS)
	$(MAKE) -C shim-ahp clean $(SUBMAKE_VARS)
	rm -f check/halplay
