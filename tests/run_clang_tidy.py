"""Analyze tracked non-test C/C++ sources and report included-header diagnostics."""

import json
from pathlib import Path
import re
import subprocess
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print("Usage: run_clang_tidy.py BUILD_DIR", file=sys.stderr)
        return 2

    try:
        root = Path(subprocess.check_output(
            ["git", "rev-parse", "--show-toplevel"], text=True
        ).strip()).resolve()
        build = Path(sys.argv[1]).resolve()
        entries = json.loads((build / "compile_commands.json").read_text())
        tracked = subprocess.check_output(
            ["git", "-C", str(root), "ls-files", "-z", "--",
             "*.cpp", "*.cc", "*.cxx", "*.c", "*.hpp", "*.hh", "*.hxx", "*.h"]
        ).decode().split("\0")
        # Exclude test directories at any depth, not benchmark tools.
        paths = {
            Path(name) for name in tracked if name
            and not {"test", "tests"}.intersection(Path(name).parts[:-1])
        }
        headers = {path for path in paths if path.suffix in {".hpp", ".hh", ".hxx", ".h"}}
        sources = paths - headers
        if not sources:
            raise ValueError("no tracked non-test sources")
        targets = {root / path: str(path) for path in sources}
        available = {
            (Path(entry["directory"]) / entry["file"]).resolve()
            for entry in entries
        }
        missing = {label for path, label in targets.items() if path.resolve() not in available}
        if missing:
            raise ValueError("missing compile commands:\n" + "\n".join(sorted(missing)))

        # Match only tracked non-test headers, not entire module directories.
        header_filter = (
            "^(" + "|".join(re.escape(str(root / path)) for path in sorted(headers)) + ")$"
            if headers else "^$"
        )
        common = [
            "clang-tidy-18", "-p", str(build),
            "--config-file=" + str(root / ".clang-tidy"),
            "--header-filter=" + header_filter,
        ]
        subprocess.run(common + ["--verify-config"], check=True)
        failed = []
        print(f"Analyzing {len(sources)} non-test sources "
              f"({len(headers)} eligible header paths)", flush=True)
        for path, label in sorted(targets.items(), key=lambda item: item[1]):
            print(f"=== clang-tidy: {label} ===", flush=True)
            result = subprocess.run(common + [str(path)])
            if result.returncode != 0:
                failed.append(label)
        if failed:
            raise ValueError("clang-tidy failed for:\n" + "\n".join(failed))
        print(f"clang-tidy PASS: {len(sources)} non-test translation units")
        return 0
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print(f"static analysis failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
