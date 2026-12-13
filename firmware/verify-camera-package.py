"""Verify every file listed in an integrated camera firmware package."""

import argparse
import hashlib
import json
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=Path(__file__).resolve().parent)
    root = parser.parse_args().directory.resolve()
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    for relative, expected in manifest["files"].items():
        path = (root / relative).resolve()
        if not path.is_relative_to(root):
            raise ValueError("Manifest path is outside the package")
        content = path.read_bytes()
        if len(content) != expected["bytes"] or hashlib.sha256(content).hexdigest() != expected["sha256"]:
            raise ValueError(f"File verification failed: {relative}")
    print(f"PASS {len(manifest['files'])} packaged files, sizes and SHA-256")


if __name__ == "__main__":
    main()
