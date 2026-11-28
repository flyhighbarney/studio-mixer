#!/usr/bin/env bash
# Studio Mixer: builds the offline DSP tests (dsp-test.exe, dsp-render.exe) with g++.
# usage: tests/dsp/build.sh [build-folder]   (default: $TEMP/studio-mixer-dsp-tests, never inside the repo)
# Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
src="$here/../../src/dsp"
out="${1:-${TEMP:-${TMPDIR:-/tmp}}/studio-mixer-dsp-tests}"
mkdir -p "$out/obj"

flags=(-std=c++17 -O2 -Wall -Wextra)
exe=""
link=()
# Static runtime on Windows: another mingw (Git for Windows) may be first on PATH at run time, and its DLLs differ.
case "$(uname -s)" in MINGW* | MSYS* | CYGWIN*) exe=".exe"; link=(-static) ;; esac

# One object per source, rebuilt when the file or any header is newer than it.
pids=()
objs_dsp=()
objs_test=()
newest_header=0
for h in "$src"/*.hpp "$here"/*.hpp; do
	t=$(stat -c %Y "$h")
	((t > newest_header)) && newest_header=$t
done
compile() { # <source> <object>
	if [[ ! -f "$2" ]] || (($(stat -c %Y "$1") > $(stat -c %Y "$2"))) || ((newest_header > $(stat -c %Y "$2"))); then
		echo "g++ $(basename "$1")"
		g++ "${flags[@]}" -c "$1" -o "$2" &
		pids+=($!)
	fi
}
for f in "$src"/*.cpp; do
	o="$out/obj/lib-$(basename "$f" .cpp).o"
	compile "$f" "$o"
	objs_dsp+=("$o")
done
for f in "$here"/dsp-test.cpp "$here"/test-*.cpp; do
	o="$out/obj/$(basename "$f" .cpp).o"
	compile "$f" "$o"
	objs_test+=("$o")
done
compile "$here/dsp-render.cpp" "$out/obj/dsp-render.o"
failed=0
for p in "${pids[@]+"${pids[@]}"}"; do wait "$p" || failed=1; done
((failed == 0)) || { echo "compile failed" >&2; exit 1; }

g++ "${link[@]+"${link[@]}"}" "${objs_test[@]}" "${objs_dsp[@]}" -o "$out/dsp-test$exe"
g++ "${link[@]+"${link[@]}"}" "$out/obj/dsp-render.o" "${objs_dsp[@]}" -o "$out/dsp-render$exe"
echo "built: $out/dsp-test$exe  $out/dsp-render$exe"
