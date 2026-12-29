#!/usr/bin/env python3
"""Build the bilingual site with the tutorial trees from the published Git tags."""

import argparse
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

from check_version import xmake_version


ROOT = Path(__file__).resolve().parents[1]
# The 1.1.0, 1.1.1 and 1.1.2 tutorial trees are identical.
ARCHIVES = ("1.3.11", "1.3.2", "1.3.1", "1.3.0", "1.2.3", "1.2.2", "1.2.1", "1.2.0", "1.1.2", "1.0.0", "0.6.1")
CURRENT = xmake_version()
REPO = "https://github.com/TabNahida/PACE"


def snapshot(directory, version):
    tag = "v" + version
    data = subprocess.check_output(["git", "archive", tag, "docs/tutorial"], cwd=ROOT)
    directory.mkdir(parents=True)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        for entry in archive:
            if not entry.isfile() or not entry.name.endswith(".md"):
                continue
            name = Path(entry.name).name.replace(".zh-CN.md", ".zh.md")
            text = archive.extractfile(entry).read().decode().replace(".zh-CN.md", ".zh.md")
            # Outside the chapter tree, always point to that release's reference and source.
            for prefix, relative in (("../../", ""), ("../", "docs/")):
                text = text.replace("](" + prefix, f"]({REPO}/blob/{tag}/{relative}")
            if name.endswith(".zh.md"):
                # The 0.6 translations link to longer examples in the English chapter.
                original = name.replace(".zh.md", ".md")
                text = text.replace(f"]({original}#", f"]({REPO}/blob/{tag}/docs/tutorial/{original}#")
            (directory / name).write_text(text, encoding="utf-8")


def prepare(root):
    shutil.copytree(ROOT / "docs", root / "docs",
                    ignore=shutil.ignore_patterns("plan", "plans", "plan*.md", "*-plan.md", "*_plan.md"))
    shutil.copy(ROOT / "mkdocs.yml", root)
    (root / "scripts").mkdir()
    shutil.copy(ROOT / "scripts/mkdocs_hooks.py", root / "scripts")
    tutorial = root / "docs/tutorial"
    sections = {CURRENT: tutorial}
    for version in ARCHIVES:
        sections[version] = tutorial / "archive" / version
        snapshot(sections[version], version)
    for version, folder in sections.items():
        for chapter in folder.glob("*.md"):
            zh = chapter.name.endswith(".zh.md")
            index = "README.zh.md" if zh else "README.md"
            links = []
            for label, target in sections.items():
                if label == version:
                    links.append(f"**{label}**")
                    continue
                match = target / chapter.name
                if not match.is_file():
                    match = target / index
                links.append(f"[{label}]({Path(os.path.relpath(match, folder)).as_posix()})")
            banner = ("教程版本" if zh else "Tutorial version") + "　" + " · ".join(links)
            if version != CURRENT:
                banner += (f"\n\n> 历史教程。请使用 v{version} 的源码和依赖，包版本固定为 `pace {version}`。"
                           if zh else f"\n\n> Archived tutorial. Use the v{version} sources and pin `pace {version}`.")
            text = chapter.read_text(encoding="utf-8")
            text, count = re.subn(r"^# .+$", lambda m: m[0] + "\n\n" + banner, text, count=1, flags=re.M)
            if not count:
                raise ValueError(f"Chapter without a title: {chapter}")
            if version != CURRENT:
                text = "---\nsearch:\n  exclude: true\nhide:\n  - navigation\n---\n" + text
            chapter.write_text(text, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--site-dir", type=Path, default=Path("site"))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        prepare(Path(tmp))
        subprocess.run([sys.executable, "-m", "mkdocs", "build", "--strict", "--site-dir",
                        str(args.site_dir.resolve())], cwd=tmp, check=True)
