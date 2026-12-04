#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
compiler="${CXX:-c++}"
build_dir="${1:-$(mktemp -d "${TMPDIR:-/tmp}/rlplayer-ci.XXXXXX")}"
mkdir -p "$build_dir"

python3 tools/gen_i18n_table.py --check
python3 tools/gen_native_i18n.py --check
python3 tools/check_native_i18n_coverage.py --check

for name in test_filter_family test_dither test_peq test_render_loop_dry; do
    printf '\nCompile and run %s\n' "$name"
    "$compiler" -std=c++20 -O2 -ffp-contract=off -pthread -Isrc \
        "tests/$name.cpp" -o "$build_dir/$name"
    "$build_dir/$name"
done
