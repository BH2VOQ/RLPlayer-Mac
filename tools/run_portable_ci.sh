#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")/.."
compiler="${CXX:-c++}"
build_dir="${1:-$(mktemp -d "${TMPDIR:-/tmp}/rlplayer-ci.XXXXXX")}"
mkdir -p "$build_dir"

python3 tools/gen_i18n_table.py --check
python3 tools/gen_native_i18n.py --check
python3 tools/check_native_i18n_coverage.py --check
python3 tools/update_release_notes.py

for name in test_filter_family test_dither test_peq test_render_loop_dry; do
    printf '\nCompile and run %s\n' "$name"
    "$compiler" -std=c++20 -O2 -ffp-contract=off -pthread -Isrc \
        "tests/$name.cpp" -o "$build_dir/$name"
    "$build_dir/$name"
done

printf '\nMeasure filter references and check the AppKit data contract\n'
"$compiler" -std=c++20 -O2 -ffp-contract=off -pthread -Isrc \
    tools/filter_detail_reference.cpp -o "$build_dir/filter_detail_reference"
"$build_dir/filter_detail_reference" "$build_dir/filter_detail.generated.h"
python3 - "$build_dir/filter_detail.generated.h" <<'PY'
import json
import math
import re
import sys
from pathlib import Path

data = Path(sys.argv[1]).read_text()
entries = [json.loads(payload) for payload in re.findall(r'R"json\((.*)\)json"', data)]
presets = dict((item["name"], item) for item in entries)
assert len(entries) == len(presets) == 79
assert {item["stages"] for item in entries} == {1, 2}
for item in entries:
    assert item["ok"] and item["taps"] > 0
    assert item["outRate"] in (item["inRate"] * 4, item["inRate"] * 8)
    assert 0 < item["passHz"] <= item["stopHz"]
    for key in ("response", "passband", "delay", "impulse"):
        points = item[key]
        assert len(points) > 1, (item["name"], key)
        assert all(math.isfinite(x) and math.isfinite(y) for x, y in points)
        assert all(a[0] <= b[0] for a, b in zip(points, points[1:]))
    assert item["response"][0] == [0, 0]
    assert item["response"][-1][0] == item["outRate"] / 2
    assert max(abs(y) for _, y in item["impulse"]) == 1
print(f"{len(presets)} filter references verified")
PY
