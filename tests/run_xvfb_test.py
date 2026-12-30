import argparse
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time


def isolated_environment(directory):
    permitted = {
        "PATH", "LD_LIBRARY_PATH", "ASAN_OPTIONS", "LSAN_OPTIONS",
        "UBSAN_OPTIONS", "MALLOC_PERTURB_", "LIBGL_ALWAYS_SOFTWARE",
        "LP_NUM_THREADS", "LANG", "LC_ALL",
    }
    environment = {
        name: value for name, value in os.environ.items()
        if name in permitted or name.startswith(("QT_", "QSG_", "QML_", "VK_", "MESA_"))
    }
    environment.setdefault("PATH", "/usr/local/bin:/usr/bin:/bin")
    environment.setdefault("LIBGL_ALWAYS_SOFTWARE", "1")
    environment.setdefault("LP_NUM_THREADS", "2")
    environment["HOME"] = str(directory)
    environment["XDG_RUNTIME_DIR"] = str(directory / "runtime")
    environment["QT_QPA_PLATFORM"] = "xcb"
    Path(environment["XDG_RUNTIME_DIR"]).mkdir(mode=0o700)
    return environment


def terminate(process):
    if process.poll() is not None:
        return
    os.killpg(process.pid, signal.SIGTERM)
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--xvfb", default="Xvfb")
    parser.add_argument("--timeout", type=float, default=150)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    arguments = parser.parse_args()
    command = arguments.command
    if command and command[0] == "--":
        command = command[1:]
    if not command or arguments.timeout <= 0:
        parser.error("A test command and positive timeout are required")
    with tempfile.TemporaryDirectory(prefix="luma-xvfb-") as temporary:
        directory = Path(temporary)
        environment = isolated_environment(directory)
        display_reader, display_writer = os.pipe()
        with (directory / "xvfb.log").open("w+") as log:
            server = subprocess.Popen(
                [arguments.xvfb, "-displayfd", str(display_writer), "-screen", "0",
                 "1280x800x24", "-nolisten", "tcp", "-ac"],
                pass_fds=(display_writer,), env=environment, stdout=log, stderr=log,
                start_new_session=True,
            )
            os.close(display_writer)
            try:
                deadline = time.monotonic() + 10
                display = b""
                while b"\n" not in display and time.monotonic() < deadline:
                    readable, _, _ = select.select([display_reader], [], [], 0.1)
                    if server.poll() is not None:
                        raise RuntimeError("Xvfb exited before publishing a display")
                    if readable:
                        fragment = os.read(display_reader, 32)
                        if not fragment or len(display) + len(fragment) > 32:
                            raise RuntimeError("Invalid Xvfb display response")
                        display += fragment
                number = display.strip()
                if not number.isdigit():
                    raise RuntimeError("Xvfb did not publish a usable display within 10 seconds")
                environment["DISPLAY"] = ":" + number.decode("ascii")
                test = subprocess.Popen(command, env=environment, start_new_session=True)
                try:
                    return test.wait(timeout=arguments.timeout)
                except subprocess.TimeoutExpired:
                    terminate(test)
                    raise RuntimeError("Native test exceeded its execution deadline")
            except (OSError, RuntimeError) as error:
                print(str(error), file=sys.stderr)
                log.seek(0)
                print(log.read(8192), file=sys.stderr)
                return 1
            finally:
                os.close(display_reader)
                terminate(server)


if __name__ == "__main__":
    sys.exit(main())
