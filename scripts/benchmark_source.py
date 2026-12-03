"""Git metadata for the source tree that produced the benchmark binaries."""

from pathlib import Path
import subprocess


def git(directory, *arguments):
    try:
        return subprocess.check_output(["git", *arguments], cwd=directory, text=True,
                                       stderr=subprocess.DEVNULL).strip()
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None


def source_revision(source):
    top = git(source, "rev-parse", "--show-toplevel")
    if top and Path(top).resolve() == source.resolve():
        return git(source, "rev-parse", "HEAD")
    return None
