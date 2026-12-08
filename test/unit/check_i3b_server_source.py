#!/usr/bin/env python3
"""Source scan for the I3-B daemon invariants (v6 CK-36 (a), CK-37 (a)).

CK-36 (a): every ensure_vram / evict_lru / make_slot / load_index call names
a requester; load_index callers map to LOAD_STARTUP (startup), LOAD_WARMUP
(warmup worker) and LOAD (search side + pg_cuvs_load) and nothing else.
CK-37 (a): every function that assigns an IndexEntry's handle, tids, n_vecs
or n_extended also sets file_current (or gets a fresh 0 through
registry_new_slot / reset_entry_stats); handle_extend clears it after its
memory-only change; a successful save_index publishes it. Only eviction can
skip an ordinary save. SIGTERM can select dirty entries for an early save, then runs
an unconditional save pass after draining owners.

    python3 test/unit/check_i3b_server_source.py [path/to/pg_cuvs_server.c]
"""
import os
import re
import sys

path = sys.argv[1] if len(sys.argv) > 1 else "src/pg_cuvs_server.c"
raw = open(path).read()
# Blank out comments and string literals (newlines kept, so line numbers hold).
src = re.sub(r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\])*\"",
             lambda m: re.sub(r"[^\n]", " ", m.group(0)), raw, flags=re.S)
fails = []


def fail(msg):
    fails.append(msg)
    print("FAIL " + msg)


