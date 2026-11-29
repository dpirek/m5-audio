#!/bin/bash
set -euo pipefail

if (( EUID != 0 )) || [[ -z ${SUDO_USER:-} || $SUDO_USER == root ]]; then
    printf 'Run this from your regular user account with sudo ./install-m5stickc.sh\n' >&2
    exit 1
fi

apt-get update
apt-get install -y \
    build-essential ca-certificates git wget flex bison gperf \
    python3 python3-pip python3-venv cmake ninja-build ccache \
    libffi-dev libssl-dev dfu-util libusb-1.0-0

# Keep the SDK, toolchain, and Python environment owned by the regular user.
sudo -H -u "$SUDO_USER" -- /bin/bash -s <<'USER_INSTALL'
set -euo pipefail

version=v5.5.5
sdk_dir="$HOME/esp/esp-idf-$version"
mkdir -p -- "$HOME/esp"

if [[ ! -e "$sdk_dir" ]]; then
    git clone --branch "$version" --depth 1 \
        https://github.com/espressif/esp-idf.git "$sdk_dir"
fi

cd -- "$sdk_dir"
if [[ ! -d .git ]] || [[ $(git describe --tags --exact-match HEAD) != "$version" ]]; then
    printf 'Expected ESP-IDF %s at %s\n' "$version" "$sdk_dir" >&2
    exit 1
fi

git submodule update --init --recursive
./install.sh esp32

(
    source ./export.sh
    idf.py --version
    xtensa-esp32-elf-gcc --version
    xtensa-esp32-elf-g++ --version
)
printf '\nActivate ESP-IDF in a regular user shell with\n  source %q\n' "$sdk_dir/export.sh"
USER_INSTALL

if ! id -nG "$SUDO_USER" | tr ' ' '\n' | grep -Fx dialout >/dev/null; then
    usermod -aG dialout "$SUDO_USER"
    printf 'Log out and back in to enable serial access through the dialout group.\n'
fi
