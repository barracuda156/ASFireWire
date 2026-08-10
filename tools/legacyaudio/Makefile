# legacyaudio — the M2.5 composition-root CLI for the legacy-macOS port's
# AMDTP audio TX path.
#
# Wires FireWireLibBusImpl + ROMScanner + DeviceRegistry + DeviceManager (bus
# discovery, same as tools/legacydice) with the DICE control plane
# (owner claim, clock select, RX stream registers, GLOBAL_ENABLE per Linux
# dice-stream.c), the NuDCL transmit ring (ASFWDriver/Isoch/Legacy/
# NuDclTxRing, the dclprobe-proven S400 design) and a blocking-mode AM824
# encoder (amdtp_tx_encoder) to stream a test tone to a DICE device. See
# ASFWDriver/Async/Legacy/BUILD_PLAN.md "M2.5 plan" for the frozen design.
#
# Reuses tools/dclprobe/rt_thread.{hpp,cpp} by reference (compiled here, not
# copied): dclprobe stays frozen and standalone; this tool may point at its
# files, never the other way around.
#
# Same packaging contract as tools/legacydice/Makefile: every tunable uses
# `?=`, required flags stay separate and appended at the use site.
#
#   make                     build legacyaudio (builds libasfwlegacy.a first
#                             if needed; needs a macOS SDK)
#   make check               host checks for the encoder — no SDK, any OS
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
DCLPROBE_DIR   = ../dclprobe

# Required by the sources regardless of what the packager passes in — same
# reasoning as tools/legacydice/Makefile's DICE_CXXFLAGS (ASFW_LEGACY_HOST +
# the mocks include path, see BUILD_PLAN.md Phase B).
AUDIO_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -DASFW_LEGACY_HOST \
                 -I$(ASFW_ROOT)/legacy/mockroot -I$(ASFW_ROOT) \
                 -I$(ASFW_ROOT)/ASFWDriver/Testing
# CoreFoundation for the CFPlugIn interfaces, IOKit for IOFireWireLib itself.
AUDIO_LDLIBS = -framework CoreFoundation -framework IOKit

ALL_CXXFLAGS = $(AUDIO_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)
ALL_LDFLAGS  = $(ARCHFLAGS) $(LDFLAGS)
ALL_LDLIBS   = $(AUDIO_LDLIBS) $(LDLIBS)

AUDIO     = legacyaudio
# rt_thread.o needs wire_math.o: MachTimebase::AbsDeltaToNanos delegates to
# dclprobe::ScaleTimebaseDelta, which lives in wire_math.cpp so it stays
# host-testable (the PPC non-1/1-timebase arithmetic).
AUDIO_OBJ = main.o amdtp_tx_encoder.o rt_thread.o wire_math.o

.PHONY: all check install clean

all: $(AUDIO)

$(AUDIO): $(AUDIO_OBJ) $(LEGACY_LIB)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(AUDIO_OBJ) $(LEGACY_LIB) $(ALL_LDLIBS)

main.o: main.cpp amdtp_tx_encoder.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

amdtp_tx_encoder.o: amdtp_tx_encoder.cpp amdtp_tx_encoder.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

rt_thread.o: $(DCLPROBE_DIR)/rt_thread.cpp $(DCLPROBE_DIR)/rt_thread.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

wire_math.o: $(DCLPROBE_DIR)/wire_math.cpp $(DCLPROBE_DIR)/wire_math.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# Recurses into legacy/ with the same tunables this invocation received —
# legacy/Makefile is the single source of truth for the archive's contents.
$(LEGACY_LIB):
	$(MAKE) -C $(LEGACY_LIB_DIR) CXX="$(CXX)" CXXSTD="$(CXXSTD)" \
		CXXFLAGS="$(CXXFLAGS)" CPPFLAGS="$(CPPFLAGS)" \
		LDFLAGS="$(LDFLAGS)" ARCHFLAGS="$(ARCHFLAGS)"

# Host checks: the encoder and its IEC61883 dependencies are platform-free,
# so this builds and runs on any OS (no SDK, no frameworks, no mocks) —
# wire_math_test precedent from tools/dclprobe.
CHECK_SRCS = encoder_test.cpp amdtp_tx_encoder.cpp \
             $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883/CipHeader.cpp \
             $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883/DbcCounter.cpp

check: encoder_test
	./encoder_test

encoder_test: $(CHECK_SRCS) amdtp_tx_encoder.hpp
	$(CXX) -std=$(CXXSTD) -Wall -Wextra -I$(ASFW_ROOT) $(CPPFLAGS) $(CXXFLAGS) \
		-o $@ $(CHECK_SRCS)

install: $(AUDIO)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(AUDIO) $(DESTDIR)$(BINDIR)/$(AUDIO)

# Only this tool's own artifacts — libasfwlegacy.a has its own lifecycle.
clean:
	rm -f $(AUDIO) $(AUDIO_OBJ) encoder_test
