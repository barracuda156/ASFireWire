# legacyscan — the M1 composition-root CLI for the legacy-macOS port
#
# Wires FireWireLibBusImpl + SpeedPolicy + ROMScanner + ConfigROMStore +
# DeviceRegistry + DeviceManager (see main.cpp's header comment and
# ASFWDriver/Async/Legacy/BUILD_PLAN.md task E1) and prints the full
# ROM/unit tree for every FireWire node it finds. Always links
# ../../legacy/libasfwlegacy.a (built via legacy/Makefile, task C1) --
# unlike tools/legacybus_probe there is no prior standalone behavior to
# preserve here, and duplicating the dozen-plus translation units this tool
# actually needs (ROMScanner, ConfigROMStore, DeviceRegistry, DeviceManager,
# ...) locally would defeat the point of the shared archive.
#
# Same packaging contract as tools/legacybus_probe/Makefile: every tunable
# uses `?=`, and the flags the sources actually need are kept separate and
# appended at the use site, so CXX/CXXFLAGS/CPPFLAGS/LDFLAGS/DESTDIR/PREFIX
# on the command line override without losing what's required.
#
#   make                     build legacyscan (builds libasfwlegacy.a first
#                             if needed; needs a macOS SDK)
#   make install             honours DESTDIR and PREFIX
#
# Example, MacPorts-style:
#   make CXX=${configure.cxx} CXXFLAGS="${configure.cxxflags}" \
#        LDFLAGS="${configure.ldflags}" PREFIX=${prefix}
#   make install DESTDIR=${destroot} PREFIX=${prefix}

CXX      ?= c++
CXXSTD   ?= c++23
CXXFLAGS ?= -O2 -g
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=
ARCHFLAGS ?=

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
DESTDIR ?=
INSTALL ?= install

ASFW_ROOT      = ../..
LEGACY_LIB_DIR = $(ASFW_ROOT)/legacy
LEGACY_LIB     = $(LEGACY_LIB_DIR)/libasfwlegacy.a

# Required by the sources regardless of what the packager passes in.
# ASFW_LEGACY_HOST swaps <DriverKit/...> for the vendored mock tree (or, for
# IOReturn/IOTypes, plain IOKit) across the ASFWDriver headers this pulls in
# -- see BUILD_PLAN.md Phase B. -I legacy/mockroot (DriverKit-only mock
# view; never -I tests/mocks, whose sibling shims shadow real SDK
# headers on target) / -I ASFWDriver/Testing match
# legacy/Makefile's own include path exactly, for the same reasons (see that
# Makefile's comment on the LEGACY_CXXFLAGS line).
SCAN_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -DASFW_LEGACY_HOST \
                -I$(ASFW_ROOT)/legacy/mockroot -I$(ASFW_ROOT) \
                -I$(ASFW_ROOT)/ASFWDriver/Testing
# CoreFoundation for the CFPlugIn interfaces, IOKit for IOFireWireLib itself.
SCAN_LDLIBS = -framework CoreFoundation -framework IOKit

ALL_CXXFLAGS = $(SCAN_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)
ALL_LDFLAGS  = $(ARCHFLAGS) $(LDFLAGS)
ALL_LDLIBS   = $(SCAN_LDLIBS) $(LDLIBS)

SCAN     = legacyscan
SCAN_OBJ = main.o

.PHONY: all install clean

all: $(SCAN)

$(SCAN): $(SCAN_OBJ) $(LEGACY_LIB)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(SCAN_OBJ) $(LEGACY_LIB) $(ALL_LDLIBS)

main.o: main.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# Recurses into legacy/ with the same tunables this invocation received, so
# a packager's CXX/CXXFLAGS/etc. overrides reach that build too. Always
# delegates to `make` there rather than duplicating its object list --
# legacy/Makefile is the single source of truth for what's in the archive.
$(LEGACY_LIB):
	$(MAKE) -C $(LEGACY_LIB_DIR) CXX="$(CXX)" CXXSTD="$(CXXSTD)" \
		CXXFLAGS="$(CXXFLAGS)" CPPFLAGS="$(CPPFLAGS)" \
		LDFLAGS="$(LDFLAGS)" ARCHFLAGS="$(ARCHFLAGS)"

install: $(SCAN)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(SCAN) $(DESTDIR)$(BINDIR)/$(SCAN)

# Only this tool's own artifacts -- libasfwlegacy.a has its own lifecycle
# (legacy/Makefile's own `clean`), not torn down as a side effect of
# cleaning legacyscan.
clean:
	rm -f $(SCAN) $(SCAN_OBJ)
