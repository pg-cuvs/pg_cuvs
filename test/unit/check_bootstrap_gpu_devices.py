#!/usr/bin/env python3
"""The daemon unit written by infra/brev/bootstrap.sh uses every visible GPU by default.

The unit used to pass `--gpu-devices 0`, so a multi-GPU host put every shard of a
sharded index on GPU 0. bootstrap.sh now takes GPU_DEVICES (empty = every visible
GPU, the daemon's default) and passes it through /etc/default/pg-cuvs-server as
GPU_DEVICES_ARGS, which the unit expands unbraced so that an empty value adds no
argument.

Checks:
  1. the `# >>> gpu-devices` block, run by bash, accepts '', '0' and '0,1,7' with the
     expected GPU_DEVICES_ARGS, and refuses malformed lists ('0-7' would otherwise
     reach the daemon, whose atoi() reads it as 0);
  2. the unit's ExecStart has no literal --gpu-devices and expands $GPU_DEVICES_ARGS
     unbraced (\\${...} would pass one empty argument);
  3. the unit defaults GPU_DEVICES_ARGS to empty and the environment file receives it.
"""
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
BOOTSTRAP = ROOT / "infra" / "brev" / "bootstrap.sh"

failures = []


def check(cond, msg):
    if not cond:
        failures.append(msg)
        print(f"FAIL {msg}")


def block(text):
    m = re.search(r"^# >>> gpu-devices.*?\n(.*?)^# <<< gpu-devices", text, re.S | re.M)
    check(m is not None, "bootstrap.sh has a '# >>> gpu-devices' ... '# <<< gpu-devices' block")
    return m.group(1) if m else ""


def run_block(code, value):
    env = {"PATH": "/usr/bin:/bin"}
    if value is not None:
        env["GPU_DEVICES"] = value
    p = subprocess.run(["bash", "-c", code + '\nprintf "%s" "$GPU_DEVICES_ARGS"'],
                       env=env, capture_output=True, text=True)
    return p.returncode, p.stdout, p.stderr


def main():
    text = BOOTSTRAP.read_text()
    code = block(text)

    accepted = {None: "", "": "", "0": "--gpu-devices 0", "0,1,7": "--gpu-devices 0,1,7",
                "12": "--gpu-devices 12"}
    for value, want in accepted.items():
        rc, out, err = run_block(code, value)
        check(rc == 0 and out == want,
              f"GPU_DEVICES={value!r} accepted with GPU_DEVICES_ARGS={want!r} (rc={rc}, got {out!r}, {err.strip()!r})")

    for value in ["0-7", "abc", ",0", "0,", "0,,1", " 0", "0 1", "-1", "0;reboot"]:
        rc, out, err = run_block(code, value)
        check(rc == 1 and "FATAL: GPU_DEVICES" in err,
              f"GPU_DEVICES={value!r} refused with FATAL (rc={rc}, stderr {err.strip()!r})")

    exec_lines = [l for l in text.splitlines() if l.startswith("ExecStart=")]
    check(len(exec_lines) == 1, f"one ExecStart line in the unit (found {len(exec_lines)})")
    for line in exec_lines:
        check("--gpu-devices" not in line, f"ExecStart has no literal --gpu-devices: {line}")
        check(re.search(r"\\\$GPU_DEVICES_ARGS(\s|$)", line) is not None,
              f"ExecStart expands $GPU_DEVICES_ARGS unbraced: {line}")
        check("${GPU_DEVICES_ARGS}" not in line, "ExecStart does not brace GPU_DEVICES_ARGS")

    check(re.search(r"^Environment=GPU_DEVICES_ARGS=$", text, re.M) is not None,
          "the unit defaults GPU_DEVICES_ARGS to empty")
    check(re.search(r"GPU_DEVICES_ARGS=%s.*\n.*\"\$GPU_DEVICES_ARGS\"", text) is not None,
          "/etc/default/pg-cuvs-server receives GPU_DEVICES_ARGS")

    if failures:
        print(f"check_bootstrap_gpu_devices: {len(failures)} failure(s)")
        return 1
    print("PASS bootstrap unit: every visible GPU by default, GPU_DEVICES validated and passed unbraced")
    return 0


if __name__ == "__main__":
    sys.exit(main())
