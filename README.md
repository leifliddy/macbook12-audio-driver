# CS4208 audio driver for the 12-inch MacBook

Out-of-tree audio driver for the **Cirrus Logic CS4208** codec in the 12-inch
MacBook (**MacBook9,1** / 2016 and **MacBook10,1** / 2017).

The mainline kernel has no working configuration for this codec on these
machines: the codec is detected, but the speaker amplifier is never enabled, so
the built-in speakers stay silent. This module replays the initialization the
codec needs (reverse-engineered from macOS) and adds proper headphone/speaker
routing on top.

Based on davidjo's [snd_hda_macbookpro](https://github.com/davidjo/snd_hda_macbookpro).

## What works

- Internal speakers
- Headphone jack
- Automatic speaker / headphone switching on plug / unplug
- Volume control — needs one extra config step, see [Speaker volume](#3-speaker-volume-required)
- Internal microphone

## Supported hardware & kernels

|               |                                                       |
| ------------- | ----------------------------------------------------- |
| Models        | MacBook9,1 (2016), MacBook10,1 (2017)                 |
| Not supported | MacBook8,1 (2015)                                     |
| Kernels       | ≥ 5.0 (including the 6.17+ `sound/hda/codecs` layout) |
| Audio server  | PipeWire or PulseAudio                                 |

## Installation

### 1. Install build prerequisites

**Ubuntu / elementary / Debian**
```bash
sudo apt install curl dkms gcc make git linux-headers-$(uname -r)
```
For ordinary Debian/Ubuntu kernels, also install the matching `linux-source`
package as required by the preparation script.

**Ubuntu HWE / Linux Mint with an Ubuntu HWE kernel**
```bash
sudo apt install python3 patch
```
HWE kernels do not need a `linux-source-$(uname -r)` binary package. The script
identifies the exact Ubuntu source package/version from the **target kernel's
installed headers**, downloads its source archive and distribution diff over
HTTPS, verifies both against the SHA-256 checksums in the source `.dsc`, and
applies the HDA subtree patches before compiling. Uncached builds need network
access to `archive.ubuntu.com` and cache the source files for later rebuilds.
This currently supports Ubuntu's format-1.0 source packages (`orig.tar.*` plus
`diff.gz`); unsupported packaging or failed patches stop the build rather than
falling back to potentially ABI-incompatible kernel.org headers. See
[HWE source selection and test results](docs/ubuntu-hwe.md) for the root cause,
verification scope and offline test command.

**Fedora**
```bash
sudo dnf install curl dkms gcc make git kernel-devel
```
**Arch**
```bash
sudo pacman -S curl dkms gcc make git linux-headers
```

### 2. Build & install the module (DKMS — recommended)

DKMS rebuilds the module automatically whenever you install a new kernel, so
audio keeps working across kernel updates.

```bash
git clone https://github.com/leifliddy/macbook12-audio-driver.git
cd macbook12-audio-driver
sudo ./install.cirrus.driver.sh -i
sudo reboot
```

> [!NOTE]
> The first build for each upstream kernel downloads its matching source
> tarball to obtain the HD-audio codec headers. The tarball is verified against
> kernel.org's SHA-256 list and cached under
> `/var/cache/macbook12-audio-driver` for later rebuilds.

> [!IMPORTANT]
> DKMS receives its own source copy under `/usr/src`, so the cloned directory
> can be removed after installation.

To uninstall:
```bash
sudo ./install.cirrus.driver.sh -u
```

<details>
<summary>Manual build (fallback — does <b>not</b> survive kernel updates)</summary>

```bash
git clone https://github.com/leifliddy/macbook12-audio-driver.git
cd macbook12-audio-driver
sudo ./install.cirrus.driver.sh
sudo reboot
```
</details>

## Verifying

```bash
# confirm this module (not the in-tree stub) is loaded:
modinfo snd_hda_codec_cs420x | grep filename     # should point at .../updates/...

# then play a test sound and plug/unplug headphones — audio should follow:
wpctl status
```

## How it works & limitations

The CS4208 in these MacBooks drives the **speakers over a digital link**
(converter `0x0a` → pin `0x1d`, with the amplifier enabled by a GPIO) and the
**headphones over the analog DAC** (converter `0x02` → pin `0x10`). The module
replays the macOS init for both paths and, on a jack interrupt, re-points the
active stream onto the correct converter (disabling the speaker pin so it
doesn't bleed while headphones are in).

- Switching is done at the codec level and cooperates with PipeWire's own jack
  handling.
- Because the speaker relies on software volume, **very low headphone levels can
  sound slightly compressed** (reduced effective bit depth). Normal listening
  levels are unaffected.

## Credits

- **davidjo** — original [snd_hda_macbookpro](https://github.com/davidjo/snd_hda_macbookpro) reverse-engineering this is built on
- **leifliddy** — [macbook12-audio-driver](https://github.com/leifliddy/macbook12-audio-driver), the base for this fork
