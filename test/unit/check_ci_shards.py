#!/usr/bin/env python3
"""Verify that .github/workflows/ci.yml manual-checks shards cover every check in
test/unit/run_manual_checks.py exactly once (no omissions, no duplicates) and that
every check requiring PostgreSQL 16 binaries or server headers (discovered
recursively across imported/referenced test helpers) lands on a shard with
`need_pg16: true`.

Stdlib only (no PyYAML required). Pass --self-test to run mutation checks and
positive-control checks proving omitted, duplicated, unknown, or PG16-missing
shard configs fail closed.
"""
import ast
from collections import Counter
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
KNOWN_PG16_POSITIVE_CONTROLS = {
    "test_connectivity_pg_interrupt_mutations",
    "test_connectivity_pg_workspace_mutations",
    "test_hnsw_ace_quality_mutations",
}


def load_expected_checks(rmc_path: Path) -> dict[str, Path]:
    ns = {"__file__": str(rmc_path.resolve())}
    exec(compile(rmc_path.read_text(encoding="utf-8"), str(rmc_path), "exec"), ns)
    expected = {Path(f).stem: ROOT / "test" / "unit" / f for f in ns["UNIT_CHECKS"]}
    expected.update({k: ROOT / v for k, v in ns["SDK_CHECKS"].items()})
    return expected


def _collect_test_scripts(path: Path, seen: set[Path] | None = None) -> set[Path]:
    if seen is None:
        seen = set()
    if path in seen or not path.is_file():
        return seen
    seen.add(path)
    txt = path.read_text(encoding="utf-8", errors="replace")
    if path.suffix == ".py":
        try:
            tree = ast.parse(txt)
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    for alias in node.names:
                        cand = path.parent / (alias.name.replace(".", "/") + ".py")
                        if cand.is_file():
                            _collect_test_scripts(cand, seen)
                elif isinstance(node, ast.ImportFrom) and node.module:
                    cand = path.parent / (node.module.replace(".", "/") + ".py")
                    if cand.is_file():
                        _collect_test_scripts(cand, seen)
        except SyntaxError:
            pass
    for m in re.findall(r"['\"]((?:test/unit/|test/native/|test/)?[a-zA-Z0-9_./-]+\.(?:py|sh))['\"]", txt):
        for base in (ROOT, path.parent, ROOT / "test" / "unit"):
            cand = (base / m).resolve()
            if cand.is_file() and str(cand).startswith(str(ROOT / "test")):
                _collect_test_scripts(cand, seen)
                break
    return seen


def detect_pg16_checks(expected: dict[str, Path]) -> set[str]:
    pg16 = set()
    for name, path in expected.items():
        files = _collect_test_scripts(path)
        combined = "\n".join(f.read_text(encoding="utf-8", errors="replace") for f in files)
        if re.search(
            r"\b(initdb|pg_ctl|postgres|psql|pg_config)\b|/usr/lib/postgresql|/usr/include/postgresql|includedir-server",
            combined,
        ):
            pg16.add(name)
    return pg16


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
                cur = {"shard": "", "need_pg16": False, "checks": []}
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
    elif key == "need_pg16":
        cur["need_pg16"] = (val.lower() == "true")
    elif key == "checks":
        cur["checks"] = val.split()


def verify_shards(ci_text: str, expected_names: set[str], pg16_checks: set[str]) -> list[str]:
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
            if chk in pg16_checks and not sh["need_pg16"]:
                errors.append(f"check '{chk}' requires PG16 binaries/headers but shard '{name}' has need_pg16=false")

    dup_shards = [s for s, c in shard_names.items() if c > 1]
    if dup_shards:
        errors.append(f"duplicate shard names: {sorted(dup_shards)}")

    seen = set(counts.keys())
    missing = sorted(expected_names - seen)
    unknown = sorted(seen - expected_names)
    dups = sorted(c for c, n in counts.items() if n > 1)
    if missing:
        errors.append(f"missing checks ({len(missing)}): {missing}")
    if unknown:
        errors.append(f"unknown checks ({len(unknown)}): {unknown}")
    if dups:
        errors.append(f"duplicate checks across shards ({len(dups)}): {dups}")
    return errors


def self_test(ci_text: str, expected_names: set[str], pg16_checks: set[str]) -> None:
    # Positive controls: recursive dependency scanner must catch all 3 known PG16 checks
    missing_pc = KNOWN_PG16_POSITIVE_CONTROLS - pg16_checks
    assert not missing_pc, f"PG16 dependency scanner missed positive controls: {sorted(missing_pc)}"

    # 1. Omitted check must fail
    m1 = ci_text.replace(" check_i3b_docs", "", 1)
    assert m1 != ci_text
    errs = verify_shards(m1, expected_names, pg16_checks)
    assert any("missing checks" in e for e in errs), f"omission not caught: {errs}"

    # 2. Duplicated check across shards must fail
    m2 = ci_text.replace("checks: test_lw_mutations", "checks: test_lw_mutations test_ar8_mutations", 1)
    assert m2 != ci_text
    errs = verify_shards(m2, expected_names, pg16_checks)
    assert any("duplicate checks" in e for e in errs), f"duplicate not caught: {errs}"

    # 3. Unknown check must fail
    m3 = ci_text.replace("checks: test_lw_mutations", "checks: test_lw_mutations nonexistent_check", 1)
    assert m3 != ci_text
    errs = verify_shards(m3, expected_names, pg16_checks)
    assert any("unknown checks" in e for e in errs), f"unknown not caught: {errs}"

    # 4. Missing PG16 flag on shard containing PG16 checks must fail for all 3 positive controls
    m4 = ci_text.replace("\n            need_pg16: true", "\n            need_pg16: false", 1)
    assert m4 != ci_text
    errs = verify_shards(m4, expected_names, pg16_checks)
    for pc in sorted(KNOWN_PG16_POSITIVE_CONTROLS):
        assert any(pc in e and "requires PG16" in e for e in errs), f"PG16 dep not caught for {pc}: {errs}"


def main() -> int:
    ci_path = ROOT / ".github" / "workflows" / "ci.yml"
    rmc_path = ROOT / "test" / "unit" / "run_manual_checks.py"
    ci_text = ci_path.read_text(encoding="utf-8")
    expected = load_expected_checks(rmc_path)
    expected_names = set(expected.keys())
    pg16_checks = detect_pg16_checks(expected)
    errors = verify_shards(ci_text, expected_names, pg16_checks)
    if errors:
        for e in errors:
            print(f"FAIL check_ci_shards: {e}", file=sys.stderr)
        return 1
    if "--self-test" in sys.argv[1:]:
        self_test(ci_text, expected_names, pg16_checks)
        print(
            f"PASS check_ci_shards: {len(expected_names)}/{len(expected_names)} checks partitioned across "
            f"{len(parse_manual_shards(ci_text))} shards (PG16 deps={len(pg16_checks)}: {sorted(pg16_checks)}) "
            f"+ 4/4 mutations & 3/3 positive controls detected"
        )
    else:
        print(
            f"PASS check_ci_shards: {len(expected_names)}/{len(expected_names)} checks partitioned across "
            f"{len(parse_manual_shards(ci_text))} shards (PG16 deps={len(pg16_checks)})"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
