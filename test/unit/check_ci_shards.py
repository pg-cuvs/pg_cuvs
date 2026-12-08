#!/usr/bin/env python3
"""Verify that .github/workflows/ci.yml manual-checks shards cover every check in
test/unit/run_manual_checks.py exactly once (no omissions, no duplicates, and
PG-header checks land on a shard with need_pg_headers: true).

Stdlib only (no PyYAML required). Pass --self-test to run mutation checks that
prove omitted, duplicated, unknown, or header-missing shard configs fail closed.
"""
from collections import Counter
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
PG_HEADER_CHECKS = {"test_hnsw_ace_quality_mutations"}


def load_expected_checks(rmc_path: Path) -> set[str]:
    ns = {"__file__": str(rmc_path.resolve())}
    exec(compile(rmc_path.read_text(encoding="utf-8"), str(rmc_path), "exec"), ns)
    expected = {Path(f).stem for f in ns["UNIT_CHECKS"]}
    expected.update(ns["SDK_CHECKS"].keys())
    return expected


def parse_manual_shards(ci_text: str) -> list[dict]:
    lines = ci_text.splitlines()
    in_job = False
    in_include = False
    shards = []
    cur = None
    for raw in lines:
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(raw) - len(raw.lstrip(" "))
        if indent == 2 and stripped.endswith(":"):
            in_job = (stripped[:-1].strip() == "manual-checks")
            in_include = False
            continue
        if not in_job:
            continue
        if indent == 8 and stripped == "include:":
            in_include = True
            continue
        if in_include and indent <= 8:
            in_include = False
            continue
        if in_include:
            if indent == 10 and stripped.startswith("- "):
                cur = {"shard": "", "need_pg_headers": False, "checks": []}
                shards.append(cur)
                rest = stripped[2:].strip()
                if ":" in rest:
                    k, v = rest.split(":", 1)
                    _assign(cur, k.strip(), v.strip())
            elif cur is not None and indent == 12 and ":" in stripped:
                k, v = stripped.split(":", 1)
                _assign(cur, k.strip(), v.strip())
    return shards


def _assign(cur: dict, key: str, val: str) -> None:
    if len(val) >= 2 and val[0] == val[-1] and val[0] in ("'", '"'):
        val = val[1:-1]
    if key == "shard":
        cur["shard"] = val
    elif key == "need_pg_headers":
        cur["need_pg_headers"] = (val.lower() == "true")
    elif key == "checks":
        cur["checks"] = val.split()


def verify_shards(ci_text: str, expected: set[str]) -> list[str]:
    errors = []
    shards = parse_manual_shards(ci_text)
    if not shards:
        return ["no manual-checks matrix shards found in ci.yml"]

    counts = Counter()
    shard_names = Counter()
    for sh in shards:
        name = sh["shard"]
        if not name:
            errors.append("shard entry missing name")
        shard_names[name] += 1
        if not sh["checks"]:
            errors.append(f"shard '{name}' has no checks")
        for chk in sh["checks"]:
            counts[chk] += 1
            if chk in PG_HEADER_CHECKS and not sh["need_pg_headers"]:
                errors.append(f"check '{chk}' requires PG headers but shard '{name}' has need_pg_headers=false")

    dup_shards = [s for s, c in shard_names.items() if c > 1]
    if dup_shards:
        errors.append(f"duplicate shard names: {sorted(dup_shards)}")

    seen = set(counts.keys())
    missing = sorted(expected - seen)
    unknown = sorted(seen - expected)
    dups = sorted(c for c, n in counts.items() if n > 1)
    if missing:
        errors.append(f"missing checks ({len(missing)}): {missing}")
    if unknown:
        errors.append(f"unknown checks ({len(unknown)}): {unknown}")
    if dups:
        errors.append(f"duplicate checks across shards ({len(dups)}): {dups}")
    return errors


def self_test(ci_text: str, expected: set[str]) -> None:
    # 1. Omitted check must fail
    m1 = ci_text.replace(" check_i3b_docs", "", 1)
    assert m1 != ci_text
    errs = verify_shards(m1, expected)
    assert any("missing checks" in e for e in errs), f"omission not caught: {errs}"

    # 2. Duplicated check across shards must fail
    m2 = ci_text.replace("checks: test_lw_mutations", "checks: test_lw_mutations test_ar8_mutations", 1)
    assert m2 != ci_text
    errs = verify_shards(m2, expected)
    assert any("duplicate checks" in e for e in errs), f"duplicate not caught: {errs}"

    # 3. Unknown check must fail
    m3 = ci_text.replace("checks: test_lw_mutations", "checks: test_lw_mutations nonexistent_check", 1)
    assert m3 != ci_text
    errs = verify_shards(m3, expected)
    assert any("unknown checks" in e for e in errs), f"unknown not caught: {errs}"

    # 4. Missing PG headers flag on shard containing test_hnsw_ace_quality_mutations must fail
    m4 = ci_text.replace("need_pg_headers: true", "need_pg_headers: false", 1)
    assert m4 != ci_text
    errs = verify_shards(m4, expected)
    assert any("requires PG headers" in e for e in errs), f"pg_headers not caught: {errs}"


def main() -> int:
    ci_path = ROOT / ".github" / "workflows" / "ci.yml"
    rmc_path = ROOT / "test" / "unit" / "run_manual_checks.py"
    ci_text = ci_path.read_text(encoding="utf-8")
    expected = load_expected_checks(rmc_path)
    errors = verify_shards(ci_text, expected)
    if errors:
        for e in errors:
            print(f"FAIL check_ci_shards: {e}", file=sys.stderr)
        return 1
    if "--self-test" in sys.argv[1:]:
        self_test(ci_text, expected)
        print(f"PASS check_ci_shards: {len(expected)}/{len(expected)} checks partitioned across "
              f"{len(parse_manual_shards(ci_text))} shards + 4/4 mutations detected")
    else:
        print(f"PASS check_ci_shards: {len(expected)}/{len(expected)} checks partitioned across "
              f"{len(parse_manual_shards(ci_text))} shards")
    return 0


if __name__ == "__main__":
    sys.exit(main())
