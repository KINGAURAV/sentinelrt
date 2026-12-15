"""CLI: python -m sentinelc manifest.yaml [-o build/]"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

from .compiler import ManifestError, emit_aps, emit_conf, load_manifest, plan, summary


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="sentinelc", description=__doc__)
    ap.add_argument("manifest")
    ap.add_argument("-o", "--out", default="build", help="output directory")
    ap.add_argument("--strict", action="store_true", help="treat warnings as errors")
    a = ap.parse_args(argv)

    try:
        p = plan(load_manifest(a.manifest), Path(a.manifest).resolve().parent)
    except (ManifestError, OSError) as e:
        print(f"sentinelc: error: {e}", file=sys.stderr)
        return 1

    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    (out / "sentinel.conf").write_text(emit_conf(p))
    if p.backend == "aps":
        (out / "aps_setup.sh").write_text(emit_aps(p))
    print(summary(p))
    print(f"wrote {out / 'sentinel.conf'}")
    return 1 if (a.strict and p.warnings) else 0


if __name__ == "__main__":
    sys.exit(main())
