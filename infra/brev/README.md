# Brev pg_cuvs GPU VM — fast rebuild

**On the types we pin for benchmarks, there is no "resume".** Stop support is per
instance type (`brev search gpu --stoppable`; the `S` flag in FEATURES). Every
Shadeform-backed A100 — including `massedcompute_A100_sxm4_80G`, the type our published
numbers are pinned to — has no `S`: no `brev stop`, no persistent volume, no
snapshot/image. There, `brev delete` is the only way to stop paying, and it loses
everything. So for the benchmark track the plan is not to preserve the VM — it is to
rebuild it fast.

Development work can instead use a stoppable type. Verified on Crusoe `a100-80gb.1x`
(2026-08-14): `brev stop` takes ~1 min, `start` ~38 s, and **the whole root disk
survives** — `/opt` (conda), `/home` (sources, datasets), `/ephemeral`. Only `/tmp` is
wiped, which matters because the daemon keeps index artifacts there by default; see the
`IDX` comment in `bootstrap.sh` for what that costs and how to opt an index out. The
image runs as `ubuntu` rather than `shadeform`, which this bootstrap handles by reading
the SSH user at runtime. Note the type is A100 80GB **PCIe**, not SXM4 — fine for
development, not for benchmark numbers.

`bootstrap.sh` does that: a fresh instance → ready (built extension + daemon +
PG16 preloaded + wiki_all_1M dataset) in ~10 minutes, with every gotcha from the
2026-07-23 build session baked in so none of it has to be re-debugged.

## Restart procedure

```bash
brev start <name>            # or create a new massedcompute A100 in the console
brev refresh                 # writes ~/.brev/ssh_config so `ssh <name>` works
scp infra/brev/bootstrap.sh <name>:            # lands in the SSH user's home
ssh <name> 'bash ~/bootstrap.sh 2>&1 | tee ~/bootstrap.log'
```

Wall clock: setup ~80s, dataset ~75s, build ~2–3 min, verify ~30s.

Which instance type: benchmarking is pinned to `massedcompute_A100_sxm4_80G`
because the canonical numbers came from it; development and regression work only
needs an A100-class GPU. See the `gpu-vm-provision` skill for the rule and the
verified alternatives.

## The daemon

`bootstrap.sh` installs a `pg-cuvs-server` systemd unit, so the daemon outlives
the ssh session and the `systemctl`/`journalctl` commands used throughout the
playbooks actually work:

```bash
sudo systemctl restart pg-cuvs-server
systemctl is-active pg-cuvs-server
sudo journalctl -u pg-cuvs-server -n 50 --no-pager
```

The socket appears only after the daemon's first CUDA context — 12s on one A100,
over 3 minutes on another — so the unit carries `TimeoutStartSec=600` and sitting
in `activating` for minutes is normal, not a hang. `ExecStartPost` polls for the
socket and widens it to 0666; the daemon creates it 0660, which the `postgres` OS
user cannot open, and doing that chmod by hand is the step that gets forgotten.

Indexes live in `/tmp/cuvs_indexes`, matching what 38 of the regression SQL files
hardcode — the suite passes straight off a fresh bootstrap with no manual daemon
restart. On a type that cannot stop, that volatility costs nothing: nothing on the VM is
a source of truth. On a stoppable type it does cost something — `/tmp` is the one thing
`brev stop`/`start` wipes, so index artifacts vanish while PostgreSQL's catalog still
lists the index, and queries fall back to a seq scan without erroring. Rebuild with
REINDEX or give the index its own persistent `index_dir`; see the `IDX` comment in
`bootstrap.sh`. On a long-lived host, also watch for `systemd-tmpfiles` reaping it.

### GPUs the daemon uses

The generated unit lets the daemon use every visible GPU, which is the daemon's own
default. To restrict it, give a comma-separated list of CUDA device ids during bootstrap:

```bash
ssh <name> 'GPU_DEVICES=0,1 bash ~/bootstrap.sh'
```

The list reaches the unit as `GPU_DEVICES_ARGS=--gpu-devices 0,1` in
`/etc/default/pg-cuvs-server`; edit that line (empty for every GPU) and run
`sudo systemctl restart pg-cuvs-server` to change it later. A malformed list stops the
bootstrap. Units written by an earlier bootstrap pass `--gpu-devices 0` and keep using
GPU 0 only until the unit is rewritten.

### RMM pool and upstream quota

The GPU daemon defaults to an initial 512 MiB pool per allowed GPU, with an
upstream quota of 90% of total CUDA memory (50% before ADR-091). To override the initial reservation
and quota during bootstrap:

```bash
ssh <name> 'RMM_POOL_MB=1024 RMM_POOL_MAX_PERCENT=50 bash ~/bootstrap.sh'
```

