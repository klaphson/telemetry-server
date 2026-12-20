"""One-off release rehearsal. Only for a disposable GitHub-hosted Ubuntu VM."""
import os
from pathlib import Path
import re
import socket
import struct
import subprocess as sp
import tempfile
import time

RC = "1dbca63ba914beddaa707e44ba4219669e999ab1"
FINAL = "c4533b7478947f47f61d525fc271ffd0501d99ce"
SERVICE = "telemetry-server.service"
UNIT = Path("/run/systemd/system") / SERVICE
BINARY = Path("/usr/local/bin/telemetry-server")
DATA = Path("/var/lib/telemetry-server/telemetry.bin")


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def output(*args):
    return sp.check_output(args, text=True, timeout=60).strip()


def admin(*args):
    sp.run(["sudo", "-n", "--", *args], check=True, timeout=90)


def ctl(*args):
    admin("systemctl", *args)


def prop(name):
    return output("systemctl", "show", SERVICE, "-p", name, "--value")


def build(work, rev, version):
    # The test branch supplies the harness only. Take sources and unit from each commit.
    print(f"Building {version} from {rev}")
    src = work / rev
    src.mkdir()
    archive = sp.check_output(["git", "--no-replace-objects", "archive", "--format=tar", rev])
    sp.run(["tar", "-xf", "-", "-C", src], input=archive, check=True)
    target = src / "build"
    sp.run(["cmake", "-S", src, "-B", target, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
            "-DBUILD_TESTING=OFF", "-DTELEMETRY_ENABLE_HARDENING=ON"], check=True)
    sp.run(["cmake", "--build", target, "--target", "telemetry-server", "-j", "2"], check=True)
    exe = target / "telemetry-server"
    sp.run(["bash", src / "tests/check_elf_hardening.sh", exe], check=True)
    print(output("sha256sum", exe))
    check(output(exe, "--version") == f"telemetry-server {version}", "wrong version")
    return exe, src / "packaging/systemd" / SERVICE


def install(pair, mode):
    exe, unit = pair
    if mode == "thread":
        template = unit.read_text()
        check(template.count("--port 9000 ") == 1, "unexpected unit")
        unit = exe.parent / SERVICE
        unit.write_text(template.replace("--port 9000 ", "--port 9000 --reader-mode thread "))
    admin("install", "-m", "0755", exe, BINARY)
    admin("install", "-m", "0644", unit, UNIT)
    admin("systemd-analyze", "verify", UNIT)
    ctl("daemon-reload")
    check(prop("FragmentPath") == str(UNIT) and prop("Type") == "notify", "wrong unit")
    print(f"Starting {output(BINARY, '--version')} in {mode} mode")
    ctl("start", SERVICE)


def contents():
    return sp.check_output(["sudo", "-n", "-u", "telemetry", "--", "cat", DATA], timeout=10)


def check_journal(invocation, pid, mode):
    # Restart creates a new invocation. Read the one that just finished.
    deadline = time.monotonic() + 10
    while True:
        logs = output("sudo", "-n", "journalctl", "--no-pager", "-o", "cat", "-b",
                      "_SYSTEMD_INVOCATION_ID=" + invocation)
        if "[reader] EOF" in logs and "status=success" in logs:
            break
        check(time.monotonic() < deadline, "missing EOF or final metrics")
        time.sleep(0.25)
    reader = re.search(r"\[reader\] pid=(\d+)", logs)
    check(reader and (reader[1] == pid) == (mode == "thread"), "wrong Reader PID")
    check(any("[reader-metrics]" in line and "status=success" in line and
              " synced_bytes_total=32 unsynced_bytes=0 " in line and
              " storage_errors=0 " in line for line in logs.splitlines()), "sync failed")
    print(f"PASS {mode}: server={pid}, reader={reader[1]}, EOF, synced=32 B, storage_errors=0")


def exercise(mode, expected, restart):
    pid, invocation = prop("MainPID"), prop("InvocationID")
    check(pid.isdigit() and int(pid) > 1 and re.fullmatch("[0-9a-f]{32}", invocation)
          and prop("ActiveState") == "active" and prop("SubState") == "running", "not ready")
    check(contents() == expected, "previous records changed on startup")
    number = len(expected) // 32 + 1
    frame = struct.pack("!4sHHIIQd", b"TLRY", 1, 32, 44, 7, number, number * 1.25)
    with socket.create_connection(("127.0.0.1", 9000), timeout=5) as conn:
        conn.sendall(frame)
        conn.shutdown(socket.SHUT_WR)
        check(conn.recv(1) == b"", "unexpected reply")
    check(prop("NRestarts") == "0" and prop("InvocationID") == invocation, "unexpected restart")
    ctl("restart" if restart else "stop", SERVICE)
    check_journal(invocation, pid, mode)
    if restart:
        check(prop("InvocationID") != invocation, "missing restart")
    else:
        check(prop("ActiveState") == "inactive" and prop("Result") == "success"
              and prop("ExecMainStatus") == "0", "unclean stop")
    expected += frame
    check(contents() == expected, "file differs after shutdown")
    print(f"PASS {'restart' if restart else 'stop'}: {len(expected)} bytes verified")
    return expected


def main():
    check(os.getenv("RUNNER_ENVIRONMENT") == "github-hosted" and os.geteuid() != 0
          and Path("/proc/1/comm").read_text().strip() == "systemd", "requires a hosted VM")
    units = output("systemctl", "list-unit-files", "--no-legend", "--no-pager")
    check(all(line.split()[0] != SERVICE for line in units.splitlines() if line.strip()),
          "existing service")
    for path in (UNIT, BINARY, DATA.parent):
        check(not os.path.lexists(path), f"existing path: {path}")
    with tempfile.TemporaryDirectory() as folder:
        previous = build(Path(folder), RC, "1.0.0-rc.1")
        release = build(Path(folder), FINAL, "1.0.0")
        expected = b""
        try:
            for pair, mode in ((previous, "process"), (release, "process"),
                               (release, "thread"), (previous, "process")):
                install(pair, mode)
                if pair == release:
                    expected = exercise(mode, expected, restart=True)
                expected = exercise(mode, expected, restart=False)
            check(len(expected) == 192, "expected six frames")
        except BaseException:
            sp.run(["sudo", "-n", "journalctl", "-b", "-u", SERVICE, "-n", "60", "--no-pager"])
            raise
        finally:
            if UNIT.exists():
                ctl("stop", SERVICE)
                ctl("clean", "--what=state", SERVICE)
                admin("rm", "--", UNIT)
                ctl("daemon-reload")
            if BINARY.exists():
                admin("rm", "--", BINARY)
        print("PASS systemd: RC -> 1.0.0 -> RC, both Reader modes, 192/192 bytes")


if __name__ == "__main__":
    main()
