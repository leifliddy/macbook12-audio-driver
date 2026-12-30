#!/bin/bash

set -euo pipefail

kernel_release="${1:-$(uname -r)}"
kernel_version="${kernel_release%%-*}"
kernel_version="${kernel_version%%_*}"

# Debian kernels carry an ABI suffix such as "+deb13" (6.12.115+deb13-amd64).
# Keep the full distro version around for the source-package lookup below,
# but normalize to the plain upstream version for the checks that follow.
deb_full_version=""
if [[ $kernel_version == *+* ]]; then
  deb_full_version="$kernel_version"
  kernel_version="${kernel_version%%+*}"
fi

if [[ ! $kernel_version =~ ^[0-9]+\.[0-9]+(\.[0-9]+)?([.-]rc[0-9]+)?$ ]]; then
  echo "Unsupported kernel release: $kernel_release" >&2
  exit 2
fi

major_version="${kernel_version%%.*}"
version_tail="${kernel_version#*.}"
minor_version="${version_tail%%.*}"
kernel_short_version="$major_version.$minor_version"

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$script_dir"

build_dir="$script_dir/build"
patch_dir="$script_dir/patch_cirrus"
hda_dir="$build_dir/hda"

if [[ -n ${MACBOOK12_AUDIO_KERNEL_CACHE:-} ]]; then
  cache_dir="$MACBOOK12_AUDIO_KERNEL_CACHE"
elif (( EUID == 0 )); then
  cache_dir="/var/cache/macbook12-audio-driver"
else
  cache_dir="$build_dir"
fi

# Official upstream first, then mirrors. curl's speed limit makes a throttled
# mirror fail over instead of downloading at a few KB/s for hours.
mirror_roots=(
  "https://cdn.kernel.org/pub/linux/kernel"
  "https://mirrors.ustc.edu.cn/kernel.org/linux/kernel"
  "https://mirrors.aliyun.com/linux-kernel"
  "https://mirrors.tuna.tsinghua.edu.cn/kernel"
)

download() {
  local url="$1"
  local destination="$2"

  if command -v curl >/dev/null; then
    curl --fail --location --retry 2 --connect-timeout 15 \
      --speed-time 30 --speed-limit 10240 \
      --silent --show-error --output "$destination" "$url"
  elif command -v wget >/dev/null; then
    wget --quiet --tries=2 --timeout=30 --output-document="$destination" "$url"
  else
    echo "Install curl or wget to download the matching kernel source." >&2
    return 127
  fi
}

refresh_checksums() {
  local partial="$checksums.part"
  local root
  rm -f "$partial"
  for root in "${mirror_roots[@]}"; do
    if download "$root/v${major_version}.x/sha256sums.asc" "$partial" && [[ -s $partial ]]; then
      mv "$partial" "$checksums"
      return 0
    fi
    rm -f "$partial"
  done
  echo "Could not download sha256sums.asc" >&2
  return 1
}

checksum_for() {
  local archive_name="$1"
  awk -v filename="$archive_name" '$2 == filename { print $1; exit }' "$checksums"
}

mkdir -p "$build_dir" "$cache_dir"
rm -rf "$hda_dir"

# Debian/Ubuntu Kernel logic adapted from https://github.com/davidjo/snd_hda_macbookpro/blob/master/install.cirrus.driver.sh
is_debian_like=0
# Check if we are dealing with Debian
if [[ $(grep '^NAME=' /etc/os-release | grep -c Debian) -eq 1 ]]; then
  is_debian_like=1
# Check if we are dealing with Ubuntu
elif [[ $(grep '^NAME=' /etc/os-release | grep -c Ubuntu) -eq 1 ]]; then
  is_debian_like=1
# For Unbuntu based distributions like Mint, ubuntu will be mentionned in ID_LIKE
elif [[ $(grep '^ID_LIKE=' /etc/os-release | grep -c "ubuntu") -eq 1 ]]; then
  is_debian_like=1
# In some other Unbuntu based distributions like Pop OS, we need to check ID
elif [ $(grep '^ID=' /etc/os-release | grep -c "ubuntu") -eq 1 ]; then
  is_debian_like=1
fi