The generated unit reads `/etc/default/pg-cuvs-server`. To compare pool disabled
and enabled on an instance assigned to this benchmark, set `RMM_POOL_MB=0` or
`RMM_POOL_MB=512` in that file and restart the daemon using `make gpu-reload`
or `sudo systemctl restart pg-cuvs-server`. A directly launched daemon receives
the same settings through `make gpu-server-start RMM_POOL_MB=512 RMM_POOL_MAX_PERCENT=50`.
Explicit `RMM_POOL_MB=0` keeps the legacy allocator. CPU shim builds default to zero.

Record the **applied** values with `SHOW cuvs.rmm_pool_mb`,
`SHOW cuvs.rmm_pool_max_percent`, and `SHOW cuvs.rmm_pool_status` in run metadata. Status is
read-only: SQL SET cannot replace a live allocator. `unavailable` means the
daemon did not return a compatible status, and must not be recorded as zero.
The JSON reports each GPU's maximum, reserved and used pool bytes. The pool grows
through an upstream quota without changing the SDK's doubling policy. Admission
adds reusable pool bytes and limits new growth by that quota. The existing
`--max-vram-mb` logical index budget remains separate, and `vram_bytes` excludes
unused pool reservation. Direct CUDA/managed allocations and context memory can
bypass RMM; also record `nvidia-smi memory.used`. Allocator creation failure stops
daemon startup rather than silently running without the pool.

## What survives a delete (and what doesn't)

| Asset | Survives delete? | Recovery |
|---|---|---|
| Source code | yes — it's on `main` | `git clone` (bootstrap step 3) |
| Build env, dataset, daemon | **no** | bootstrap rebuilds from scratch |
| Measurement CSVs | yes — committed under `bench/results/` | in the repo |

Nothing on the VM is a source of truth. If you delete it, the only cost is the
~10 min rebuild, not lost work.

## Gotchas the script encodes (so you don't re-hit them)

These cost the most time on 2026-07-23; each is now a one-liner in `bootstrap.sh`:

1. **`ld: cannot find -lstdc++`** — image has gcc=12 but g++=11, so the static
   `libstdc++.a` the extension links only existed for gcc-11. Fix: install
   `libstdc++-12-dev`.
2. **`nvcc fatal: cannot execute cc1plus`** — without `conda activate`, conda's
   nvcc can't find its own cc1plus. Fix: `make NVCC="nvcc -ccbin /usr/bin/g++"`.
3. **PG won't restart after editing `environment`** — Debian's
   `/etc/postgresql/16/main/environment` requires the value **quoted**:
   `LD_LIBRARY_PATH='...'`.
4. **`unrecognized configuration parameter "cuvs.*"`** — the custom GUCs don't
   exist until the extension is preloaded. Set `shared_preload_libraries` and
   restart FIRST, then the `cuvs.*` GUCs.
5. **`connection to /tmp/.s.PGSQL.5432 failed`** — conda's libpq defaults its
   unix socket to `/tmp`, Debian PG uses `/var/run/postgresql`. Bench needs
   `export PGHOST=/var/run/postgresql`.
6. **`ModuleNotFoundError: psycopg` / `pgvector`** — the bench backend imports
   `psycopg` (v3) and `pgvector.psycopg`, not just psycopg2. Both are installed
   into the separate `cuvs_bench` env (kept apart because cuvs-bench pulls
   python 3.12 and would break the build env).
7. **conda under a 0700 home blocks the `postgres` OS user from reading
   libcuvs** — put miniforge in `/opt` and `chmod -R o+rX`. Never add conda's
   lib dir to system ldconfig (breaks sshd via OpenSSL mismatch); symlink just
   `libstdc++.so.6`/`libgcc_s.so.1` into `/usr/local/lib` instead.

## If the provider/user differs

**The SSH user needs no edit.** The script reads it at runtime
(`BOOT_USER="${SUDO_USER:-$(id -un)}"`) and derives the home directory, repo path, and
the PostgreSQL role and database from it. That covers `shadeform` (massedcompute,
paperspace) and `ubuntu` (Crusoe, GCP) with the same file. The role/database naming is
the part that bites if you ever hardcode it again: `psql` with no `-U`/`-d` uses the OS
username for both, so a box whose role is named for a different user looks healthy while
every `psql` call dies with `FATAL: role "<user>" does not exist`.

What still needs editing is a container without systemd (e.g. RunPod, user `root`): swap
`systemctl restart postgresql@16-main` for `pg_ctlcluster 16 main restart`, and replace
the `pg-cuvs-server` unit with a supervised launch of your own — the daemon is a unit
now, so there is no nohup fallback left in the script to fall back to.
