"""Keep both page-format branches safe to integrate in either order."""

from pathlib import Path
import re
import sys


OWNERS = (("g_page_recovery_owners", "page_recovery"),
          ("g_page_bf_owners", "page-bf"),
          ("g_shutdown_commands", "commands"))
EARLY_SAVE = "save_shutdown_indexes_locked(true);"
FINAL_SAVE = "save_shutdown_indexes_locked(false);"


def function(source, name):
    found = re.search(rf"^{name}\([^)]*\)\n\{{(.*?)^\}}", source, re.M | re.S)
    if not found:
        raise ValueError(f"{name} definition is missing")
    return found[1]


def check(source):
    shutdown = function(source, "graceful_shutdown")
    if EARLY_SAVE not in shutdown or FINAL_SAVE not in shutdown:
        raise ValueError("shutdown is missing the dirty or final save")
    for owner, label in OWNERS:
        call = f'drain_shutdown_gpu_owners_locked(&{owner}, "{label}", deadline);'
        if shutdown.count(call) != 1:
            raise ValueError(f"expected exactly one shutdown drain for {label}")
        if not shutdown.index(EARLY_SAVE) < shutdown.index(call) < shutdown.index(FINAL_SAVE):
            raise ValueError(f"{label} drain is not between the dirty and final saves")
    drain = function(source, "drain_shutdown_gpu_owners_locked")
    if not 0 <= drain.find(EARLY_SAVE) < drain.find("shutdown_wait(deadline, label, active);"):
        raise ValueError("a timed-out drain must save dirty indexes before it fails stop")
    if re.search(r"dirty_only\s*&&\s*e->inflight", function(source, "save_shutdown_indexes_locked")):
        raise ValueError("the dirty save must not skip an entry with unlocked readers")


MUTATIONS = (
    *((label, [(f'drain_shutdown_gpu_owners_locked(&{owner}, "{label}", deadline);', "")])
      for owner, label in OWNERS),
    ("final save", [(FINAL_SAVE, "")]),
    ("between", [("    save_shutdown_indexes_locked(false);\n    pthread_mutex_unlock", "    pthread_mutex_unlock"),
                 ("        save_shutdown_indexes_locked(true);\n        pthread_mutex_unlock",
                  "        save_shutdown_indexes_locked(true);\n        save_shutdown_indexes_locked(false);\n"
                  "        pthread_mutex_unlock")]),
    ("fails stop", [("            save_shutdown_indexes_locked(true);\n            shutdown_wait",
                     "            shutdown_wait")]),
    ("unlocked readers", [("        if (rc == 0)\n        {\n            if (e->compact_save_pending)",
                           "        if (dirty_only && e->inflight > 0)\n            continue;\n"
                           "        if (rc == 0)\n        {\n            if (e->compact_save_pending)")]),
)

source = Path(sys.argv[1]).read_text()
try:
    check(source)
except ValueError as error:
    raise SystemExit(str(error))
for expected, edits in MUTATIONS:
    mutated = source
    for old, new in edits:
        if mutated.count(old) != 1:
            raise SystemExit(f"mutation anchor for {expected!r} is not unique")
        mutated = mutated.replace(old, new)
    try:
        check(mutated)
    except ValueError as error:
        if expected not in str(error):
            raise SystemExit(f"mutation {expected!r} failed for another reason: {error}")
    else:
        raise SystemExit(f"mutation {expected!r} went undetected")
print(f"shutdown saves dirty indexes around all three GPU drains; {len(MUTATIONS)} mutations rejected")
