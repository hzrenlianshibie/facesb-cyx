"""Run host regression, stage ASCII-path sources, build and verify an MFN camera package."""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile


FIRMWARE = Path(__file__).resolve().parent
NETWORK_KEYS = ("WIFI_SSID", "WIFI_PASSWORD", "SERVER_URL")


def read_network(path):
    values = {key: "" for key in NETWORK_KEYS}
    if path is None:
        return values
    supplied = set()
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        match = re.fullmatch(r'CONFIG_ATTENDANCE_STEP9_(WIFI_SSID|WIFI_PASSWORD|SERVER_URL)=(".*")', line)
        if not match or match[1] in supplied:
            raise ValueError("Local network file must contain each of the three network settings exactly once")
        values[match[1]] = json.loads(match[2])
        supplied.add(match[1])
    if len(supplied) != 3 or not values["WIFI_SSID"] or not values["SERVER_URL"]:
        raise ValueError("Local network configuration requires a Wi-Fi SSID and server URL")
    if len(values["WIFI_SSID"].encode("utf-8")) > 32 or len(values["WIFI_PASSWORD"].encode("utf-8")) > 64:
        raise ValueError("Local network setting exceeds device capacity")
    from urllib.parse import urlsplit
    url = urlsplit(values["SERVER_URL"])
    if url.scheme not in ("http", "https") or not url.hostname or url.username or url.password or url.query or url.fragment:
        raise ValueError("Use an HTTP(S) service root without embedded login or query parameters")
    if any(any(character in value for character in ("\n", "\r", "\x00")) for value in values.values()):
        raise ValueError("Local network settings contain control characters")
    return values


def stage_sources(work):
    marker = work / "attendance-builder.json"
    if work.exists() and any(work.iterdir()) and not marker.exists():
        raise ValueError("Use a new build directory or one already managed by this script")
    work.mkdir(parents=True, exist_ok=True)
    previous = json.loads(marker.read_text(encoding="utf-8")) if marker.exists() else {"sources": {}}
    files = [FIRMWARE / name for name in ("CMakeLists.txt", "sdkconfig.defaults", "partitions.csv", "dependencies.lock")]
    for folder in ("main", "step9-preflight/main", "voice-preflight/main"):
        files.extend(path for path in (FIRMWARE / folder).rglob("*") if path.is_file())
    files.extend(FIRMWARE / "voice-preflight" / name for name in ("voice-playback.cmake", "sdkconfig.voice.defaults"))
    sources = {}
    for source in files:
        relative = source.relative_to(FIRMWARE).as_posix()
        target = work / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists() or target.read_bytes() != source.read_bytes():
            shutil.copyfile(source, target)
        sources[relative] = hashlib.sha256(source.read_bytes()).hexdigest()
    for old in set(previous["sources"]) - set(sources):
        target = (work / old).resolve()
        if not target.is_relative_to(work) or not target.is_file():
            raise ValueError("Invalid previously staged source path")
        target.unlink()  # Only a tracked source file under the verified build root.
    marker.write_text(json.dumps({"sources": sources}, indent=2) + "\n", encoding="utf-8")
    return sources


