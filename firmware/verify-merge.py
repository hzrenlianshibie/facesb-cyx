"""Build and run the local firmware and service contract tests for a merge."""

import argparse
from pathlib import Path
import subprocess
import sys


def main():
    firmware = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=firmware / "build-host")
    build = str(parser.parse_args().build_dir.resolve())

    try:
        subprocess.run(
            ["cmake", "-S", str(firmware / "host-tests"), "-B", build, "-G", "Ninja",
             f"-DATTENDANCE_SERVER_PYTHON={sys.executable}"],
            check=True,
        )
        subprocess.run(["cmake", "--build", build], check=True)
        subprocess.run(["ctest", "--test-dir", build, "-V", "--output-on-failure"], check=True)
    except FileNotFoundError as error:
        print(f"Build tool not found: {error.filename}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as error:
        return error.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
