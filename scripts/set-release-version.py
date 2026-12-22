#!/usr/bin/env python3
"""Set the application, manifest, installer and documentation versions before a release build."""

import argparse
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag", help="Version with an optional v prefix (e.g. 1.5.2)")
    args = parser.parse_args()
    if not re.fullmatch(r"v?[0-9]+(?:\.[0-9]+){0,3}", args.tag):
        parser.error("Expected one to four numeric version components")
    version = args.tag.removeprefix("v")
    parts = version.split(".")
    if any(len(part) > 5 or int(part) > 65535 for part in parts):
        parser.error("Each version component must be between 0 and 65535")
    numbers = parts + ["0"] * (4 - len(parts))
    numeric_version = ".".join(str(int(part)) for part in numbers)
    resource_version = numeric_version.replace(".", ",")

    replacements = {
        "res/version.h": (
            (r"^#define LUNACATALOG_VERSION_NUM .+$", f"#define LUNACATALOG_VERSION_NUM {resource_version}"),
            (r'^#define LUNACATALOG_VERSION_TEXT L"[^"]+"$', f'#define LUNACATALOG_VERSION_TEXT L"{version}"'),
            (r'^#define LUNACATALOG_VERSION_ASCII "[^"]+"$', f'#define LUNACATALOG_VERSION_ASCII "{version}"'),
        ),
        "res/lunacatalog.manifest": (
            (r'(?<=name="LunaCatalog.Client" version=")[^"]+', numeric_version),
        ),
        "installer/LunaCatalog.iss": (
            (r'^#define AppVersion "[^"]+"$', f'#define AppVersion "{version}"'),
            (r"^VersionInfoVersion=.+$", f"VersionInfoVersion={numeric_version}"),
        ),
        "README.md": ((r"^# LunaCatalog [\d.]+$", f"# LunaCatalog {version}"),),
        "README.ru.md": ((r"^# LunaCatalog [\d.]+$", f"# LunaCatalog {version}"),),
        "help/en/LunaCatalog.hhp": ((r"^Title=LunaCatalog [\d.]+$", f"Title=LunaCatalog {version}"),),
        "help/ru/LunaCatalog.hhp": ((r"^Title=LunaCatalog [\d.]+$", f"Title=LunaCatalog {version}"),),
    }
    updated = {}
    for filename, rules in replacements.items():
        path = ROOT / filename
        content = path.read_text(encoding="utf-8")
        for pattern, replacement in rules:
            content, count = re.subn(pattern, replacement, content, flags=re.M)
            if count != 1:
                raise ValueError(f"Expected one version field in {filename}: {pattern}")
        updated[path] = content
    for path, content in updated.items():
        path.write_text(content, encoding="utf-8")
    print(f"Building LunaCatalog {version}")


if __name__ == "__main__":
    main()
