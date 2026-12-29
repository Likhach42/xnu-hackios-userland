#!/usr/bin/env bash
# Host tests of the user space: each includes the sources it tests, built with the host's cc. None needs a phone.
# This repository has to be the userland/ of the kernel's tree (its headers, tools/compat.sh).
#
#   tests/run.sh             all of them
#   tests/run.sh NAME...     those with NAME in their name
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(dirname "$HERE")                 # this repository
KERNEL=$(dirname "$ROOT")               # the tree it is in
[ -f "$KERNEL/tools/compat.sh" ] || { echo "run.sh: $ROOT is not the userland/ of the kernel's tree" >&2; exit 1; }
CC=${CC:-cc}
CLANG=${CLANG:-clang}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
# shellcheck source=../../tools/compat.sh
source "$KERNEL/tools/compat.sh"
ONLY=("$@")
passed=0 failures=()

wanted() {
	local name
	[ ${#ONLY[@]} -gt 0 ] || return 0
	for name in "${ONLY[@]}"; do [[ $1 != *"$name"* ]] || return 0; done
	return 1
}
# check NAME COMMAND...: its output is shown when it fails
check() {
	local name=$1; shift
	wanted "$name" || return 0
	if "$@" > "$WORK/$name.log" 2>&1; then
		echo "ok   $name"
		passed=$((passed + 1))
	else
		echo "FAIL $name"
		tail -20 "$WORK/$name.log"
		failures+=("$name")
	fi
}
# a test that is one program: built NAME CC-ARGUMENTS...
built() {
	local name=$1; shift
	"$CC" -std=c11 -Wall -Wextra -Werror -O2 "$@" -o "$WORK/$name" && "$WORK/$name"
}
# a test of scenarios, one a process: scenarios NAME COMPILER ARGUMENTS...
scenarios() {
	local name=$1 scenario list; shift
	"$@" -o "$WORK/$name" -lm || return 1
	list=$("$WORK/$name") || return 1
	[ -n "$list" ] || { echo "$name lists no scenario"; return 1; }
	for scenario in $list; do
		"$WORK/$name" "$scenario" || { echo "$name $scenario failed"; return 1; }
	done
}

read -ra SANITIZE <<< "$("$HERE/sanitizers.sh" "$CC")"
export ASAN_OPTIONS=detect_leaks=0
PLAIN=(-std=gnu11 -Wall -Wextra -Werror -O2 -pthread)
# a Mac's compiler turns blocks and the checking forms of memcpy() on by itself; the parts under test leave them out
HOST=()
[ "$(uname -s)" != Darwin ] || HOST=(-fno-blocks -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

# the first programs, against libmini's header as on the phone
for test in var_store_test to_bench_test init_test; do
	extra=()
	[ "$test" = to_bench_test ] || extra=("$HERE/darwin_host.c")
	check "$test" built "$test" -I"$ROOT/libsyscall/libmini" "$HERE/$test.c" ${extra[@]+"${extra[@]}"}
done

# Rust engines: crate unit tests + clippy, and var_store/to_bench host harnesses linked against Rust staticlibs
RUST_DIR="$ROOT/rust"
RUSTC_BIN=${RUSTC:-$(command -v rustc || true)}
CARGO_BIN=${CARGO:-$(command -v cargo || true)}
if [ -z "$RUSTC_BIN" ] && [ -x "$KERNEL/../rust/bin/rustc" ]; then
	RUSTC_BIN=$KERNEL/../rust/bin/rustc
	CARGO_BIN=$KERNEL/../rust/bin/cargo
fi
if [ -n "$RUSTC_BIN" ] && [ -n "$CARGO_BIN" ] && [ -f "$RUST_DIR/Cargo.toml" ]; then
	check rust_workspace_tests env PATH="$(dirname "$RUSTC_BIN"):$PATH" RUSTC="$RUSTC_BIN" \
		"$CARGO_BIN" test --offline --manifest-path "$RUST_DIR/Cargo.toml"
	if "$CARGO_BIN" --version >/dev/null 2>&1; then
		mkdir -p "$WORK/rust-target"
		if PATH="$(dirname "$RUSTC_BIN"):$PATH" RUSTC="$RUSTC_BIN" "$CARGO_BIN" build --offline --release \
			--manifest-path "$RUST_DIR/Cargo.toml" --target-dir "$WORK/rust-target" \
			-p hakios-varstore -p hakios-tobench -p hakios-cellular > "$WORK/rust-build.log" 2>&1; then
			check var_store_rust_test built var_store_rust_test -DHAKIOS_RUST -I"$ROOT/libsyscall/libmini" \
				"$HERE/var_store_test.c" "$HERE/darwin_host.c" "$WORK/rust-target/release/libhakios_varstore.a"
			check to_bench_rust_test built to_bench_rust_test -DHAKIOS_RUST -I"$ROOT/libsyscall/libmini" \
				"$HERE/to_bench_test.c" "$WORK/rust-target/release/libhakios_tobench.a"
			check cellular_inject_test built cellular_inject_test -I"$ROOT" \
				"$HERE/cellular_inject_test.c" "$WORK/rust-target/release/libhakios_cellular.a"
		fi
	fi
fi

check darwin_tools_test python3 "$HERE/darwin_tools_test.py"
check jb_preinstall_test python3 "$HERE/jb_preinstall_test.py"

# Darwin's headers the libraries include are empty files of the same names here
STUBS=$WORK/darwin-headers
for header in CoreFoundation/CoreFoundation.h CoreFoundation/CFPlugInCOM.h CoreAudioTypes/CoreAudioTypes.h mach/mach_time.h \
	sys/ioccom.h objc/message.h objc/runtime.h dispatch/dispatch.h sys/sysctl.h CoreMedia/CoreMedia.h CoreVideo/CoreVideo.h \
	IOSurface/IOSurfaceRef.h; do
	mkdir -p "$STUBS/$(dirname "$header")"
	: > "$STUBS/$header"
done
printf '#ifdef __APPLE__\n#include_next <sys/ioccom.h>\n#endif\n' > "$STUBS/sys/ioccom.h"
for test in audio_plugin_test record_analysis_test brightness_slider_test; do
	check "$test" scenarios "$test" "$CC" ${HOST[@]+"${HOST[@]}"} "${PLAIN[@]}" -Wno-multichar ${SANITIZE[@]+"${SANITIZE[@]}"} \
		-I"$STUBS" "$HERE/$test.c"
done
check camera_isp_test scenarios camera_isp_test "$CC" "${PLAIN[@]}" ${SANITIZE[@]+"${SANITIZE[@]}"} "$HERE/camera_isp_test.c"
if command -v "$CLANG" > /dev/null; then
	read -ra CLANG_SANITIZE <<< "$("$HERE/sanitizers.sh" "$CLANG")"
	TMPDIR=$WORK check camera_device_test scenarios camera_device_test "$CLANG" "${PLAIN[@]}" -fblocks \
		${CLANG_SANITIZE[@]+"${CLANG_SANITIZE[@]}"} -I"$STUBS" "$HERE/camera_device_test.c"
fi

# backboardd's touch screen and buttons: the part of each library between its own marker lines, cut out unchanged
mkdir -p "$WORK/inject26" "$WORK/inject" "$WORK/inject_sb"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- big thread stacks/p' \
	"$ROOT/base/src/inject26.c" > "$WORK/inject26/inject26_input.c"
check backboard_input_test scenarios backboard_input_test "$CC" ${HOST[@]+"${HOST[@]}"} "${PLAIN[@]}" \
	${SANITIZE[@]+"${SANITIZE[@]}"} -I"$WORK/inject26" -I"$ROOT/base/src" -I"$KERNEL/bsd/sys" "$HERE/backboard_input_test.c"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- containermanagerd/p' \
	"$ROOT/base/src/inject.c" > "$WORK/inject/inject_input.c"
check backboard_input16_test scenarios backboard_input16_test "$CC" ${HOST[@]+"${HOST[@]}"} "${PLAIN[@]}" \
	${SANITIZE[@]+"${SANITIZE[@]}"} -I"$WORK/inject" -I"$ROOT/base/src" -I"$KERNEL/bsd/sys" "$HERE/backboard_input16_test.c"
# SpringBoard's remote control, from its SEND macros to Control Center's fades
sed -n '/^#define SEND(type/,/^#define CC_FADE_MS/p' "$ROOT/base/src/inject_sb.c" |
	sed -e '/^#define SEND(/d' -e '/^#define SEND1(/,/objc_msgSend/d' > "$WORK/inject_sb/inject_sb_remote.c"
CALLS=()
if "$CC" -fsanitize=undefined -fno-sanitize=function -x c -c /dev/null -o "$WORK/calls.o" 2> /dev/null; then
	CALLS=(-fno-sanitize=function)
fi
check springboard_remote_test scenarios springboard_remote_test "$CC" ${HOST[@]+"${HOST[@]}"} "${PLAIN[@]}" \
	${SANITIZE[@]+"${SANITIZE[@]}"} ${CALLS[@]+"${CALLS[@]}"} -I"$WORK/inject_sb" "$HERE/springboard_remote_test.c"

echo "== $passed passed, ${#failures[@]} failed"
[ ${#failures[@]} -eq 0 ] || { printf 'FAILED: %s\n' "${failures[@]}"; exit 1; }
