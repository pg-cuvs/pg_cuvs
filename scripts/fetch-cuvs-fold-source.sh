#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright (c) 2026, JAESOL SHIN
# SPDX-License-Identifier: PostgreSQL
# Place the unpatched cuVS source that the native page-format fold compiles
# against, and print its cpp/src path for CUVS_BETA3A_SDK_SOURCE. The fold reads
# three upstream headers that infra/cuvs-patches does not change, so no patched
# SDK build is needed; the conda libcuvs of the same release links the result.
# Needs git, python3 and network access on first use. Re-running reuses OUT_DIR
# when its files still match. Usage: fetch-cuvs-fold-source.sh OUT_DIR
set -euo pipefail
readonly COMMIT="60b19a0f62ba0bd716de349382828e43be6e2daa"   # v26.04.00
[[ $# -eq 1 ]] || { echo "usage: $0 OUT_DIR" >&2; exit 2; }
readonly OUT="$1"
readonly ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
readonly CHECK=(python3 -I "$ROOT/scripts/verify-cagra-fold-sdk.py" --source "$OUT/cpp/src")

if [[ -d "$OUT/cpp/src" ]] && "${CHECK[@]}" 2>/dev/null; then
  echo "$OUT/cpp/src"
  exit 0
fi
[[ ! -e "$OUT" ]] || { echo "$OUT exists but does not hold the pinned cuVS source" >&2; exit 1; }

CUVS_GIT="${PGCUVS_CUVS_GIT:-$HOME/.cache/pg_cuvs/cuvs.git}"
if ! git -C "$CUVS_GIT" cat-file -e "$COMMIT^{commit}" 2>/dev/null; then
  mkdir -p "$CUVS_GIT"
  git -C "$CUVS_GIT" init -q --bare
  # Same stalled-network limits as scripts/check-sdk-patch-path.sh.
  fetch=(git -C "$CUVS_GIT" -c http.lowSpeedLimit=1000 -c http.lowSpeedTime=30
         fetch -q --depth 1 https://github.com/rapidsai/cuvs.git "$COMMIT")
  if command -v timeout >/dev/null 2>&1; then fetch=(timeout 300 "${fetch[@]}"); fi
  "${fetch[@]}" || { echo "could not fetch cuVS $COMMIT" >&2; exit 1; }
fi

mkdir -p "$(dirname -- "$OUT")"
tmp="$(mktemp -d "$(dirname -- "$OUT")/.cuvs-fold-src.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
GIT_NO_LAZY_FETCH=1 git -C "$CUVS_GIT" archive "$COMMIT" cpp LICENSE | tar -x -C "$tmp"
python3 -I "$ROOT/scripts/verify-cagra-fold-sdk.py" --source "$tmp/cpp/src"
mv "$tmp" "$OUT"
trap - EXIT
echo "$OUT/cpp/src"
