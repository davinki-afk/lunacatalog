#!/usr/bin/env python3
"""Stage the XP runtime and create both LunaCatalog release ZIP files."""

import argparse
from pathlib import Path
import re
import shutil
import tempfile
from zipfile import ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "bin"
RUNTIME = ROOT / "third_party/curl/xp-runtime-8.20.0.zip"
HELP_FILES = tuple(f"LunaCatalog-{locale}.chm" for locale in ("ru", "en", "uk", "be", "kk"))
CLIENT_FILES = ("LunaCatalog.exe", "cacert.pem", *HELP_FILES)
README_FILES = ("README.md", "README.ru.md")
INSTALLER_FILES = (
    "LunaCat.ico",
    "installer/LunaCatalog.iss",
    "installer/mini_lunacatalog.bmp",
    "installer/wizard_lunacatalog.bmp",
)


def release_version():
    header = (ROOT / "res/version.h").read_text(encoding="utf-8")
    match = re.search(r'^#define LUNACATALOG_VERSION_ASCII "([0-9]+(?:\.[0-9]+){0,3})"$', header, re.M)
    if not match:
        raise ValueError("Invalid version in res/version.h")
    version = match.group(1)
    if f'#define AppVersion "{version}"' not in (ROOT / "installer/LunaCatalog.iss").read_text():
        raise ValueError("Installer version does not match res/version.h")
    return version


def make_zip(output, entries):
    with ZipFile(output, "w", compression=ZIP_DEFLATED, compresslevel=9) as archive:
        for path, name in entries:
            archive.write(path, name)
    with ZipFile(output) as archive:
        bad_file = archive.testzip()
        if bad_file:
            raise ValueError(f"{output.name}: invalid ZIP entry {bad_file}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", help="Release tag to validate against res/version.h")
    args = parser.parse_args()
    version = release_version()
    if args.tag and args.tag != f"v{version}":
        parser.error(f"Tag {args.tag} does not match v{version}")

    BIN.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=BIN) as temporary:
        temporary = Path(temporary)
        payload = temporary / "installer-files"
        payload.mkdir()

        with ZipFile(RUNTIME) as archive:
            if archive.testzip():
                raise ValueError("The bundled XP runtime archive is corrupt")
            archive.extractall(payload)

        for name in CLIENT_FILES:
            shutil.copy2(BIN / name, payload / name)
        for name in README_FILES:
            shutil.copy2(ROOT / name, payload / name)

        payload_files = sorted(path for path in payload.rglob("*") if path.is_file())
        portable = [
            (path, path.relative_to(payload).as_posix()) for path in payload_files
        ]
        kit = [
            (ROOT / name, name) for name in (*README_FILES, *INSTALLER_FILES)
        ] + [
            (path, f"bin/installer-files/{name}") for path, name in portable
        ]

        portable_name = "LunaCatalog-Windows-x86.zip"
        kit_name = "LunaCatalog-XP-x86-installer-kit.zip"
        make_zip(temporary / portable_name, portable)
        make_zip(temporary / kit_name, kit)

        shutil.copytree(payload, BIN / "installer-files", dirs_exist_ok=True)
        shutil.copy2(payload / "libcurl.dll", BIN / "libcurl.dll")
        for name in (portable_name, kit_name):
            (temporary / name).replace(BIN / name)
            print(BIN / name)


if __name__ == "__main__":
    main()
