# Makefile -- top-level orchestrator for the legacy-macOS port (10.6 PPC /
# 10.15 x86_64). Builds libasfwlegacy.a (legacy/Makefile, see
# ASFWDriver/Async/Legacy/BUILD_PLAN.md task C1) and its consumer tools
# (tools/legacybus_probe, tools/legacyscan, tools/legacydice,
# tools/legacyaudio), each of which
# has its own independent Makefile -- this just drives them all with one
# invocation and one shared set of tunables, so a packager doesn't have to
# know the subdirectory layout.
#
# UNRELATED to the DriverKit dext build: that's ./build.sh / project.yml /
# Xcode (see CLAUDE.md's Build Commands). This Makefile only touches
# legacy/ and tools/legacy{bus_probe,scan,dice,audio} -- it never builds
# ASFWDriver.xcodeproj or anything DriverKit-specific, and building the
# dext never needs this file.
#
# Same packaging contract as every Makefile under legacy/ and tools/: every
# tunable uses `?=`, propagated to each sub-make so a packager's overrides
# reach all four builds identically. Extra variables a given sub-Makefile
# doesn't declare (e.g. AR/RANLIB reaching the three tool builds, which don't
# use them) are harmless -- Make silently ignores unused ones.
#
#   make                     build libasfwlegacy.a and all four tools
#   make legacy               build only the library
#   make legacybus_probe      build only that tool (builds the library first)
#   make legacyscan           build only that tool (builds the library first)
#   make legacydice           build only that tool (builds the library first)
#   make legacyaudio          build only that tool (builds the library first)
#   make legacyhal            build asfwaudiod (tools/legacyhal/daemon)
#   make install              honours DESTDIR and PREFIX for all of them
#   make clean                cleans all of them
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
AR       ?= ar
RANLIB   ?= ranlib

PREFIX  ?= /usr/local
DESTDIR ?=
INSTALL ?= install

SUBMAKE_VARS = CXX="$(CXX)" CXXSTD="$(CXXSTD)" CXXFLAGS="$(CXXFLAGS)" \
               CPPFLAGS="$(CPPFLAGS)" LDFLAGS="$(LDFLAGS)" LDLIBS="$(LDLIBS)" \
               ARCHFLAGS="$(ARCHFLAGS)" AR="$(AR)" RANLIB="$(RANLIB)" \
               PREFIX="$(PREFIX)" DESTDIR="$(DESTDIR)" INSTALL="$(INSTALL)"

.PHONY: all install clean legacy legacybus_probe legacyscan legacydice legacyaudio legacyhal

all: legacy legacybus_probe legacyscan legacydice legacyaudio legacyhal

legacy:
	$(MAKE) -C legacy $(SUBMAKE_VARS)

# Each tool's own Makefile already recurses into legacy/ itself (its own
# libasfwlegacy.a prerequisite rule) -- depending on `legacy` here too is
# harmless, Make won't repeat already-up-to-date work.
legacybus_probe: legacy
	$(MAKE) -C tools/legacybus_probe $(SUBMAKE_VARS)

legacyscan: legacy
	$(MAKE) -C tools/legacyscan $(SUBMAKE_VARS)

legacydice: legacy
	$(MAKE) -C tools/legacydice $(SUBMAKE_VARS)

legacyaudio: legacy
	$(MAKE) -C tools/legacyaudio $(SUBMAKE_VARS)

legacyhal: legacy
	$(MAKE) -C tools/legacyhal daemon $(SUBMAKE_VARS)

install: all
	$(MAKE) -C legacy install $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacybus_probe install $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyscan install $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacydice install $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyaudio install $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyhal install-daemon $(SUBMAKE_VARS)

clean:
	$(MAKE) -C legacy clean $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacybus_probe clean $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyscan clean $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacydice clean $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyaudio clean $(SUBMAKE_VARS)
	$(MAKE) -C tools/legacyhal clean $(SUBMAKE_VARS)
