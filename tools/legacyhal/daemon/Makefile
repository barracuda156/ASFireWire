# asfwaudiod — the legacy-macOS FireWire audio streaming daemon (M2.8-C).
#
# Composes tools/legacyaudio's session machinery (audio_session + encoder +
# IR observer, compiled here BY REFERENCE, not copied -- the established
# cross-tool pattern: legacyaudio compiles dclprobe's rt_thread/wire_math the
# same way) with the daemon's own pieces: the shared-memory plane, the Mach
# control service, the replay planner/shaper, the clock DLLs and the IR
# engine. Links libasfwlegacy.a like every legacy tool. See BUILD_PLAN.md's
# "M2.8 plan" and the "M2.8-C/D output" section.
#
# Same packaging contract as tools/legacyaudio/Makefile: every tunable uses
# `?=`, required flags stay separate and appended at the use site.
#
#   make                     build asfwaudiod (needs a macOS SDK)
#   make check               host checks: clock DLLs, replay planner, shm
#                            plane + IR engine, C99 header -- no SDK, any OS
#   make install             honours DESTDIR and PREFIX (sbin + launchd plist
#                            into $(PREFIX)/share/asfw/)
#
# Example, MacPorts-style:
#   make CXX=${configure.cxx} CXXFLAGS="${configure.cxxflags}" \
#        LDFLAGS="${configure.ldflags}" PREFIX=${prefix}
#   make install DESTDIR=${destroot} PREFIX=${prefix}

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
SBINDIR ?= $(PREFIX)/sbin
DATADIR ?= $(PREFIX)/share/asfw
DESTDIR ?=
INSTALL ?= install

ASFW_ROOT      = ../../..
LEGACY_LIB_DIR = $(ASFW_ROOT)/legacy
LEGACY_LIB     = $(LEGACY_LIB_DIR)/libasfwlegacy.a
AUDIO_DIR      = ../../legacyaudio
DCLPROBE_DIR   = ../../dclprobe
SHARED_DIR     = ../shared

DAEMON_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -DASFW_LEGACY_HOST \
                  -I$(ASFW_ROOT)/legacy/mockroot -I$(ASFW_ROOT) \
                  -I$(ASFW_ROOT)/ASFWDriver/Testing
DAEMON_LDLIBS = -framework CoreFoundation -framework IOKit

ALL_CXXFLAGS = $(DAEMON_CXXFLAGS) $(ARCHFLAGS) $(CPPFLAGS) $(CXXFLAGS)
ALL_LDFLAGS  = $(ARCHFLAGS) $(LDFLAGS)
ALL_LDLIBS   = $(DAEMON_LDLIBS) $(LDLIBS)

DAEMON = asfwaudiod
DAEMON_OBJ = main.o control_server.o shm_plane.o shm_source.o ir_engine.o tx_shaper.o \
             replay_planner.o clock_dll.o \
             audio_session.o amdtp_tx_encoder.o sample_source.o sample_fifo.o pcm_file.o \
             file_producer.o ir_observer.o rt_thread.o wire_math.o

.PHONY: all check install clean

all: $(DAEMON)

$(DAEMON): $(DAEMON_OBJ) $(LEGACY_LIB)
	$(CXX) $(ALL_LDFLAGS) -o $@ $(DAEMON_OBJ) $(LEGACY_LIB) $(ALL_LDLIBS)

main.o: main.cpp clock_dll.hpp control_server.hpp ir_engine.hpp replay_planner.hpp \
        shm_plane.hpp shm_source.hpp tx_shaper.hpp $(AUDIO_DIR)/audio_session.hpp \
        $(SHARED_DIR)/asfw_hal_shm.h $(SHARED_DIR)/asfw_hal_proto.h
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

control_server.o: control_server.cpp control_server.hpp shm_plane.hpp \
        $(SHARED_DIR)/asfw_hal_proto.h $(SHARED_DIR)/asfw_hal_shm.h
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

shm_plane.o: shm_plane.cpp shm_plane.hpp $(SHARED_DIR)/asfw_hal_shm.h
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

shm_source.o: shm_source.cpp shm_source.hpp $(SHARED_DIR)/asfw_hal_shm.h
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

ir_engine.o: ir_engine.cpp ir_engine.hpp replay_planner.hpp shm_source.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

tx_shaper.o: tx_shaper.cpp tx_shaper.hpp replay_planner.hpp shm_source.hpp clock_dll.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

replay_planner.o: replay_planner.cpp replay_planner.hpp spsc_ring.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

clock_dll.o: clock_dll.cpp clock_dll.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# tools/legacyaudio sources, by reference.
audio_session.o: $(AUDIO_DIR)/audio_session.cpp $(AUDIO_DIR)/audio_session.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

