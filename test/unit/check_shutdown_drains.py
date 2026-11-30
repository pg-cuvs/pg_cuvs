"""Keep both page-format branches safe to integrate in either order."""

from pathlib import Path
import re
import sys


OWNERS = (("g_page_recovery_owners", "page_recovery"),
          ("g_page_bf_owners", "page-bf"),
          ("g_shutdown_commands", "commands"))


def check(body):
    for owner, label in OWNERS:
        call = f'drain_shutdown_gpu_owners_locked(&{owner}, "{label}", deadline);'
        if body.count(call) != 1:
            raise ValueError(f"expected exactly one shutdown drain for {label}")
        if body.index(call) < body.index("save_shutdown_indexes_locked(true);"):
            raise ValueError(f"{label} drains before dirty legacy indexes are saved")


source = Path(sys.argv[1]).read_text()
shutdown = re.search(r"^graceful_shutdown\(void\)\n\{(.*?)^\}", source, re.M | re.S)
if not shutdown:
    raise SystemExit("graceful_shutdown definition is missing")
body = shutdown[1]
check(body)
# Removing any one drain must fail the guard, even if the others still exist.
for owner, label in OWNERS:
    mutated = body.replace(f'drain_shutdown_gpu_owners_locked(&{owner}, "{label}", deadline);', "")
    try:
        check(mutated)
    except ValueError as error:
        if label not in str(error):
            raise
    else:
        raise SystemExit(f"missing {label} drain went undetected")
print("shutdown saves dirty indexes before all three GPU drains; three removal mutations rejected")