# Function bodies: name -> text (top-level "name(\n...{ ... \n}" blocks).
funcs = {}
for m in re.finditer(r"\n(?:static\s+)?[A-Za-z_][\w \*]*?\n?([A-Za-z_]\w*)\(([^;{]*?)\)\s*\n\{", src):
    name = m.group(1)
    start = m.end()
    depth, i = 1, start
    while depth and i < len(src):
        c = src[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    funcs[name] = src[start:i]

# ---- CK-36 (a): requester argument on every call ----
def calls(fn):
    out = []
    for m in re.finditer(r"\b%s\(" % fn, src):
        line = src.count("\n", 0, m.start()) + 1
        prev = src[max(0, m.start() - 40):m.start()]
        if re.search(r"(static\s+\w+\s*\*?\s*|^)$", prev.split("\n")[-1]) and \
           re.match(r"\s*(int|size_t|static)", prev.split("\n")[-1] or "x"):
            continue
        depth, i = 1, m.end()
        while depth and i < len(src):
            depth += {"(": 1, ")": -1}.get(src[i], 0)
            i += 1
        args = src[m.end():i - 1]
        out.append((line, args, src[m.start() - 30:m.start()]))
    return out


def split_args(a):
    parts, depth, cur = [], 0, ""
    for ch in a:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += ch
    parts.append(cur.strip())
    return parts


arity = {"ensure_vram": 5, "evict_lru": 2, "make_slot": 2, "load_index": 3}
load_rq = {}
for fn, n in arity.items():
    for line, args, before in calls(fn):
        if "static" in before.split("\n")[-1] or before.rstrip().endswith("\n") and False:
            continue
        a = split_args(args)
        if a and a[0].startswith(("size_t needed", "int device_id", "uint32_t db_oid")):
            continue   # the definition or prototype itself
        if len(a) != n:
            fail(f"CK-36 (a): {fn}() at line {line} has {len(a)} args (requester missing?)")
            continue
        rq = a[2] if fn == "ensure_vram" else a[-1]
        if not (rq.startswith("CUVS_RQ_") or rq == "rq"):
            fail(f"CK-36 (a): {fn}() at line {line} passes '{rq}', not a requester")
        if fn == "load_index":
            load_rq.setdefault(rq, []).append(line)

want = {"CUVS_RQ_LOAD_STARTUP": 1, "CUVS_RQ_LOAD_WARMUP": 1, "CUVS_RQ_LOAD": 9}
for rq, n in want.items():
    got = len(load_rq.get(rq, []))
    if got != n:
        fail(f"CK-36 (a): load_index({rq}) call sites {got}, expected {n}: {load_rq.get(rq)}")
extra = set(load_rq) - set(want)
if extra:
    fail(f"CK-36 (a): unexpected load_index requesters {sorted(extra)}")
if "CUVS_RQ_LOAD_STARTUP" not in funcs.get("startup_load_ordered", ""):
    fail("CK-36 (a): startup loads are not LOAD_STARTUP")
if "CUVS_RQ_LOAD_WARMUP" not in funcs.get("warmup_worker_thread", ""):
    fail("CK-36 (a): warmup loads are not LOAD_WARMUP")
if "CUVS_RQ_LOAD_STARTUP" in funcs.get("handle_search", "") or \
   "CUVS_RQ_LOAD_WARMUP" in funcs.get("handle_search", ""):
    fail("CK-36 (a): search side uses a startup/warmup requester")
if not re.search(r"\bload_index\(db_oid,\s*index_oid,\s*CUVS_RQ_LOAD\)",
                 funcs.get("prepare_delta_cache", "")):
    fail("CK-36 (a): delta cache reload must use LOAD")
if not re.search(r"\bload_index\(db,\s*idx,\s*CUVS_RQ_LOAD\)",
                 funcs.get("load_manual_index", "")):
    fail("CK-36 (a): manual cold load fallback must use LOAD")

# Per-handler requester (review BLOCK 4): every build path names its own
# BUILD_* kind on every admission, slot and post-admission OOM retry call,
# and has at least one such call (a removed call is also a defect).
EXPECT = {
    "admit_build_cagra":   ("CUVS_RQ_BUILD_CAGRA", ("ensure_vram",)),
    "finish_build_commit": ("CUVS_RQ_BUILD_CAGRA", ("make_slot",)),          # slot
    "build_sharded":       ("CUVS_RQ_BUILD_SHARD", ("ensure_vram", "make_slot")),
    "handle_build_flat":   ("CUVS_RQ_BUILD_FLAT",  ("make_slot",)),
    "handle_build_ivfpq":  ("CUVS_RQ_BUILD_IVFPQ", ("ensure_vram", "make_slot")),
}
for fname, (want_rq, fns) in EXPECT.items():
    body = funcs.get(fname)
    if body is None:
        fail(f"CK-36 (b): build handler {fname} not found (scan out of date)")
        continue
    for fn in fns:
        found = 0
        for m in re.finditer(r"\b%s\(" % fn, body):
            depth, i = 1, m.end()
            while depth and i < len(body):
                depth += {"(": 1, ")": -1}.get(body[i], 0)
                i += 1
            args = split_args(body[m.end():i - 1])
            rq = args[2] if fn == "ensure_vram" else args[-1]
            found += 1
            if rq != want_rq:
                fail(f"CK-36 (b): {fname} calls {fn}() with {rq}, expected {want_rq}")
        if not found:
            fail(f"CK-36 (b): {fname} has no {fn}() call (expected requester {want_rq})")
if "admit_build_cagra(" not in funcs.get("handle_build", "") or \
   "admit_build_cagra(" not in funcs.get("handle_build_multi", ""):
    fail("CK-36 (b): CAGRA builds do not admit through admit_build_cagra")

# I3-A: a post-admission build OOM must never evict-and-retry. Both
# requesters still flow through admit_build_cagra above.
for name in ("handle_build", "handle_build_multi"):
    if re.search(r"\bevict_lru\(", funcs.get(name, "")):
        fail(f"CK-36 (b): {name} reintroduced post-admission eviction")

# ---- CK-37 (a): I-FC assignments ----
assign = re.compile(r"\b(e|existing)->(handle|tids|n_vecs|n_extended)\s*(\+?=)(?!=)")
for name, body in funcs.items():
    if not assign.search(body):
        continue
    fresh = "registry_new_slot()" in body or "reset_entry_stats(" in body or "memset(e, 0" in body
    if "file_current" not in body and not fresh:
        fail(f"CK-37 (a): {name} assigns graph/tids/n_vecs/n_extended but never sets file_current")

# CAGRA regions must set 1 after their reset (reset_entry_stats zeroes it).
fbc = funcs.get("finish_build_commit", "")
if len(re.findall(r"(e|existing)->file_current = (1|strcmp\(save_dir, g_index_dir\) == 0|same_dir\(save_dir, g_index_dir\));", fbc)) != 2:
    fail("CK-37 (a): finish_build_commit does not set file_current = 1 on both "
         "the REINDEX and the new-entry branch")
li = funcs.get("load_index", "")
mr, mf = li.rfind("reset_entry_stats(e);"), li.find("e->file_current = handle != NULL;")
if mf < 0 or mf < mr:
    fail("CK-37 (a): load_index does not set file_current after reset_entry_stats")

ext = funcs.get("handle_extend", "")
m1 = re.search(r"e->n_extended \+= n_new;", ext)
m2 = re.search(r"e->file_current = 0;", ext)
if not (m1 and m2 and m2.start() > m1.start()):
    fail("CK-37 (a): handle_extend does not clear file_current after the memory-only change")
save_success = re.compile(r"\bint\s+rc\s*=\s*save_index_files\(e\);"
                          r"\s*if\s*\(rc\s*==\s*0\)\s*finish_saved_index\(e\);")
if (not save_success.search(funcs.get("save_index", "")) or
        not re.search(r"\be->file_current\s*=\s*1;", funcs.get("finish_saved_index", ""))):
    fail("CK-37 (a): save_index success does not set file_current")
evict = funcs.get("evict_entry", "")
guarded_save = re.search(r"(?P<guard>\bif\s*\(\s*save_legacy\s*&&\s*!\s*e->file_current\s*\))"
                         r"\s*\{[^{}]*?\bint\s+\w+\s*=\s*save_legacy_entry\s*\(\s*&e\s*,\s*rq\s*,\s*remaining\s*,\s*false\s*\)\s*;", evict)
save_call = re.compile(r"\b(?:save_index|save_index_files|save_pending_compact|save_legacy_entry)\s*\(")
if not guarded_save:
    fail("CK-37 (a): expected one file_current save guard in evict_entry "
         "(save_legacy && !e->file_current)")
if len(save_call.findall(evict)) != 1:
    fail("CK-37 (a): evict_entry must make exactly one guarded save_index call")

save_victim = funcs.get("save_legacy_entry", "")
if len(save_call.findall(save_victim)) != 1 or "save_index_files(" not in save_victim:
    fail("CK-37 (a): the dirty eviction helper must publish the files once")
if not re.search(r"if\s*\(rc == 0\)\s*finish_saved_index\(e\);", save_victim):
    fail("CK-37 (a): the dirty eviction helper must finalize only a successful save")

# Only persistence paths can gate a save on file_current. Check the entire
# caller for reads, since an early return can bypass a later save_index call.
# Plain assignments publish the state and cannot suppress a save.
file_current_read = re.compile(r"\bfile_current\b(?!\s*=(?!=))")
# The optional HNSW binding snapshot only reads the old files. Accept the
# block only when both calls complete and control continues to the base save.
binding_snapshot = re.compile(r"\bif\s*\(\s*e->file_current\s*\)\s*\{\s*"
                              r"hnsw_file_path\([^;{}]*\);\s*"
                              r"preserve_binding\s*=\s*read_hnsw_source\([^;{}]*\);\s*"
                              r"\}(?!\s*else\b)")
early_save_guard = re.compile(
    r"\bif\s*\(\s*!e->valid\s*\|\|\s*"
    r"\(dirty_only\s*&&\s*e->file_current\s*&&\s*!e->compact_save_pending\)\s*\)\s*continue;")
# Retry an already-applied compaction only if its files still need saving.
# The normal compaction below must still stage and save every new graph.
pending_retry = re.compile(
    r"\bif\s*\(pending_applied\s*&&\s*!e->file_current\s*&&\s*"
    r"save_pending_compact\(e\)\s*!=\s*0\)")
for name, body in funcs.items():
    if name not in ("save_index_files", "graceful_shutdown") and not save_call.search(body):
        continue
    if name == "evict_entry" and guarded_save:
        start, end = guarded_save.span("guard")
        body = body[:start] + body[end:]
    if name == "save_index_files":
        body = binding_snapshot.sub("", body, count=1)
    if name == "handle_compact":
        body = pending_retry.sub("", body, count=1)
    if name == "save_shutdown_indexes_locked":
        body = early_save_guard.sub("", body, count=1)
    if file_current_read.search(body):
        fail(f"CK-37 (a): {name} reads file_current outside the eviction save guard")
if ("save_shutdown_indexes_locked(false);" not in funcs.get("graceful_shutdown", "") or
        not save_call.search(funcs.get("save_shutdown_indexes_locked", ""))):
    fail("CK-37 (a): SIGTERM must save indexes unconditionally after the drain")

# r5: the RMM adaptor raises the peak only after the upstream allocation
# succeeded (a failed allocation must not leave a peak).
wpath = os.path.join(os.path.dirname(os.path.abspath(path)), "cuvs_wrapper.cu")
if os.path.exists(wpath):
    w = open(wpath).read()
    da = w[w.find("do_allocate("):w.find("do_deallocate(")]
    ia, ic = da.find("upstream_.allocate("), da.find("cuvs_peak_meter_commit(")
    if "cuvs_peak_meter_alloc(" in da or ia < 0 or ic < 0 or ic < ia:
        fail("peak meter: do_allocate updates the peak before the upstream allocation succeeds")
else:
    fail("peak meter: cuvs_wrapper.cu not found next to the server source")

print(f"check_i3b_server_source: {'OK' if not fails else str(len(fails)) + ' failure(s)'}")
sys.exit(1 if fails else 0)
