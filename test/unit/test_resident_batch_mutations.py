"""Run the resident batching unit gate on isolated negative copies."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


MUTANTS = (
    ("share-row-zero",
     "memcpy(member->out, out + i * stride, stride * sizeof(*out));",
     "memcpy(member->out, out, stride * sizeof(*out));",
     "FAIL: resident batch result lanes differ"),
    ("ignore-overlay-generation",
     "a->overlay_generation == b->overlay_generation && a->k == b->k",
     "a->k == b->k",
     "FAIL: mismatched cohort key accepted"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pg-config", required=True)
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="resident-batch-mutants-") as tmp:
        for name, before, after, reason in MUTANTS:
            work = Path(tmp) / name
            shutil.copytree(source, work, ignore=shutil.ignore_patterns(".git", "*.o", "*.bc", "*.so"))
            path = work / "src/pg_cuvs_server.c"
            text = path.read_text()
            if text.count(before) != 1:
                raise SystemExit(f"{name}: mutation anchor changed")
            path.write_text(text.replace(before, after))
            result = subprocess.run(
                ["make", f"PG_CONFIG={args.pg_config}", "test-page-fold-lifetime"],
                cwd=work, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
                timeout=180,
            )
            if result.returncode == 0 or reason not in result.stdout:
                print(result.stdout, end="")
                raise SystemExit(f"{name}: expected resident-batch assertion was not observed")
            print(f"RED {name}: {reason}")


if __name__ == "__main__":
    main()
