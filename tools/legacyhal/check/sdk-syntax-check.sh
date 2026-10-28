#!/bin/sh
# sdk-syntax-check.sh -- Linux-side compile-surface check of the two HAL shims
# and the client library against the REAL Apple SDK headers, without a Mac.
#
# Fetches a blob-less sparse checkout of github.com/alexey-lysiuk/macos-sdk
# (the SDK mirror the project's global CLAUDE.md names) -- only usr/include
# and the CoreAudio / CoreFoundation / CarbonCore / IOKit framework headers
# of the 10.6 and 10.15 SDKs -- flattens the framework Headers dirs into an
# include tree, and runs `gcc -fsyntax-only` with `-nostdinc` over the SDK's
# libc headers: host gcc as x86_64 for 10.15, the powerpc-linux-gnu cross
# gcc (big-endian, 32-bit, `. ~/.local/ppc-toolchain/env.sh`) for 10.6. The
# same approach as ~/barracuda/darwin/gl/glstack/check/check-mac-headers.sh.
#
# Caveats (what this is NOT): no linking, no Mach ABI check beyond struct
# layout, no C++ (the daemon's Mac-only C++ needs the real libc++/libstdc++
# of the target). Apple-compiler-only macros are defined by hand:
# __APPLE_CC__=1 (TargetConditionals.h wants an Apple compiler; the value 1
# keeps CFString.h's gcc-only format attribute off), __LITTLE_ENDIAN__ /
# __ppc__ (the cross gcc spells them differently), __INTEL_COMPILER=1 on the
# 10.6 side (disables the same format attribute there).
#
# Usage: tools/legacyhal/check/sdk-syntax-check.sh [workdir]
#   workdir defaults to $TMPDIR/asfw-sdk-check (the checkout is ~160 MB).

set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
WORK=${1:-${TMPDIR:-/tmp}/asfw-sdk-check}
REPO=$WORK/sdkrepo
mkdir -p "$WORK"

if [ ! -d "$REPO/.git" ]; then
	git clone --depth 1 --filter=blob:none --sparse https://github.com/alexey-lysiuk/macos-sdk.git "$REPO"
	git -C "$REPO" sparse-checkout set \
		MacOSX10.6.sdk/usr/include \
		MacOSX10.6.sdk/System/Library/Frameworks/CoreFoundation.framework \
		MacOSX10.6.sdk/System/Library/Frameworks/CoreAudio.framework \
		MacOSX10.6.sdk/System/Library/Frameworks/IOKit.framework \
		MacOSX10.6.sdk/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/CarbonCore.framework \
		MacOSX10.15.sdk/usr/include \
		MacOSX10.15.sdk/System/Library/Frameworks/CoreFoundation.framework \
		MacOSX10.15.sdk/System/Library/Frameworks/CoreAudio.framework \
		MacOSX10.15.sdk/System/Library/Frameworks/CoreAudioTypes.framework \
		MacOSX10.15.sdk/System/Library/Frameworks/IOKit.framework
fi

flatten() { # version
	v=$1
	inc=$WORK/sysroot-$v/include
	mkdir -p "$inc"
	for fw in CoreFoundation CoreAudio IOKit CoreAudioTypes; do
		d=$REPO/MacOSX$v.sdk/System/Library/Frameworks/$fw.framework/Versions/A/Headers
		[ -d "$d" ] && ln -sfn "$d" "$inc/$fw"
	done
	if [ "$v" = 10.6 ]; then
		cc=$REPO/MacOSX10.6.sdk/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/CarbonCore.framework/Versions/A/Headers
		mkdir -p "$inc/Frameworks/CarbonCore.framework" "$inc/CoreServices"
		ln -sfn "$cc" "$inc/Frameworks/CarbonCore.framework/Headers"
		ln -sfn "$cc" "$inc/CarbonCore"
	fi
}
flatten 10.6
flatten 10.15

WARN="-Wall -Wextra -Wno-attributes -Wno-unknown-pragmas -Wno-multichar -Wno-format -Wno-unused-parameter"
rc=0

echo "== 10.15 x86_64 (host gcc)"
GCCINC=$(gcc -print-file-name=include)
for f in client/asfw_hal_client.c shim-asp/asfwhal_asp.c shared/shm_layout_c_test.c; do
	echo "-- $f"
	gcc -fsyntax-only -std=gnu99 -nostdinc -isystem "$GCCINC" \
		-isystem "$REPO/MacOSX10.15.sdk/usr/include" -I"$WORK/sysroot-10.15/include" \
		-D__APPLE__ -D__MACH__ -D__APPLE_CC__=1 -D__LITTLE_ENDIAN__=1 $WARN "$HERE/$f" || rc=1
done

if [ -f ~/.local/ppc-toolchain/env.sh ]; then
	. ~/.local/ppc-toolchain/env.sh
	echo "== 10.6 ppc (powerpc-linux-gnu-gcc-14)"
	PGCCINC=$(powerpc-linux-gnu-gcc-14 -print-file-name=include)
	for f in client/asfw_hal_client.c shim-ahp/asfwhal_ahp.c shared/shm_layout_c_test.c; do
		echo "-- $f"
		powerpc-linux-gnu-gcc-14 -fsyntax-only -std=gnu99 -nostdinc -isystem "$PGCCINC" \
			-isystem "$REPO/MacOSX10.6.sdk/usr/include" -I"$WORK/sysroot-10.6/include" \
			-D__APPLE__ -D__MACH__ -D__ppc__=1 -D__APPLE_CC__=1 -D__INTEL_COMPILER=1 $WARN "$HERE/$f" || rc=1
	done
else
	echo "== 10.6 ppc: skipped (no ~/.local/ppc-toolchain/env.sh)"
fi
exit $rc
