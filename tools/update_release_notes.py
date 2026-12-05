#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check release notes, or fill notes in a manifest before publication/signing."""

import argparse
import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]


def notes_for(releases, version):
    entries = releases.get(version.removeprefix("v"))
    if not isinstance(entries, list) or not entries or any(
        not isinstance(entry, str) or not entry.strip() for entry in entries
    ):
        raise ValueError(f"{version}: add non-empty entries to docs/macos-release-notes.json")
    return "\n".join(f"• {entry.strip()}" for entry in entries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--write-manifest", type=Path, help="update an unsigned manifest or payload")
    args = parser.parse_args()
    try:
        releases = json.loads((ROOT / "docs/macos-release-notes.json").read_text(encoding="utf-8"))
        version_file = (ROOT / "src/version.h").read_text(encoding="utf-8")
        match = re.search(r'^#define RLPLAYER_VERSION "([^"]+)"', version_file, re.MULTILINE)
        if not match:
            raise ValueError("src/version.h: RLPLAYER_VERSION is missing")
        version = match[1]
        notes_for(releases, version)

        path = args.write_manifest or ROOT / "latest.json"
        manifest = json.loads(path.read_text(encoding="utf-8"))
        if "signature" in manifest:
            raise ValueError("apply release notes to the unsigned payload before signing")
        expected = notes_for(releases, manifest["version"])
        if args.write_manifest:
            manifest["notes"] = expected
            path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        elif manifest.get("notes") != expected:
            raise ValueError(f"{path.name}: notes for {manifest['version']} are out of sync")
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Release notes verified for {version} and manifest {manifest['version']}")


if __name__ == "__main__":
    main()
