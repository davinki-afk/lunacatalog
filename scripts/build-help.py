#!/usr/bin/env python3
"""Rebuild the bundled Windows HTML Help files with Free Pascal's chmcmd."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="chmcmd",
                        help="Path to the chmcmd executable")
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error("chmcmd was not found")

    help_dir = Path(__file__).resolve().parents[1] / "help"
    with tempfile.TemporaryDirectory() as temporary:
        locales = {"ru": "windows-1251", "en": "windows-1252",
                   "uk": "windows-1251", "be": "windows-1251", "kk": "windows-1251"}
        for language, encoding in locales.items():
            project = Path(temporary) / language
            shutil.copytree(help_dir / language, project)
            # HTML Help uses the project's Windows code page in its topic metadata.
            for path in project.iterdir():
                if path.suffix in (".html", ".hhc"):
                    text = path.read_text(encoding="utf-8")
                    text = text.replace("charset=utf-8", "charset=" + encoding)
                    # Numeric HTML references preserve letters outside the Windows code page.
                    path.write_bytes(text.encode(encoding, errors="xmlcharrefreplace"))
            subprocess.run([compiler, "LunaCatalog.hhp"], cwd=project, check=True)
            filename = "LunaCatalog-" + language + ".chm"
            shutil.copyfile(project.parent / filename, help_dir / filename)


if __name__ == "__main__":
    main()