hwe_prepared=0
# Inspect the target headers, not uname -r: DKMS may build another kernel.
hwe_source=""
if command -v dpkg-query >/dev/null; then
  hwe_source="$(dpkg-query -W -f='${source:Package}' \
    "linux-headers-$kernel_release" 2>/dev/null || true)"
fi
if [[ $hwe_source == linux-hwe-* ]]; then
  for dependency in python3 curl patch; do
    if ! command -v "$dependency" >/dev/null; then
      echo "Ubuntu HWE source preparation requires $dependency." >&2
      exit 1
    fi
  done
  python3 "$script_dir/prepare.ubuntu-hwe.py" \
    "$kernel_release" "$build_dir" "$cache_dir"
  hwe_prepared=1
elif [ $is_debian_like -ge 1 ]; then
  # NOTE for Ubuntu we need to use the distribution kernel sources as they seem
  # to be significantly modified from the mainline kernel sources generally with backports from later kernels
  # HWE source packages are handled above; retain the existing linux-source
  # package path for ordinary Debian/Ubuntu kernels.

  # Ubuntu names its source package after the full upstream version
  # (linux-source-6.8.0); Debian names it after the stable kernel ABI
  # (linux-source-6.12) regardless of the point release.
  source_candidates=(
    "/usr/src/linux-source-${kernel_version}.tar.bz2"
    "/usr/src/linux-source-${kernel_version}.tar.xz"
  )
  if [[ -n $deb_full_version && $deb_full_version != "$kernel_version" ]]; then
    source_candidates+=(
      "/usr/src/linux-source-${deb_full_version}.tar.bz2"
      "/usr/src/linux-source-${deb_full_version}.tar.xz"
    )
  fi
  if [[ $kernel_short_version != "$kernel_version" ]]; then
    source_candidates+=(
      "/usr/src/linux-source-${kernel_short_version}.tar.bz2"
      "/usr/src/linux-source-${kernel_short_version}.tar.xz"
    )
  fi

  archive=""
  for candidate in "${source_candidates[@]}"; do
    if [[ -f $candidate ]]; then
      archive="$candidate"
      # Derive the archive top-level directory from its file name
      # (linux-source-6.12.tar.xz -> source-6.12, linux-6.8.0.tar.bz2 -> 6.8.0)
      kernel_version="$(basename "$candidate" | sed -E 's/^linux-(.*)\.tar\.[^.]+$/\1/')"
      break
    fi
  done

  if [[ -z $archive ]]; then
    echo "Linux kernel source not found in /usr/src:" >&2
    for candidate in "${source_candidates[@]}"; do
      echo "  $candidate" >&2
    done
    echo "assuming the linux kernel source package is not installed" >&2
    echo "please install the linux kernel source package:" >&2
    echo "sudo apt install linux-source-$kernel_short_version" >&2
    echo "if the above doesn't work because some distros don't use LTS kernels, download the linux-source .deb file" >&2
    echo "using Archive Manager, open data.tar.zst, extract /usr/src/linux-source-*.tar.bz2" >&2
    echo "NOTE - This does not work for HWE kernels" >&2
    exit 1
  fi
else
  checksums="$cache_dir/sha256sums-v${major_version}.asc"
  [[ -f $checksums ]] || refresh_checksums
  archive=""
  for candidate_version in "$kernel_version" "$kernel_short_version"; do
    archive_name="linux-${candidate_version}.tar.xz"
    expected_sha256="$(checksum_for "$archive_name")"

    if [[ -z $expected_sha256 ]]; then
      refresh_checksums
      expected_sha256="$(checksum_for "$archive_name")"
    fi
    [[ -n $expected_sha256 ]] || continue

    candidate_archive="$cache_dir/$archive_name"
    if [[ -f $candidate_archive ]]; then
      actual_sha256="$(sha256sum "$candidate_archive" | awk '{ print $1 }')"
    else
      actual_sha256=""
    fi

    if [[ $actual_sha256 != "$expected_sha256" ]]; then
      partial_archive="$candidate_archive.part"
      downloaded=0
      for root in "${mirror_roots[@]}"; do
        rm -f "$partial_archive"
        echo "Downloading $archive_name from $root"
        if ! download "$root/v${major_version}.x/$archive_name" "$partial_archive"; then
          continue
        fi

        actual_sha256="$(sha256sum "$partial_archive" | awk '{ print $1 }')"
        if [[ $actual_sha256 != "$expected_sha256" ]]; then
          echo "SHA-256 verification failed for $archive_name from $root" >&2
          continue
        fi
        mv "$partial_archive" "$candidate_archive"
        downloaded=1
        break
      done
      rm -f "$partial_archive"
      if (( ! downloaded )); then
        continue
      fi
    fi

    archive="$candidate_archive"
    kernel_version="$candidate_version"
    break
  done

  if [[ -z $archive ]]; then
    echo "No verified kernel.org source archive found for $kernel_release" >&2
    exit 4
  fi