def sdk_environment(args):
    idf = args.idf_path.resolve()
    header = (idf / "components/esp_common/include/esp_idf_version.h").read_text(encoding="utf-8")
    version = re.findall(r"^#define ESP_IDF_VERSION_(?:MAJOR|MINOR|PATCH)\s+(\d+)\s*$", header, re.MULTILINE)
    if version != ["6", "1", "1"]:
        raise ValueError("This project is validated with ESP-IDF 6.1.1")
    tools = args.idf_tools_path.resolve()
    python = args.idf_python or tools / "python/v6.1.1/venv/Scripts/python.exe"
    python = python.resolve()
    if not python.is_file():
        raise ValueError("Provide the installed ESP-IDF Python with --idf-python")
    env = os.environ.copy()
    env.update(IDF_PATH=str(idf), IDF_TOOLS_PATH=str(tools), IDF_PYTHON_ENV_PATH=str(python.parent.parent),
               ESP_IDF_VERSION="6.1.1", PYTHONUTF8="1")
    # The Windows installer uses a flat tools directory, unlike idf_tools.py's usual tools/tools layout.
    bins = [str(python.parent)]
    for folder, executable in (("xtensa-esp-elf", "xtensa-esp32s3-elf-gcc.exe"), ("ninja", "ninja.exe"),
                               ("cmake", "cmake.exe"), ("ccache", "ccache.exe")):
        matches = sorted((tools / folder).rglob(executable)) if (tools / folder).exists() else []
        if not matches and (tools / "tools" / folder).exists():
            matches = sorted((tools / "tools" / folder).rglob(executable))
        if matches:
            bins.append(str(matches[-1].parent))
    env["PATH"] = os.pathsep.join(bins + [env.get("PATH", "")])
    if not shutil.which("xtensa-esp32s3-elf-gcc", path=env["PATH"]):
        raise ValueError("ESP32-S3 compiler not found under --idf-tools-path or PATH")
    roms = sorted((tools / "esp-rom-elfs").glob("*")) if (tools / "esp-rom-elfs").exists() else []
    if roms:
        env["ESP_ROM_ELF_DIR"] = str(roms[-1])
    return python, env


def verify_voice(root):
    manifest = json.loads((FIRMWARE / "voice-preflight/esp-sr-tts.json").read_text(encoding="utf-8"))
    for name, checksum in manifest["files"].items():
        if hashlib.sha256((root / name).read_bytes()).hexdigest().upper() != checksum:
            raise ValueError("Prepared ESP-SR TTS asset failed checksum validation")


