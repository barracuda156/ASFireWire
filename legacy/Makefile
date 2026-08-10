# legacy/Makefile -- static archive for the legacy-port upper stack (M1)
#
# Builds libasfwlegacy.a from the M1 file set in sources.mk (ConfigROM scan +
# Discovery + DeviceProfiles closure over the IOFireWireLib backend -- see
# ASFWDriver/Async/Legacy/BUILD_PLAN.md task A1 for what's in/out). Compiles
# each source with ASFW_LEGACY_HOST defined and the vendored DriverKit mock
# tree (tests/mocks/DriverKit/) on the include path -- there is no real
# DriverKit SDK on either legacy target (see BUILD_PLAN.md Phase B).
#
# Same packaging contract as tools/legacybus_probe/Makefile: every tunable
# uses `?=`, and the flags the sources actually need are kept separate and
# appended at the use site, so CXX/CXXFLAGS/CPPFLAGS/LDFLAGS/DESTDIR/PREFIX
# on the command line override without losing what's required.
#
#   make                     build libasfwlegacy.a (needs a macOS SDK)
#   make install              honours DESTDIR and PREFIX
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
ARCHFLAGS ?=
AR       ?= ar
RANLIB   ?= ranlib

PREFIX  ?= /usr/local
LIBDIR  ?= $(PREFIX)/lib
DESTDIR ?=
INSTALL ?= install

ASFW_ROOT = ..
OBJDIR    = build-legacy

include sources.mk

# Required by the sources regardless of what the packager passes in.
# ASFW_LEGACY_HOST swaps <DriverKit/...> for the vendored mock tree (or, for
# IOReturn/IOTypes, plain IOKit) across the ASFWDriver headers this pulls in
# -- see BUILD_PLAN.md Phase B. -I legacy/mockroot resolves <DriverKit/...>
# to the vendored mock tree WITHOUT exposing tests/mocks' sibling shims
# (libkern/, mach/, os/), which would shadow the real macOS SDK headers
# on target (see Async/Legacy/README.md's mock-shadowing note); -I
# $(ASFW_ROOT) is the repo root. The sources themselves use only "../"-
# relative quote-includes (verified by a full closure walk from the
# sources.mk roots -- zero unresolved quote-includes), but B1's mode
# definition puts the repo root on the path regardless, so it stays here
# too for parity with that decision. -I ASFWDriver/Testing is NOT optional:
# 9 of the mock headers (IODispatchQueue.h, IOMemoryMap.h, OSSharedPtr.h,
# OSAction.h, IOService.h, IODispatchSource.h, IOInterruptDispatchSource.h,
# IOTimerDispatchSource.h, OSObject.h) do a bare #include "HostDriverKitStubs.hpp"
# with no relative path, same as the CMake host-test build's
# ${ASFW_DRIVER_DIR}/Testing include dir -- without it those includes fail.
LEGACY_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -DASFW_LEGACY_HOST \
                  -I$(ASFW_ROOT)/legacy/mockroot -I$(ASFW_ROOT) \
                  -I$(ASFW_ROOT)/ASFWDriver/Testing

# LDFLAGS has no effect on this target (ar does not link) -- kept as a `?=`
# only for contract parity with the probe template; nothing appends it.
ALL_CXXFLAGS = $(LEGACY_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)

LEGACY_LIB  = libasfwlegacy.a
LEGACY_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(LEGACY_SOURCES))

.PHONY: all install clean

all: $(LEGACY_LIB)

$(LEGACY_LIB): $(LEGACY_OBJS)
	$(AR) rcs $@ $(LEGACY_OBJS)
	$(RANLIB) $@

# Objects are mirrored under $(OBJDIR) at the source's path relative to the
# repo root -- never written beside the source -- so basenames that repeat
# across directories (none currently do in sources.mk; see BUILD_PLAN.md C1
# output) can never collide.
$(OBJDIR)/%.o: $(ASFW_ROOT)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

install: $(LEGACY_LIB)
	$(INSTALL) -d $(DESTDIR)$(LIBDIR)
	$(INSTALL) -m 644 $(LEGACY_LIB) $(DESTDIR)$(LIBDIR)/$(LEGACY_LIB)

clean:
	rm -rf $(OBJDIR) $(LEGACY_LIB)