amdtp_tx_encoder.o: $(AUDIO_DIR)/amdtp_tx_encoder.cpp $(AUDIO_DIR)/amdtp_tx_encoder.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

sample_source.o: $(AUDIO_DIR)/sample_source.cpp $(AUDIO_DIR)/sample_source.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

sample_fifo.o: $(AUDIO_DIR)/sample_fifo.cpp $(AUDIO_DIR)/sample_fifo.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

pcm_file.o: $(AUDIO_DIR)/pcm_file.cpp $(AUDIO_DIR)/pcm_file.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

file_producer.o: $(AUDIO_DIR)/file_producer.cpp $(AUDIO_DIR)/file_producer.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

ir_observer.o: $(AUDIO_DIR)/ir_observer.cpp $(AUDIO_DIR)/ir_observer.hpp $(AUDIO_DIR)/ir_sink.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

# tools/dclprobe sources, by reference (rt_thread needs wire_math).
rt_thread.o: $(DCLPROBE_DIR)/rt_thread.cpp $(DCLPROBE_DIR)/rt_thread.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

wire_math.o: $(DCLPROBE_DIR)/wire_math.cpp $(DCLPROBE_DIR)/wire_math.hpp
	$(CXX) $(ALL_CXXFLAGS) -c -o $@ $<

$(LEGACY_LIB):
	$(MAKE) -C $(LEGACY_LIB_DIR) CXX="$(CXX)" CXXSTD="$(CXXSTD)" \
		CXXFLAGS="$(CXXFLAGS)" CPPFLAGS="$(CPPFLAGS)" \
		LDFLAGS="$(LDFLAGS)" ARCHFLAGS="$(ARCHFLAGS)"

# Host checks (no SDK, any OS). The clock DLLs, the replay planner, the shm
# plane + IR engine and the C99 header are platform-free by construction.
IEC_DIR = $(ASFW_ROOT)/ASFWDriver/Audio/Wire/IEC61883
CLOCK_CHECK_SRCS = clock_dll_test.cpp clock_dll.cpp
PLANNER_CHECK_SRCS = replay_planner_test.cpp replay_planner.cpp \
                     $(AUDIO_DIR)/amdtp_tx_encoder.cpp $(AUDIO_DIR)/sample_source.cpp \
                     $(IEC_DIR)/CipHeader.cpp $(IEC_DIR)/DbcCounter.cpp
SHM_CHECK_SRCS = shm_test.cpp shm_source.cpp ir_engine.cpp replay_planner.cpp \
                 $(AUDIO_DIR)/ir_observer.cpp $(AUDIO_DIR)/amdtp_tx_encoder.cpp \
                 $(AUDIO_DIR)/sample_source.cpp $(IEC_DIR)/CipHeader.cpp $(IEC_DIR)/DbcCounter.cpp
CHECK_CXXFLAGS = -std=$(CXXSTD) -Wall -Wextra -I$(ASFW_ROOT) $(CPPFLAGS) $(CXXFLAGS)

check: clock_dll_test replay_planner_test shm_test shm_layout_c_test
	./clock_dll_test
	./replay_planner_test
	./shm_test
	./shm_layout_c_test

clock_dll_test: $(CLOCK_CHECK_SRCS) clock_dll.hpp
	$(CXX) $(CHECK_CXXFLAGS) -o $@ $(CLOCK_CHECK_SRCS)

replay_planner_test: $(PLANNER_CHECK_SRCS) replay_planner.hpp spsc_ring.hpp
	$(CXX) $(CHECK_CXXFLAGS) -o $@ $(PLANNER_CHECK_SRCS)

shm_test: $(SHM_CHECK_SRCS) shm_source.hpp ir_engine.hpp $(SHARED_DIR)/asfw_hal_shm.h
	$(CXX) $(CHECK_CXXFLAGS) -o $@ $(SHM_CHECK_SRCS)

# The shared headers must stay valid C99 for the 10.6 system toolchain.
shm_layout_c_test: $(SHARED_DIR)/shm_layout_c_test.c $(SHARED_DIR)/asfw_hal_shm.h
	$(CC) -std=c99 -Wall -Wextra -pedantic $(CPPFLAGS) $(CFLAGS) -o $@ $<

install: $(DAEMON)
	$(INSTALL) -d $(DESTDIR)$(SBINDIR) $(DESTDIR)$(DATADIR)
	$(INSTALL) -m 755 $(DAEMON) $(DESTDIR)$(SBINDIR)/$(DAEMON)
	sed 's|@SBINDIR@|$(SBINDIR)|' org.asfw.legacyhal.daemon.plist.in \
		> $(DESTDIR)$(DATADIR)/org.asfw.legacyhal.daemon.plist

clean:
	rm -f $(DAEMON) $(DAEMON_OBJ) clock_dll_test replay_planner_test shm_test shm_layout_c_test
