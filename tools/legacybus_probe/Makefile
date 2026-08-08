# legacybus_probe — runtime smoke test for FireWireLibBusImpl
#
# Unlike tools/dclprobe (which deliberately links nothing from ASFW), this
# links the real ASFWDriver/Async/Legacy/FireWireLibBusImpl.cpp -- it
# exercises the actual class the legacy port will use, not a standalone
# reimplementation. See main.cpp's header comment and README.md for what a
# run is meant to settle.
#
# Same packaging contract as tools/dclprobe/Makefile: every tunable uses
# `?=`, and the flags the sources actually need are kept separate and
# appended at the use site, so CXX/CXXFLAGS/CPPFLAGS/LDFLAGS/DESTDIR/PREFIX
# on the command line override without losing what's required.
#
#   make                     build the probe (needs a macOS SDK)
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

ASFW_ROOT = ../..
LEGACY_SRC_DIR = $(ASFW_ROOT)/ASFWDriver/Async/Legacy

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

PROBE     = legacybus_probe
PROBE_OBJ = main.o FireWireLibBusImpl.o

.PHONY: all install clean

all: $(PROBE)

$(PROBE): $(PROBE_OBJ)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(PROBE_OBJ) $(ALL_LDLIBS)

main.o: main.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# The real production source, not a copy -- built out of the ASFWDriver tree
# into an object file kept local to this tool's own directory.
FireWireLibBusImpl.o: $(LEGACY_SRC_DIR)/FireWireLibBusImpl.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

install: $(PROBE)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(PROBE) $(DESTDIR)$(BINDIR)/$(PROBE)

clean:
	rm -f $(PROBE) $(PROBE_OBJ)

main.o: $(LEGACY_SRC_DIR)/FireWireLibBusImpl.hpp
