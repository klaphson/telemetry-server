"""Reject missing, skipped or failed mandatory CI coverage."""

import sys
import xml.etree.ElementTree as ET
from pathlib import Path


REQUIRED = {
    "telemetry_cli",
    "telemetry_v1_compat_process",
    "telemetry_v1_compat_thread",
    "telemetry_storage_recovery_enospc",
    "telemetry_storage_recovery_path-safety",
    "telemetry_bind_address_process",
    "telemetry_bind_address_thread",
    "telemetry_client-limit_process",
    "telemetry_client-limit_thread",
    "telemetry_fd-limit_process",
    "telemetry_fd-limit_thread",
    "telemetry_protocol_ingress_process",
    "telemetry_protocol_ingress_thread",
    "telemetry_monitoring_watchdog",
    "telemetry_readiness_process",
    "telemetry_readiness_thread",
    "telemetry_monitoring_write_failure_process",
    "telemetry_monitoring_write_failure_thread",
    "telemetry_benchmark_harness",
    "telemetry_cpp_cpu_profiler_selftest",
    "telemetry_process_failure_coalesced-reader-exit",
    "telemetry_process_failure_stopped-reader-timeout",
    "telemetry_process_failure_queued-reader-timeout",
    "telemetry_process_failure_queued-reader-resume",
    "telemetry_process_smoke",
    "telemetry_threaded_smoke",
    "telemetry_crash_restart_process",
    "telemetry_crash_restart_thread",
    "telemetry_crash_restart_reader",
    "telemetry_codec_fuzz_1",
    "telemetry_codec_fuzz_20261202",
}


def validate(path: Path) -> None:
    cases = ET.parse(path).findall(".//testcase")
    names = {case.get("name") for case in cases}
    missing = REQUIRED - names
    if missing:
        raise ValueError(f"missing required tests: {', '.join(sorted(missing))}")
    for case in cases:
        name = case.get("name")
        if case.get("status") != "run" or any(
            case.find(tag) is not None for tag in ("skipped", "failure", "error")
        ):
            raise ValueError(f"test not successfully executed: {name}")
        if name == "telemetry_storage_recovery_enospc":
            output = case.findtext("system-out", "")
            if "scenario=enospc surviving_frames=" not in output or " PASS" not in output:
                raise ValueError("missing genuine ENOSPC success marker")
    print(f"CI report: {len(cases)} executed test cases; required coverage verified")


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: check_ci_report.py JUNIT_XML", file=sys.stderr)
        return 2
    try:
        validate(Path(sys.argv[1]))
    except (OSError, ET.ParseError, ValueError) as error:
        print(f"CI report failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
