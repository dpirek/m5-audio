#!/usr/bin/env bash
set -euo pipefail
umask 077

mode=${1:-}
if (( $# > 1 )) || [[ -n $mode && $mode != --deploy ]]; then
    printf 'Usage: %s [--deploy]\n' "$0" >&2
    exit 2
fi

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
work_dir=$(mktemp -d)
trap 'rm -r -- "$work_dir"' EXIT
sketch_dir="$work_dir/VoiceRecorder"
build_dir="$work_dir/build"
mkdir -- "$sketch_dir"
cp -- "$project_dir/recorder/VoiceRecorder.ino" "$project_dir/recorder/partitions.csv" "$sketch_dir/"

settings=$(python3 - "$project_dir/.env" "$sketch_dir/device_config.h" <<'PY'
import re
import sys
from pathlib import Path
from urllib.parse import urlsplit

env_file, header_file = map(Path, sys.argv[1:])
if not env_file.is_file():
    sys.exit("Missing .env. Copy .env.example and fill in the device settings.")

values = {}
for number, line in enumerate(env_file.read_text(encoding="utf-8").splitlines(), 1):
    line = line.strip()
    if not line or line.startswith("#"):
        continue
    key, separator, value = line.partition("=")
    key, value = key.strip(), value.strip()
    if not separator or not re.fullmatch(r"[A-Z][A-Z0-9_]*", key) or key in values:
        sys.exit(f"Invalid or duplicate .env setting on line {number}.")
    if value.startswith(('"', "'")):
        if len(value) < 2 or value[-1] != value[0]:
            sys.exit(f"Unclosed quote on .env line {number}.")
        value = value[1:-1]
    values[key] = value

firmware_keys = {
    "WIFI_SSID": "wifiSsid",
    "WIFI_PASSWORD": "wifiPassword",
    "UPLOAD_SERVER_URL": "uploadServer",
    "UPLOAD_TOKEN": "uploadToken",
}
for key in (*firmware_keys, "FQBN", "SERIAL_PORT"):
    if not values.get(key) and key != "WIFI_PASSWORD":
        sys.exit(f"Set {key} in .env.")
if "WIFI_PASSWORD" not in values:
    sys.exit("Set WIFI_PASSWORD in .env. Leave it empty for an open network.")

try:
    url = urlsplit(values["UPLOAD_SERVER_URL"])
    if (url.scheme not in ("http", "https") or not url.hostname
            or url.username is not None or url.path not in ("", "/")
            or url.query or url.fragment
            or url.port == 0 or any(char.isspace() for char in values["UPLOAD_SERVER_URL"])):
        raise ValueError
except ValueError:
    sys.exit("UPLOAD_SERVER_URL must be an HTTP or HTTPS server URL without a path.")
if not re.fullmatch(r"[a-f0-9]{64}", values["UPLOAD_TOKEN"]):
    sys.exit("UPLOAD_TOKEN must be 64 lowercase hex digits matching the server token.")
values["UPLOAD_SERVER_URL"] = values["UPLOAD_SERVER_URL"].rstrip("/")

ca_pem = ""
if url.scheme == "https":
    ca_file = values.get("UPLOAD_CA_FILE")
    if not ca_file:
        sys.exit("Set UPLOAD_CA_FILE to a PEM file containing the HTTPS server's trusted root CA.")
    try:
        ca_pem = (env_file.parent / ca_file).read_text(encoding="ascii")
    except (OSError, UnicodeError):
        sys.exit("Could not read UPLOAD_CA_FILE as ASCII PEM.")
    if "-----BEGIN CERTIFICATE-----" not in ca_pem or "-----END CERTIFICATE-----" not in ca_pem:
        sys.exit("UPLOAD_CA_FILE must contain a PEM certificate.")

# Encode as C++ byte escapes so credentials are never evaluated as shell or C++ code.
with header_file.open("w", encoding="ascii") as header:
    header.write("#pragma once\n")
    settings = {name: values[key] for key, name in firmware_keys.items()}
    settings["uploadCaPem"] = ca_pem
    for name, value in settings.items():
        quoted = "".join(f"\\{byte:03o}" for byte in value.encode("utf-8"))
        header.write(f'constexpr char {name}[] = "{quoted}";\n')
print(values["FQBN"])
print(values["SERIAL_PORT"])
PY
)
mapfile -t config <<< "$settings"
fqbn=${config[0]}
serial_port=${config[1]}

compile=(arduino-cli compile --fqbn "$fqbn" --clean --build-path "$build_dir")
if [[ $mode == --deploy ]]; then
    "${compile[@]}" "$sketch_dir"
    arduino-cli upload --verify --fqbn "$fqbn" --port "$serial_port" --input-dir "$build_dir" "$sketch_dir"
else
    output_dir="$project_dir/.build/VoiceRecorder"
    mkdir -p -- "$output_dir"
    "${compile[@]}" --output-dir "$output_dir" "$sketch_dir"
    printf 'Firmware artifacts saved to %s\n' "$output_dir"
fi
