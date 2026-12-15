#!/usr/bin/env python3
"""Stamp the current MESHDECK_VERSION into the deployed web-flasher manifests
so the ESP Web Tools install dialog always shows the real version and never
goes stale.

Usage: stamp_manifests.py <site_dir> <platformio_local_ini>
"""
import json
import re
import sys


def main() -> int:
    site, ini = sys.argv[1], sys.argv[2]
    text = open(ini, encoding="utf-8").read()
    m = re.search(r"MESHDECK_VERSION='\"([^\"]+)\"'", text)
    if not m:
        print("stamp_manifests: MESHDECK_VERSION not found; leaving manifests as-is")
        return 0
    ver = m.group(1)
    for name, suffix in (("manifest.json", ""), ("manifest-beta.json", "-beta")):
        path = f"{site}/{name}"
        try:
            data = json.load(open(path, encoding="utf-8"))
        except FileNotFoundError:
            continue
        data["version"] = ver + suffix
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
            f.write("\n")
        print(f"stamp_manifests: {path} -> {ver}{suffix}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
