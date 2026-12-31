#!/usr/bin/env python3
"""Summarize pi-c parity ledger (parity/matrix.tsv) and verify file format."""
import csv
from collections import Counter, defaultdict
from pathlib import Path
import sys


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    tsv = root / "parity" / "matrix.tsv"
    if not tsv.exists():
        print("error: parity/matrix.tsv not found", file=sys.stderr)
        return 1

    rows = []
    with tsv.open(encoding="utf-8") as f:
        reader = csv.DictReader(f, delimiter="\t")
        for r in reader:
            if not r.get("area"):
                continue
            rows.append(r)

    totals = Counter(r["status"] for r in rows)
    by_area = defaultdict(Counter)
    for r in rows:
        by_area[r["area"]][r["status"]] += 1

    valid = {"done", "partial", "missing"}
    bad = [r for r in rows if r["status"] not in valid]
    if bad:
        print(f"error: invalid status in {len(bad)} row(s): {bad[0]}", file=sys.stderr)
        return 1

    n = len(rows)
    pct = (totals["done"] / n * 100.0) if n else 0.0
    print(f"pi-c parity ledger: {totals['done']}/{n} done ({pct:.1f}%), {totals['partial']} partial, {totals['missing']} missing\n")
    print(f"{'area':<14} {'done':>5} {'part':>5} {'miss':>5}")
    print("-" * 32)
    for area in sorted(by_area):
        c = by_area[area]
        print(f"{area:<14} {c['done']:>5} {c['partial']:>5} {c['missing']:>5}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
