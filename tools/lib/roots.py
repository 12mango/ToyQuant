#!/usr/bin/env python3
"""The two generated roots, resolved in one place: `TQ_DATA_DIR` and `TQ_OUT_DIR`.

`data/` is the tree's input and `out/` is its output, and they are 55 GB against 6.7 MB of source. Cut 4 of the tree's
four lifetimes moves them out of the checkout, so every reader asks this module for a root instead of writing `data/`
or `out/` as a string. Until the move they default to the paths they have always had, which is what lets the migration
be one reader at a time rather than a rename of forty files.

    from roots import data, out
    tape = data("v2", "crypto", "NES-USDT-SWAP", "okx_trades_2026-11-26_NES-USDT-SWAP.csv")
    csv = out("windows", "w50b-1230-1530", "f1_control.csv")

A relative `TQ_DATA_DIR` or `TQ_OUT_DIR` is resolved against the repository root, never against the caller's current
directory: a session started from `/tmp` and one started from the tree have to read the same files. A path a caller
builds is returned unresolved, so a missing file is named by the caller in the tool's own words (`docs/TOOLS.md`,
convention 3) rather than by this module.
"""
import os
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _roots_file_value(env):
    """The value `.roots` names when the environment does not: the file writes a shell default
    (`export TQ_DATA_DIR=${TQ_DATA_DIR:-$HOME/tq-roots/data}`), so the *default* is the path and `$HOME` needs expanding.
    Measured 2026-12-04: a reader that took the whole string literally created a directory named by the expression.
    """
    try:
        lines = (ROOT / ".roots").read_text(encoding="utf-8").splitlines()
    except OSError:
        return None
    for line in lines:
        line = line.strip()
        if line.startswith("export "):
            line = line[len("export "):]
        if not line.startswith(env + "="):
            continue
        value = line.split("=", 1)[1].strip().strip('"').strip("'")
        if value.startswith("${") and ":-" in value:
            value = value.split(":-", 1)[1].rstrip("}")
        value = value.replace("${HOME}", str(Path.home())).replace("$HOME", str(Path.home()))
        return value or None
    return None


def _root(env, default):
    value = os.environ.get(env) or _roots_file_value(env)
    if not value:
        return ROOT / default
    path = Path(value).expanduser()
    return path if path.is_absolute() else ROOT / path


def data_dir():
    """The input root: `data/` unless `TQ_DATA_DIR` names another."""
    return _root("TQ_DATA_DIR", "data")


def out_dir():
    """The output root: `out/` unless `TQ_OUT_DIR` names another."""
    return _root("TQ_OUT_DIR", "out")


def tmp_dir():
    """The scratch root: `tmp/` unless `TQ_TMP_DIR` names another -- the venue-wide archives the trade fetch stages."""
    return _root("TQ_TMP_DIR", "tmp")


def data(*parts):
    """A path under the input root."""
    return data_dir().joinpath(*parts)


def out(*parts):
    """A path under the output root."""
    return out_dir().joinpath(*parts)


def tmp(*parts):
    """A path under the scratch root."""
    return tmp_dir().joinpath(*parts)


def self_test():
    """The defaults are today's paths, an absolute override wins, and a relative one lands under the root."""
    import tempfile

    # The default is tested with **both** override channels cleared: the environment variables and the machine-local
    # `.roots` file a relocated host writes. Measured 2026-12-05: with only the variables cleared, this module's own
    # default assertion read the moved path from `.roots` and the code tier was red on every run of the gate -- a check
    # that cannot pass on a relocated host says nothing about the default it claims to test.
    saved = os.environ.get("TQ_DATA_DIR"), os.environ.get("TQ_OUT_DIR"), os.environ.get("TQ_TMP_DIR")
    for name in ("TQ_DATA_DIR", "TQ_OUT_DIR", "TQ_TMP_DIR"):
        os.environ.pop(name, None)
    global _roots_file_value
    real_roots_file_value = _roots_file_value
    _roots_file_value = lambda env: None
    try:
        assert data_dir() == ROOT / "data", data_dir()
        assert out_dir() == ROOT / "out", out_dir()
        assert tmp_dir() == ROOT / "tmp", tmp_dir()
        with tempfile.TemporaryDirectory() as scratch:
            os.environ["TQ_DATA_DIR"] = scratch
            assert data_dir() == Path(scratch), data_dir()
            assert data("v2", "crypto") == Path(scratch) / "v2" / "crypto", data("v2", "crypto")
            os.environ["TQ_TMP_DIR"] = scratch + "/tmpdir"
            assert tmp("archive.zip") == Path(scratch) / "tmpdir" / "archive.zip", tmp("archive.zip")
        os.environ["TQ_OUT_DIR"] = "elsewhere/out"
        assert out_dir() == ROOT / "elsewhere" / "out", out_dir()
        assert out("windows") == ROOT / "elsewhere" / "out" / "windows", out("windows")
    finally:
        _roots_file_value = real_roots_file_value
        for env, value in zip(("TQ_DATA_DIR", "TQ_OUT_DIR", "TQ_TMP_DIR"), saved):
            if value is None:
                os.environ.pop(env, None)
            else:
                os.environ[env] = value
    # The `.roots` file is still the fallback a reader gets on this host: it must resolve, whatever it names.
    from_file = _root("TQ_DATA_DIR", "data")
    print(f"roots self-test OK: root={ROOT} data={data_dir()} out={out_dir()} tmp={tmp_dir()} "
          f"file-fallback={from_file}")


if __name__ == "__main__":
    self_test()
