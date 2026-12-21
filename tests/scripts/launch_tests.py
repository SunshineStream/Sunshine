"""@file tests/scripts/launch_tests.py
@brief Launch CTest commands with FreeBSD's Xvfb or Flatpak's HTTP fixtures.
"""

import os
import signal
import socket
import subprocess
import sys
import time
from contextlib import contextmanager, suppress
from pathlib import Path


@contextmanager
def service_process(args, **options):
    """@brief Limit startup time and stop the service when the test exits.
    @param args Service command and arguments.
    @param options Additional subprocess options.
    @return A context manager yielding the service process.
    """
    with subprocess.Popen(args, start_new_session=True, **options) as server:
        try:
            signal.alarm(10)
            yield server
        finally:
            signal.alarm(0)
            # npm spawns a shell and Node. Stop the whole process group.
            with suppress(ProcessLookupError):
                os.killpg(server.pid, signal.SIGTERM)


def main() -> int:
    """@brief Start the requested service and wait until it is ready.
    @return The exit code of the command supplied by CTest.
    """
    service, *command = sys.argv[1:]
    if "--gtest_list_tests" in command:
        return subprocess.call(command)

    signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(128 + signum))
    signal.signal(
        signal.SIGALRM, lambda *_: sys.exit(f"Timed out starting {service}")
    )

    if service == "xvfb":
        # Xvfb reports its display when ready. Keep it alive when capture
        # enumeration closes the last X11 connection (Sunshine #6119).
        args = ["Xvfb", "-displayfd", "1", "-screen", "0", "1024x768x24"]
        args += ["-noreset", "-nolisten", "tcp"]
        with service_process(args, stdout=subprocess.PIPE) as server:
            display = server.stdout.readline().strip()
            if not display.isdigit():
                sys.exit("Xvfb failed to start")
            signal.alarm(0)
            os.environ["DISPLAY"] = f":{int(display)}"
            return subprocess.call(command)

    if service == "http":
        # Never run the tests against an unrelated server on the same port.
        host, port = "127.0.0.1", 3000
        socket.create_server((host, port)).close()
        args = ["npm", "run", "serve", "--", "--no-clipboard"]
        args += ["--listen", f"tcp://{host}:{port}"]
        with service_process(
            args,
            cwd=Path(__file__).resolve().parents[2],
            env={**os.environ, "NO_UPDATE_CHECK": "1"},
            stdout=sys.stderr,
        ) as server:
            while server.poll() is None:
                try:
                    with socket.create_connection((host, port)):
                        break
                except ConnectionRefusedError:
                    time.sleep(0.05)
            else:
                sys.exit("npm run serve failed to start")
            signal.alarm(0)
            return subprocess.call(command)

    sys.exit(f"Unknown test service: {service}")


if __name__ == "__main__":
    sys.exit(main())
