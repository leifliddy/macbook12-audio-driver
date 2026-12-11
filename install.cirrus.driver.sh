#!/bin/bash

set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
action="manual"
kernel_release="$(uname -r)"

usage() {
  cat <<USAGE
Usage: $0 [--install | --uninstall] [--kernel KERNEL_RELEASE]

  -i, --install             Install with DKMS (recommended)
  -u, -r, --uninstall      Remove the DKMS installation
  -k, --kernel RELEASE      Manually build for RELEASE (default: uname -r)
USAGE
}

while (($#)); do
  case "$1" in
    -i|--install)
      action="install"
      shift
      ;;
    -r|-u|--remove|--uninstall)
      action="remove"
      shift
      ;;
    -k|--kernel)
      [[ -n ${2:-} ]] || {
        echo "$1 must be followed by a kernel release" >&2
        exit 2
      }
      kernel_release="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

cd "$script_dir"

install_wireplumber_conf() {
  (( EUID == 0 )) || return 0
  command -v wireplumber >/dev/null 2>&1 || return 0
  local wp_ver major minor
  wp_ver="$(wireplumber --version 2>/dev/null | grep -oE '[0-9]+\.[0-9]+' | head -n1 || true)"
  major="${wp_ver%%.*}"
  minor="${wp_ver#*.}"
  if [[ -n "$major" ]] && (( major > 0 || (major == 0 && minor >= 5) )); then
    install -D -m 0644 "$script_dir/contrib/wireplumber/wireplumber.conf.d/51-macbook-cs4208-softvol.conf" \
      /etc/wireplumber/wireplumber.conf.d/51-macbook-cs4208-softvol.conf
  elif [[ "$major" == "0" && "$minor" == "4" ]]; then
    install -D -m 0644 "$script_dir/contrib/wireplumber/main.lua.d/51-macbook-cs4208-softvol.lua" \
      /etc/wireplumber/main.lua.d/51-macbook-cs4208-softvol.lua
  fi
}

remove_wireplumber_conf() {
  (( EUID == 0 )) || return 0
  rm -f /etc/wireplumber/wireplumber.conf.d/51-macbook-cs4208-softvol.conf \
        /etc/wireplumber/main.lua.d/51-macbook-cs4208-softvol.lua
}

case "$action" in
  install)
    "$script_dir/dkms.sh" install
    install_wireplumber_conf
    ;;
  remove)
    "$script_dir/dkms.sh" remove
    remove_wireplumber_conf
    ;;
  manual)
    "$script_dir/prepare.cirrus.driver.sh" "$kernel_release"
    make KERNELRELEASE="$kernel_release"
    make KERNELRELEASE="$kernel_release" install
    install_wireplumber_conf
    ;;
esac