def run(command, log, *, cwd=None, env=None):
    with log.open("w", encoding="utf-8") as output:
        result = subprocess.run([str(arg) for arg in command], cwd=cwd, env=env, stdout=output, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}); inspect {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, default=Path(tempfile.gettempdir()) / "attendance-camera-build")
    parser.add_argument("--idf-path", type=Path, default=Path(os.getenv("IDF_PATH", "E:/Develop/ESP-IDF/esp-idf-v6.1.1")))
    parser.add_argument("--idf-tools-path", type=Path, default=Path(os.getenv("IDF_TOOLS_PATH", "E:/Develop/ESP-IDF/tools")))
    parser.add_argument("--idf-python", type=Path)
    parser.add_argument("--tts-root", type=Path, default=Path(os.getenv("ATTENDANCE_TTS_ROOT", "E:/Develop/esp32-attendance-voice-check/esp-sr-tts")))
    parser.add_argument("--network-config", type=Path, help="Local Kconfig file containing only network settings")
    parser.add_argument("--setup-password-file", type=Path, help="Private file containing this board's setup hotspot passphrase")
    parser.add_argument("--output", type=Path, help="New package directory; existing releases are preserved")
    parser.add_argument("--component-cache", type=Path, help="Optional existing managed_components directory to seed a fresh build")
    args = parser.parse_args()
    work = args.work_dir.resolve()
    if not work.as_posix().isascii() or any(char.isspace() for char in work.as_posix()):
        raise ValueError("Use an ASCII build path without spaces")
    if work == FIRMWARE or work.is_relative_to(FIRMWARE) or FIRMWARE.is_relative_to(work):
        raise ValueError("Keep the build directory separate from the source project")
    network = read_network(args.network_config)
    setup_password = args.setup_password_file.read_text(encoding="utf-8-sig").rstrip("\r\n") if args.setup_password_file else ""
    if args.setup_password_file and (not 12 <= len(setup_password) <= 63
                                     or not all(" " <= char <= "~" for char in setup_password)):
        raise ValueError("Use a private setup passphrase of 12 to 63 printable ASCII characters")
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S")
    mode = "local-network" if args.network_config else "offline"
    output = (args.output or FIRMWARE / "release" / f"camera-mfn-{mode}-{stamp}").resolve()
    if output.exists() or output.with_name(output.name + ".zip").exists():
        raise FileExistsError("Choose a new output directory to preserve previous releases")
    python, env = sdk_environment(args)
    verify_voice(args.tts_root.resolve())
    sources = stage_sources(work)
    if args.component_cache and not (work / "managed_components").exists():
        shutil.copytree(args.component_cache, work / "managed_components")
    logs = work / "logs" / stamp
    logs.mkdir(parents=True, exist_ok=False)
    print("[1/5] Running all host regressions", flush=True)
    host_env = os.environ.copy()
    host_env["PYTHONUTF8"] = "1"
    run([sys.executable, "-B", FIRMWARE / "verify-merge.py", "--build-dir", work / "build-host"], logs / "host-tests.log", env=host_env)
    print("[2/5] Building ESP32-S3 camera firmware", flush=True)
    config = work / "sdkconfig.camera.build.defaults"
    config.write_text("CONFIG_ATTENDANCE_CAMERA_TRIAL=y\nCONFIG_ATTENDANCE_CAMERA_FEEDBACK=y\n"
                      + f"CONFIG_ATTENDANCE_SETUP_AP_PASSWORD={json.dumps(setup_password)}\n"
                      + "".join(f"CONFIG_ATTENDANCE_STEP9_{key}={json.dumps(value, ensure_ascii=False)}\n" for key, value in network.items()), encoding="utf-8")
    # Regenerate the network config on every invocation, including a switch back to offline.
    generated = work / f"sdkconfig.camera.{mode}.generated"
    generated.write_text(config.read_text(encoding="utf-8"), encoding="utf-8")
    build = work / f"build-camera-{mode}"
    run([python, args.idf_path.resolve() / "tools/idf.py", "-B", build,
         "-D", f"SDKCONFIG={generated.as_posix()}",
         "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;voice-preflight/sdkconfig.voice.defaults;sdkconfig.camera.build.defaults",
         "-D", f"ATTENDANCE_TTS_ROOT={args.tts_root.resolve().as_posix()}", "build"], logs / "firmware-build.log", cwd=work, env=env)
    print("[3/5] Checking sources and application image", flush=True)
    for relative, checksum in sources.items():
        if hashlib.sha256((FIRMWARE / relative).read_bytes()).hexdigest() != checksum:
            raise ValueError("Source changed while building; rerun before publishing")
    run([python, "-m", "esptool", "--chip", "esp32s3", "image-info", build / "attendance_terminal.bin"], logs / "image-info.log", env=env)
    print("[4/5] Packaging images and checksums", flush=True)
    command = [sys.executable, "-B", FIRMWARE / "package-camera-trial.py", "--build-dir", build, "--output", output]
    if args.network_config:
        command.append("--network-enabled")
    run(command, logs / "package.log", env=host_env)
    print("[5/5] Verifying the extracted ZIP", flush=True)
    archive = output.with_name(output.name + ".zip")
    extracted = Path(tempfile.mkdtemp(prefix="attendance-camera-verify-"))
    with zipfile.ZipFile(archive) as bundle:
        for name in bundle.namelist():
            if not (extracted / name).resolve().is_relative_to(extracted):
                raise ValueError("Unsafe archive entry")
        bundle.extractall(extracted)
    run([sys.executable, "-B", extracted / output.name / "verify.py"], logs / "zip-verify.log", env=host_env)
    soak_runs = sorted((work / "build-host/simulated-soak").glob("*/summary.json"), key=lambda path: path.stat().st_mtime_ns)
    report = {"mode": mode, "source_sha256": sources, "logs": str(logs), "archive": str(archive),
              "archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
              "soak": json.loads(soak_runs[-1].read_text(encoding="utf-8"))}
    (logs / "build-report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    archive.with_suffix(".report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"PASS {archive}\nEvidence {logs / 'build-report.json'}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        print(str(error), file=sys.stderr)
        raise SystemExit(1)
