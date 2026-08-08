# dclprobe — NuDCL isochronous transmit probe
#
# Packaging contract: every tunable below uses `?=`, and the flags this build
# *requires* are kept in separate variables that are appended at the use site.
# That way a packager (MacPorts, pkgsrc, Homebrew, a hand-rolled cross build)
# can pass CC/CXX/CFLAGS/CXXFLAGS/CPPFLAGS/LDFLAGS/DESTDIR/PREFIX on the make
# command line — which overrides even `=` assignments — without losing the
# flags the sources actually need. Nothing here hardcodes a prefix, an SDK
# path, an -arch, or a compiler.
#
#   make                     build the probe (needs a macOS SDK)
#   make check               build+run the host checks (needs no SDK, any OS)
#   make install             honours DESTDIR and PREFIX
#
# Example, MacPorts-style:
#   make CXX=${configure.cxx} CXXFLAGS="${configure.cxxflags}" \
#        LDFLAGS="${configure.ldflags}" PREFIX=${prefix}
#   make install DESTDIR=${destroot} PREFIX=${prefix}

CXX      ?= c++
CXXSTD   ?= c++11
CXXFLAGS ?= -O2 -g
CPPFLAGS ?=
LDFLAGS  ?=
LDLIBS   ?=
ARCHFLAGS ?=

PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin
DESTDIR ?=
INSTALL ?= install

# Required by the sources regardless of what the packager passes in. Listed
# first so a caller-supplied -O/-g/-std still wins.
PROBE_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra
# CoreFoundation for the CFPlugIn interfaces, IOKit for IOFireWireLib itself.
# Frameworks only — no third-party dependencies, so no pkg-config is needed.
PROBE_LDLIBS = -framework CoreFoundation -framework IOKit

ALL_CXXFLAGS = $(PROBE_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)
ALL_LDFLAGS  = $(ARCHFLAGS) $(LDFLAGS)
ALL_LDLIBS   = $(PROBE_LDLIBS) $(LDLIBS)

PROBE     = dclprobe
PROBE_SRC = main.cpp dcl_probe.cpp rt_thread.cpp wire_math.cpp
PROBE_OBJ = $(PROBE_SRC:.cpp=.o)

# The host checks cover the platform-free half only, so they build and run
# anywhere — including the machine a port is planned on.
TEST     = wire_math_test
TEST_SRC = wire_math_test.cpp wire_math.cpp
TEST_OBJ = $(TEST_SRC:.cpp=.test.o)

.PHONY: all check install clean

all: $(PROBE)

$(PROBE): $(PROBE_OBJ)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(PROBE_OBJ) $(ALL_LDLIBS)

%.o: %.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

$(TEST): $(TEST_OBJ)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(TEST_OBJ) $(LDLIBS)

%.test.o: %.cpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

check: $(TEST)
	./$(TEST)

install: $(PROBE)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(PROBE) $(DESTDIR)$(BINDIR)/$(PROBE)

clean:
	rm -f $(PROBE) $(TEST) $(PROBE_OBJ) $(TEST_OBJ)

main.o dcl_probe.o: dcl_probe.hpp wire_math.hpp
main.o rt_thread.o: rt_thread.hpp
wire_math.o wire_math.test.o wire_math_test.test.o: wire_math.hpp
