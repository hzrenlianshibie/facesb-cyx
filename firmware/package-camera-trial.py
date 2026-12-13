"""Package the MFN camera trial built with ESP-IDF."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile


def main():
    firmware = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, default=firmware / "release" / "camera-mfn")
    parser.add_argument("--network-enabled", action="store_true", help="Explicitly package embedded local network settings")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    output = args.output.resolve()
    archive = output.with_name(output.name + ".zip")
    description = json.loads((build / "project_description.json").read_text(encoding="utf-8"))
    config = Path(description["config_file"]).read_text(encoding="utf-8")
    required = ("CONFIG_ATTENDANCE_CAMERA_TRIAL=y", "CONFIG_ATTENDANCE_CAMERA_FEEDBACK=y", "CONFIG_LIBC_NEWLIB=y")
    if not all(line in config.splitlines() for line in required):
        raise ValueError("Select the MFN camera trial with voice feedback")
    network = {}
    for setting in ("WIFI_SSID", "WIFI_PASSWORD", "SERVER_URL"):
        match = re.search(rf'^CONFIG_ATTENDANCE_STEP9_{setting}=(".*")$', config, re.MULTILINE)
        if not match:
            raise ValueError("Missing network setting in the build configuration")
        network[setting] = json.loads(match[1])
    if args.network_enabled:
        if not network["WIFI_SSID"] or not network["SERVER_URL"]:
            raise ValueError("Local network packages require a Wi-Fi SSID and server URL")
    elif any(network.values()):
        raise ValueError("Build the offline release with empty network parameters")
    flasher = json.loads((build / "flasher_args.json").read_text(encoding="utf-8"))
    expected = {
        "0x0": "bootloader/bootloader.bin", "0x8000": "partition_table/partition-table.bin",
        "0xf000": "ota_data_initial.bin", "0x20000": "attendance_terminal.bin",
        "0x720000": "xiaole.dat", "0xc20000": "espdl_models/human_face_feat.espdl",
    }
    if flasher["flash_files"] != expected:
        raise ValueError("Unexpected release image layout")
    if output.exists() or archive.exists():
        raise FileExistsError("Choose a new output directory to preserve previous packages")
    voice_manifest = json.loads((firmware / "voice-preflight/esp-sr-tts.json").read_text(encoding="utf-8"))
    voice_hash = hashlib.sha256((build / "xiaole.dat").read_bytes()).hexdigest()
    if voice_hash.upper() != voice_manifest["files"]["esp-tts/esp_tts_chinese/esp_tts_voice_data_xiaole.dat"]:
        raise ValueError("Packaged voice differs from the pinned ESP-SR asset")
    version_header = Path(description["idf_path"]) / "components/esp_common/include/esp_idf_version.h"
    sdk_version = re.findall(r"^#define ESP_IDF_VERSION_(?:MAJOR|MINOR|PATCH)\s+(\d+)\s*$",
                             version_header.read_text(encoding="utf-8"), re.MULTILINE)
    if len(sdk_version) != 3:
        raise ValueError("Could not read the ESP-IDF version")
    output.mkdir(parents=True)
    for relative in expected.values():
        target = output / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(build / relative, target)
    shutil.copyfile(build / "flash_args", output / "flash_args")
    (output / "update_args").write_text(
        "--flash-mode dio --flash-freq 80m --flash-size 16MB\n"
        "0x20000 attendance_terminal.bin\n0x720000 xiaole.dat\n0xc20000 espdl_models/human_face_feat.espdl\n",
        encoding="ascii",
    )
    shutil.copyfile(firmware.parent / "README_老师使用与部署指南.md", output / "README.md")
    shutil.copyfile(firmware / "verify-camera-package.py", output / "verify.py")
    manifest = {
        "format": 1, "created_utc": datetime.now(timezone.utc).isoformat(), "target": "esp32s3",
        "mode": "camera-mfn-local-network-trial" if args.network_enabled else "camera-mfn-offline-trial",
        "idf_version": ".".join(sdk_version),
        "voice_version": voice_manifest["version"], "flash_size_bytes": 16 * 1024 * 1024,
        "flash_files": expected, "files": {},
    }
    for path in sorted(output.rglob("*")):
        if path.is_file():
            content = path.read_bytes()
            manifest["files"][path.relative_to(output).as_posix()] = {
                "bytes": len(content), "sha256": hashlib.sha256(content).hexdigest(),
            }
    (output / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    subprocess.run([sys.executable, str(output / "verify.py")], check=True)
    with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED) as bundle:
        for path in sorted(output.rglob("*")):
            if path.is_file():
                bundle.write(path, Path(output.name) / path.relative_to(output))
    print(f"Packaged {archive}")


if __name__ == "__main__":
    main()