fi

if (( major_version > 6 || (major_version == 6 && minor_version >= 17) )); then
  makefile_name="Makefile_cs420x"
  if (( ! hwe_prepared )); then
    tar --strip-components=2 -xf "$archive" --directory="$build_dir" \
      "linux-${kernel_version}/sound/hda"
  fi
  mv "$hda_dir/codecs/cirrus/Makefile" "$hda_dir/codecs/cirrus/Makefile.orig"
  mv "$hda_dir/codecs/cirrus/cs420x.c" "$hda_dir/codecs/cirrus/cs420x.c.orig"
  cp "$patch_dir/cs420x.c" \
    "$patch_dir/patch_cirrus_a1534_setup.h" \
    "$patch_dir/patch_cirrus_a1534_pcm.h" \
    "$patch_dir/patch_cirrus_a1534_headset.h" \
    "$hda_dir/codecs/cirrus"
  cp "$patch_dir/$makefile_name" "$hda_dir/codecs/cirrus/Makefile"
else
  makefile_name="Makefile_cirrus"
  if (( ! hwe_prepared )); then
    tar --strip-components=3 -xf "$archive" --directory="$build_dir" \
      "linux-${kernel_version}/sound/pci/hda"
  fi
  mv "$hda_dir/Makefile" "$hda_dir/Makefile.orig"
  mv "$hda_dir/patch_cirrus.c" "$hda_dir/patch_cirrus.c.orig"
  cp "$patch_dir/patch_cirrus.c" \
    "$patch_dir/patch_cirrus_a1534_setup.h" \
    "$patch_dir/patch_cirrus_a1534_pcm.h" \
    "$patch_dir/patch_cirrus_a1534_headset.h" \
    "$hda_dir"
  cp "$patch_dir/$makefile_name" "$hda_dir/Makefile"
fi

if (( major_version > 6 || (major_version == 6 && minor_version >= 17) )); then
  sed -i 's/\.free/.remove/' "$hda_dir/codecs/cirrus/patch_cirrus_a1534_pcm.h"
fi

# The quirk table type of snd_hda_pick_fixup() changed from snd_pci_quirk to
# hda_quirk in 6.13 and was backported to the 6.6 and 6.1 stable series, so
# look at the kernel's own header instead of the version number.
if (( major_version < 6 || (major_version == 6 && minor_version < 17) )); then
  if grep -q 'const struct hda_quirk \*quirk' "$hda_dir/hda_local.h"; then
    sed -i 's/snd_pci_quirk/hda_quirk/' "$hda_dir/patch_cirrus.c"
    sed -i 's/SND_PCI_QUIRK\b/HDA_CODEC_QUIRK/' "$hda_dir/patch_cirrus.c"
  else
    sed -i 's/hda_quirk/snd_pci_quirk/' "$hda_dir/patch_cirrus.c"
  fi
fi

if (( major_version < 5 || (major_version == 5 && minor_version < 6) )); then
  sed -i 's/timespec64/timespec/' "$hda_dir/patch_cirrus.c"
  sed -i 's/timespec64/timespec/' "$hda_dir/patch_cirrus_a1534_pcm.h"
  sed -i 's/ktime_get_real_ts64/getnstimeofday/' "$hda_dir/patch_cirrus_a1534_pcm.h"
fi

cp "$script_dir/$makefile_name" "$script_dir/Makefile"
