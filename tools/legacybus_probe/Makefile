# legacybus_probe — runtime smoke test for FireWireLibBusImpl
#
# Unlike tools/dclprobe (which deliberately links nothing from ASFW), this
# links the real ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp -- it
# exercises the actual class the legacy port will use, not a standalone
# reimplementation. See main.cpp's header comment and README.md for what a
# run is meant to settle.
#
# Default mode links ../../legacy/libasfwlegacy.a (built via `legacy/Makefile`,
# see BUILD_PLAN.md task C1) instead of compiling FireWireLibBusImpl.cpp again
# here -- one build of that translation unit, shared with the rest of the
# legacy port. STANDALONE=1 restores this tool's original behavior (compile
# FireWireLibBusImpl.cpp locally, no dependency on legacy/ at all) so the
# probe never *requires* the library build to exist.
#
# Same packaging contract as tools/dclprobe/Makefile: every tunable uses
# `?=`, and the flags the sources actually need are kept separate and
# appended at the use site, so CXX/CXXFLAGS/CPPFLAGS/LDFLAGS/DESTDIR/PREFIX
# on the command line override without losing what's required.
#
#   make                     build the probe, linking libasfwlegacy.a
#                             (builds the library first if needed)
#   make STANDALONE=1        build the probe compiling FireWireLibBusImpl.cpp
#                             directly, no legacy/ dependency (today's
#                             pre-C2 behavior)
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

STANDALONE ?= 0

ASFW_ROOT = ../..
LEGACY_SRC_DIR = $(ASFW_ROOT)/ASFWDriver/Async/Legacy
LEGACY_LIB_DIR = $(ASFW_ROOT)/legacy
LEGACY_LIB     = $(LEGACY_LIB_DIR)/libasfwlegacy.a

# Required by the sources regardless of what the packager passes in.
# ASFW_LEGACY_HOST swaps <DriverKit/IOReturn.h> for the plain IOKit one
# across the ASFWDriver headers this pulls in -- see Async/AsyncTypes.hpp,
# Common/FWCommon.hpp, Common/ASFWIOReturn.hpp.
PROBE_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -DASFW_LEGACY_HOST
# CoreFoundation for the CFPlugIn interfaces, IOKit for IOFireWireLib itself.
PROBE_LDLIBS = -framework CoreFoundation -framework IOKit

ALL_CXXFLAGS = $(PROBE_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)
ALL_LDFLAGS  = $(ARCHFLAGS) $(LDFLAGS)
ALL_LDLIBS   = $(PROBE_LDLIBS) $(LDLIBS)

PROBE = legacybus_probe

ifeq ($(STANDALONE),1)
PROBE_OBJ  = main.o FireWireLibBusImpl.o
PROBE_LIBS =
else
PROBE_OBJ  = main.o
PROBE_LIBS = $(LEGACY_LIB)
endif

.PHONY: all install clean

all: $(PROBE)

$(PROBE): $(PROBE_OBJ) $(PROBE_LIBS)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(PROBE_OBJ) $(PROBE_LIBS) $(ALL_LDLIBS)

main.o: main.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# STANDALONE=1 only: the real production source, not a copy -- built out of
# the ASFWDriver tree into an object file kept local to this tool's own
# directory. Default mode gets the same translation unit via $(LEGACY_LIB).
FireWireLibBusImpl.o: $(LEGACY_SRC_DIR)/FireWireLibBusImpl.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# Recurses into legacy/ with the same tunables this invocation received, so
# a packager's CXX/CXXFLAGS/etc. overrides reach that build too. Always
# delegates to `make` there rather than duplicating its object list --
# legacy/Makefile is the single source of truth for what's in the archive.
$(LEGACY_LIB):
	$(MAKE) -C $(LEGACY_LIB_DIR) CXX="$(CXX)" CXXSTD="$(CXXSTD)" \
		CXXFLAGS="$(CXXFLAGS)" CPPFLAGS="$(CPPFLAGS)" \
		LDFLAGS="$(LDFLAGS)" ARCHFLAGS="$(ARCHFLAGS)"

install: $(PROBE)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(PROBE) $(DESTDIR)$(BINDIR)/$(PROBE)

# Only this tool's own artifacts -- libasfwlegacy.a has its own lifecycle
# (legacy/Makefile's own `clean`), not torn down as a side effect of
# cleaning the probe.
clean:
	rm -f $(PROBE) $(PROBE_OBJ)

main.o: $(LEGACY_SRC_DIR)/FireWireLibBusImpl.hpp
