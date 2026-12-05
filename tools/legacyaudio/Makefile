# legacyaudio — the M2.5/M2.6 composition-root CLI for the legacy-macOS port's
# AMDTP audio TX path.
#
# Wires FireWireLibBusImpl + ROMScanner + DeviceRegistry + DeviceManager (bus
# discovery, same as tools/legacydice) with the DICE control plane
# (owner claim, clock select, RX stream registers, GLOBAL_ENABLE per Linux
# dice-stream.c), the NuDCL transmit ring (ASFWDriver/Isoch/Legacy/
# NuDclTxRing, the dclprobe-proven S400 design) and a blocking-mode AM824
# encoder (amdtp_tx_encoder) to stream audio to a DICE device: a test tone, or
# a WAV/AIFF playlist decoded off the hot path by the M2.6 producer seam
# (pcm_file + sample_fifo + file_producer). See BUILD_PLAN.md's "M2.5 plan"
# and "M2.6 plan" for the frozen designs.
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
#   make check               host checks: encoder + producer seam — no SDK, any OS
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
AUDIO_OBJ = main.o audio_session.o flip_burn_plan.o amdtp_tx_encoder.o sample_source.o \
            sample_fifo.o pcm_file.o file_producer.o ir_observer.o rt_thread.o wire_math.o

.PHONY: all check install clean

all: $(AUDIO)

$(AUDIO): $(AUDIO_OBJ) $(LEGACY_LIB)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(AUDIO_OBJ) $(LEGACY_LIB) $(ALL_LDLIBS)

RING_HDRS = $(ASFW_ROOT)/ASFWDriver/Isoch/Legacy/NuDclTxRing.hpp \
            $(ASFW_ROOT)/ASFWDriver/Isoch/Legacy/NuDclRxRing.hpp

main.o: main.cpp audio_session.hpp flip_burn_plan.hpp file_producer.hpp $(RING_HDRS)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

flip_burn_plan.o: flip_burn_plan.cpp flip_burn_plan.hpp audio_session.hpp $(RING_HDRS)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# The session machinery (M2.8-C split): shared by reference with
# tools/legacyhal/daemon, which compiles this same file.
audio_session.o: audio_session.cpp audio_session.hpp amdtp_tx_encoder.hpp sample_source.hpp \
        sample_fifo.hpp file_producer.hpp ir_observer.hpp ir_sink.hpp $(RING_HDRS)
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

ir_observer.o: ir_observer.cpp ir_observer.hpp ir_sink.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

amdtp_tx_encoder.o: amdtp_tx_encoder.cpp amdtp_tx_encoder.hpp sample_source.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

sample_source.o: sample_source.cpp sample_source.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

sample_fifo.o: sample_fifo.cpp sample_fifo.hpp sample_source.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

pcm_file.o: pcm_file.cpp pcm_file.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

file_producer.o: file_producer.cpp file_producer.hpp pcm_file.hpp sample_fifo.hpp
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

# Host checks: the encoder, the containers, the FIFO and the producer are all
# platform-free (POSIX threads aside), so these build and run on any OS — no
# SDK, no frameworks, no mocks. wire_math_test precedent from tools/dclprobe.
ENCODER_CHECK_SRCS = encoder_test.cpp amdtp_tx_encoder.cpp sample_source.cpp \
                     $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883/CipHeader.cpp \
                     $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883/DbcCounter.cpp
# The M2.6 producer seam: containers, FIFO, channel mapping, producer thread.
SOURCE_CHECK_SRCS = source_test.cpp pcm_file.cpp sample_fifo.cpp sample_source.cpp \
                    file_producer.cpp
# The M2.8-B1 IR observer: the CIP parser round-trips through the same
# builder the TX path transmits with.
IR_CHECK_SRCS = ir_observer_test.cpp ir_observer.cpp \
                $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883/CipHeader.cpp

check: encoder_test source_test ir_observer_test
	./encoder_test
	./source_test
	./ir_observer_test

encoder_test: $(ENCODER_CHECK_SRCS) amdtp_tx_encoder.hpp sample_source.hpp
	$(CXX) -std=$(CXXSTD) -Wall -Wextra -I$(ASFW_ROOT) $(CPPFLAGS) $(CXXFLAGS) \
		-o $@ $(ENCODER_CHECK_SRCS)

source_test: $(SOURCE_CHECK_SRCS) pcm_file.hpp sample_fifo.hpp sample_source.hpp \
             file_producer.hpp
	$(CXX) -std=$(CXXSTD) -Wall -Wextra -I$(ASFW_ROOT) $(CPPFLAGS) $(CXXFLAGS) \
		-o $@ $(SOURCE_CHECK_SRCS) -lpthread

ir_observer_test: $(IR_CHECK_SRCS) ir_observer.hpp ir_sink.hpp
	$(CXX) -std=$(CXXSTD) -Wall -Wextra -I$(ASFW_ROOT) $(CPPFLAGS) $(CXXFLAGS) \
		-o $@ $(IR_CHECK_SRCS)

install: $(AUDIO)
	$(INSTALL) -d $(DESTDIR)$(BINDIR)
	$(INSTALL) -m 755 $(AUDIO) $(DESTDIR)$(BINDIR)/$(AUDIO)

# Only this tool's own artifacts — libasfwlegacy.a has its own lifecycle.
clean:
	rm -f $(AUDIO) $(AUDIO_OBJ) encoder_test source_test ir_observer_test
