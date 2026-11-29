#!/usr/bin/env bash
set -euo pipefail

if (( $# > 1 )); then
    printf 'Usage: %s [serial-port]\n' "$0" >&2
    exit 2
fi

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
if cli=$(type -P arduino-cli); then
    :
elif [[ -x ${HOME:-}/.local/bin/arduino-cli ]]; then
    cli="$HOME/.local/bin/arduino-cli"
else
    printf 'arduino-cli was not found in PATH or ~/.local/bin. Run this script as the user who installed Arduino CLI.\n' >&2
    exit 1
fi

port=${1:-}
if [[ -z $port ]]; then
    matches=()
    for tty in /sys/class/tty/ttyACM* /sys/class/tty/ttyUSB*; do
        device=$(readlink -e -- "$tty/device") || continue
        while [[ $device == /sys/devices/* && ! -r $device/idVendor ]]; do
            device=${device%/*}
        done
        if [[ -r $device/idVendor && -r $device/idProduct ]] &&
            [[ $(<"$device/idVendor") == 1a86 && $(<"$device/idProduct") == 55d4 ]]; then
            matches+=("/dev/${tty##*/}")
        fi
    done
    case ${#matches[@]} in
        0)
            printf 'USB adapter 1a86:55d4 has no visible serial interface. If you know its port, pass it as an argument.\n' >&2
            exit 1
            ;;
        1) port=${matches[0]} ;;
        *)
            printf 'Multiple matching adapters. Pass the correct port as an argument:\n' >&2
            printf '  %s\n' "${matches[@]}" >&2
            exit 1
            ;;
    esac
fi

if [[ ! -c $port ]]; then
    printf 'Serial device %s is unavailable here. Run this script in a terminal with USB access.\n' "$port" >&2
    exit 1
fi
if [[ ! -r $port || ! -w $port ]]; then
    printf 'Read and write access to %s is required.\n' "$port" >&2
    ls -lL -- "$port" >&2
    id -nG >&2
    exit 1
fi

artifacts="$project_dir/.build/VoiceRecorder"
for image in bin bootloader.bin partitions.bin; do
    if [[ ! -s $artifacts/VoiceRecorder.ino.$image ]]; then
        printf 'Missing firmware file %s. Run %q first.\n' "VoiceRecorder.ino.$image" "$project_dir/scripts/build.sh" >&2
        exit 1
    fi
done

work_dir=$(mktemp -d)
trap 'rm -r -- "$work_dir"' EXIT
sketch_dir="$work_dir/VoiceRecorder"
mkdir -- "$sketch_dir"
cp -- "$project_dir/recorder/VoiceRecorder.ino" "$sketch_dir/"

printf 'Uploading existing VoiceRecorder firmware on %s\n' "$port"
"$cli" upload --verify --fqbn m5stack:esp32:m5stack_stickc_plus2 \
    --port "$port" --input-dir "$artifacts" "$sketch_dir"
