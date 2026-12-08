# Sharded Legacy Index Generation Lifecycle (WBS 1.3.19)

## 1. On-Disk Layout & Immutable Publication Contract

When a sharded legacy CAGRA index (`shard_count >= 2`) is first created, its files live at the fixed-name paths under `<index_dir>`:
- `<db>_<idx>.shards`
- `<db>_<idx>.tids`
- `<db>_<idx>.shard<S>.cagra`
- `<db>_<idx>.relfilenode` (plus optional `.delta`, `.tombstone`, `.vectors`)

When a subsequent `REINDEX` runs on the same `index_oid` (assigning a new physical `relfilenode = R`), `build_sharded` preserves the prior fixed-name generation untouched and reserves an immutable generation directory:
- Parent: `<index_dir>/<db>_<idx>.generations`
- Child: `<index_dir>/<db>_<idx>.generations/g<R>`

### Strict Durability & Publication Barrier (Crash-Cut Ordering)
1. `mkdir(parent)` -> `fsync(root)` -> `mkdir(g<R>)` -> `fsync(parent)`
2. Write & `fsync` each `<db>_<idx>.shard<S>.cagra.tmp`, `<db>_<idx>.tids.tmp`, `<db>_<idx>.shards.tmp` inside `g<R>`.
3. Rename each shard `.tmp` -> final, then `.tids.tmp` -> `.tids`.
4. Write & `fsync` `<db>_<idx>.relfilenode` (`O_CREAT|O_EXCL`), then write & `fsync` `<db>_<idx>.g<R>.manifest` (76-byte `CuvsGenManifest` with `g = R`, `kind = CUVS_KIND_SHARD`, `shard_count`, `n_vecs`, `tids_crc`, `cagra_ident = crc32(.shards.tmp)`), then `fsync(g<R>)`.
5. Rename `<db>_<idx>.shards.tmp` -> `<db>_<idx>.shards` (publication point), then final `fsync(g<R>)`.
6. If any step fails — including the final `fsync(g<R>)` — the daemon unlinks the new generation's artifacts inside `g<R>`, leaves the prior generation untouched, and returns `CUVS_STATUS_PERSIST_FAILED`.

PostgreSQL's transaction state (`COMMIT` vs `ROLLBACK` / deferred constraint error / `SAVEPOINT` rollback / crash before `COMMIT`) determines which `relfilenode` is visible in `pg_class`. Neither the planner nor the daemon relies on a mutable "current" pointer.

## 2. Garbage Collection (GC) Lifetime Contract

A generation `g<R>` must remain intact on disk while ANY of the following can still reference `R`:
1. The currently committed catalog `pg_relation_filenode(index_oid) == R`.
2. An uncommitted transaction, subtransaction (`SAVEPOINT`), or prepared transaction (`pg_prepared_xacts`) that created or can roll back to `R`.
3. A resident daemon `IndexEntry` currently serving `R` (or with `inflight > 0` or `pinned != 0`).

### Safe GC Boundaries
- **Committed `DROP INDEX`**: PostgreSQL only issues `CUVS_OP_DROP_INDEX` after transaction commit. `handle_drop` refuses if `e->inflight > 0` (covering both unsharded `e->handle` and sharded `e->shards`), releases the resident entry, unlinks fixed-name files, and recursively removes `<index_dir>/<db>_<idx>.generations` followed by `fsync(root)`.
- **No automatic pruning during `REINDEX` / `COMMIT`**: `build_sharded` does NOT prune prior `g<old>` generations during `REINDEX` because concurrent snapshots, subtransactions, or prepared transactions may still reference or roll back to the prior `relfilenode`.
- **Conservative deferred generation prune (`cuvs_gc_shard_generations_at`)**:
  - Refuses (`rc = -1`, `0` pruned) if `keep_rfn == 0`, or if any active/prepared transaction boundary is not cleared by the caller, or if a resident `IndexEntry` for `(db, idx)` has `inflight > 0` or `pinned != 0`.
  - Preserves `g<keep_rfn>` AND `g<resident_rfn>` (when a resident sharded entry exists).
  - Removes only confirmed obsolete `g<other>` subdirectories (and quarantined incomplete directories from failed/crashed builds whose `rfn != keep_rfn`) followed by `fsync(parent)`.
- **Out of scope for relfilenode-only keying**: Same-relfilenode reuse across OID wraparound, empty builds, and unlogged restart require a separate incarnation/transaction token and remain outside automatic GC.

## 3. Mixed-Version Compatibility Contract

| Scenario | Required Behavior | Enforcement Point |
|---|---|---|
| **Old fixed-name on-disk -> New daemon + New extension** | Seamless read of fixed-name shards; first `REINDEX` creates `*.generations/g<new_rfn>` while keeping fixed-name intact for rollback; subsequent `REINDEX` creates `g<rfn3>`. | `build_sharded`, `shard_request_directory`, `shard_build_directory` |
| **Unknown future descriptor format (`fmt != 1`) or non-zero reserved/pad bytes** | Fail closed (`CUVS_MANIFEST_E_FMT` / `CUVS_MANIFEST_E_SIZE`) in BOTH planner and daemon; NEVER fall back to older fixed-name generation. | `cuvs_manifest_decode`, `shard_build_directory`, `prepare_manual_manifest` |
| **Old backend (`index_relfilenode == 0`) -> New daemon with `*.generations/` present** | Fail closed with `CUVS_STATUS_NOT_CURRENT`; NEVER silently serve stale fixed-name generation when multi-generation directory exists. | `shard_request_directory` |
| **New backend -> Old daemon (no generation awareness)** | Old daemon ignores `*.generations/` and returns `NOT_FOUND` or `NOT_CURRENT` when identity mismatches fixed-name `.relfilenode`; planner fails closed on invalid/missing descriptor. | `entry_current_as` + `shard_build_directory` |

## 4. Power-Loss / Crash-Cut Verification Scope (CPU)

On Linux CPU shim, durability ordering is verified without hardware power cycling via:
1. **`LD_PRELOAD` syscall ordering trace**: verifies exact sequence `mkdir(parent) < fsync(root) < mkdir(gen) < fsync(parent) < fsync(shard_tmp) < fsync(tids_tmp) < fsync(shards_tmp) < rename(shards/tids) < fsync(.relfilenode) < fsync(.manifest) < fsync(gen) < rename(.shards) < fsync(gen)`.
2. **Hard crash cuts (`SIGKILL` / EIO + restart)** at 4 cut points:
   - Cut A: after `mkdir(gen)` before artifacts written
   - Cut B: after shard & `.tids` renames, before `.manifest` written
   - Cut C: after `.manifest` written, before `.shards` rename
   - Cut D: after `.shards` rename, before final `fsync(gen)` (simulating lost rename / EIO on dir sync)
   In every cut, PG rolls back to the prior `relfilenode`, daemon restart defers loading until identity arrives, and subsequent SQL answers exact `200` via `daemon_candidates` with peer unaffected.
