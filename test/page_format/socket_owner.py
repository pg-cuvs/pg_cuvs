"""Exercise two shutdown paths of the real CPU-shim daemon."""
import socket
import subprocess
import sys
from pathlib import Path
import tempfile
import time


def ready(daemon, path):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline and daemon.poll() is None:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            try:
                client.connect(str(path))
            except (FileNotFoundError, ConnectionRefusedError):
                time.sleep(0.05)
            else:
                return
    raise RuntimeError("daemon did not open its private socket")


def run(binary, root, replace):
    root.mkdir()
    path = root / "daemon.sock"
    index = root / "indexes"
    index.mkdir()
    with (root / "daemon.log").open("w") as log, socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as replacement:
        daemon = subprocess.Popen([binary, "--socket", path, "--index-dir", index, "--gpu-devices", "0"],
                                  stdout=log, stderr=subprocess.STDOUT)
        try:
            ready(daemon, path)
            if replace:
                path.unlink()
                replacement.bind(str(path))
                replacement.listen(1)
                owner = path.stat()
            daemon.terminate()
            if daemon.wait(timeout=20) != 0:
                raise RuntimeError("daemon shutdown failed")
            if replace:
                if not path.is_socket():
                    raise RuntimeError("shutdown removed the replacement socket")
                actual = path.stat()
                if (actual.st_dev, actual.st_ino) != (owner.st_dev, owner.st_ino):
                    raise RuntimeError("replacement socket identity changed")
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
                    probe.connect(str(path))
            elif path.exists():
                raise RuntimeError("shutdown left its own socket behind")
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.wait(timeout=5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="pgcuvs-sock.", dir="/tmp") as name:
        run(sys.argv[1], Path(name) / "ordinary", replace=False)
        run(sys.argv[1], Path(name) / "replacement", replace=True)
    print("PASS daemon removes its own socket and preserves its replacement")
