# EROS Q Rockbox — Bluetooth Support

<p align="center">
  <img src="https://img.shields.io/badge/Target-AIGO%20EROS%20Q%20(aigoerosq)-1f6feb?style=for-the-badge" alt="Target: AIGO EROS Q" />
  <img src="https://img.shields.io/badge/Bluetooth-A2DP%20%2F%20BlueZ%204-0082FC?style=for-the-badge&logo=bluetooth&logoColor=white" alt="Bluetooth A2DP" />
  <img src="https://img.shields.io/badge/Platform-HiBy%20Linux%20(MIPS)-orange?style=for-the-badge" alt="Platform: HiBy Linux" />
  <img src="https://img.shields.io/badge/Rockbox%20Base-8532749-success?style=for-the-badge" alt="Rockbox Base" />
  <img src="https://img.shields.io/badge/Tests-ThreadSanitizer%20Passing-brightgreen?style=for-the-badge" alt="TSan Passing" />
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0-blue?style=for-the-badge" alt="License: GPL-2.0" /></a>
  <a href="https://github.com/Eyal-Elbaz/eros-q-rockbox-bt/releases"><img src="https://img.shields.io/github/v/release/Eyal-Elbaz/eros-q-rockbox-bt?style=for-the-badge&label=Release" alt="GitHub Release" /></a>
</p>

> [!IMPORTANT]
> Custom [Rockbox](https://www.rockbox.org/) build and patchset adding **Bluetooth A2DP audio & control support** for the **AIGO EROS Q** (HiBy-hosted Linux target `aigoerosq`).

> [!WARNING]
> This is an unofficial community modification. Flashing or modifying firmware on your device carries inherent risk. Always back up your SD card and stock firmware before installing.

---

## Features

- **Full Rockbox Bluetooth Menu** (`apps/menus/hiby_bluetooth_menu.c`):
  - **Power Toggle** (`Bluetooth: On` / `Bluetooth: Off`)
  - **Paired Devices** — view, connect, and unpair saved devices
  - **Search for Devices** — scan and pair nearby discoverable Bluetooth audio devices
  - **Audio Output Routing** — switch live between `Bluetooth (<MAC>)` and `Headphones` (internal DAC)
  - **Disconnect Audio** — drop the A2DP stream and return to the internal DAC
  - **Bluetooth Status** — inspect current connection and route state
- **Seamless Audio Routing & Fallback** (`pcm-alsa.c`, `hiby_bluetooth.c`):
  - Unified ALSA pump supporting live switching between the local DAC and the BlueZ 4 `rb_bt` ALSA PCM without hanging playback
  - Immediate fallback to the local DAC on Bluetooth disconnect events
  - Monotonic stall detection (~1500 ms) that automatically falls back to the local DAC if a headset vanishes silently (e.g. out-of-range / power loss)
- **Boot Autoconnect & State Persistence**:
  - Persists Bluetooth power, route, and autoconnect arming state under `/mnt/sd_0/.rockbox/` (`rb_bt_enabled`, `rb_bt_route`, `rb_bt_armed`)
  - Explicit user disconnect disarms autoconnect and aborts in-flight connection attempts
- **Hardware & Media Button Integration**:
  - Updated `button-devinput.c` and `button-erosq.c` for hosted input and Bluetooth media control handling
- **Host-Side ThreadSanitizer Test Harness**:
  - `test_harness/test_bt_tsan.c` simulates `sys_server`, monitor sockets, and ALSA PCMs under `-fsanitize=thread` to verify race-free route toggling, disconnects, and stall recovery

---

## How It Works

Underneath Rockbox, the stock HiBy Linux environment on the EROS Q brings up the CSR8811 Bluetooth controller and runs BlueZ 4 with its ALSA A2DP plugin. Instead of reimplementing a Bluetooth stack, this patch drives the vendor `sys_server` daemon over `/var/run/sys_server` and routes Rockbox's PCM output through the `rb_bt` ALSA device when Bluetooth audio is active.

---

## Repository Contents

| Path | Description |
| :--- | :--- |
| `rockbox_bluetooth_support.patch` | Complete unified diff against upstream Rockbox (`8532749`) |
| `deploy_and_fix.sh` | Helper script to `fsck.vfat`, deploy `rockbox.erosq` to an SD card, and verify SHA-256 |
| `test_harness/test_bt_tsan.c` | Host-side ThreadSanitizer test suite for Bluetooth & ALSA state transitions |
| `LICENSE` | GNU General Public License v2.0 |

> [!NOTE]
> Prebuilt binaries (`rockbox.erosq`, `.zip`, `.upt`) and upstream Rockbox sources are excluded from git. Download compiled binaries from [**GitHub Releases**](https://github.com/Eyal-Elbaz/eros-q-rockbox-bt/releases).

---

## Installation (Prebuilt Release)

1. Download the latest `rockbox-aigoerosq-bt.zip` (or `rockbox.erosq`) from the **Releases** page.
2. Ensure Rockbox hosted bootloader is already installed on your EROS Q.
3. Copy `.rockbox/rockbox.erosq` (or extract the `.rockbox` folder) onto the root of your player's SD card, replacing the existing `rockbox.erosq`.
4. Safely eject the SD card and boot into Rockbox. Open **Bluetooth** from the main menu.

> [!TIP]
> On Linux, you can use the included deployment script (`fsck.vfat` + copy + SHA-256 verification + `sync`):
> ```bash
> ./deploy_and_fix.sh path/to/rockbox.erosq
> ```

---

## Building from Source

### Prerequisites

- Rockbox MIPS cross-toolchain (`mipsel-rockbox-linux-gnu-gcc`)
- Standard Rockbox build dependencies (`perl`, `make`, `zip`, `git`)

### Steps

1. Clone upstream Rockbox at the base commit and apply the patch:

```bash
git clone https://github.com/Rockbox/rockbox.git rockbox-src
cd rockbox-src
git checkout 853274937cb293633679e8f9a9b919fcc0671ae8
git apply ../rockbox_bluetooth_support.patch
```

2. Configure and build for `aigoerosq`:

```bash
mkdir -p ../rb-build && cd ../rb-build
../rockbox-src/tools/configure --target=aigoerosq --type=n
make -j"$(nproc)"
```

3. The compiled binary will be at `rb-build/rockbox.erosq`.

---

## Running the Host Test Harness

To run the ThreadSanitizer concurrency tests on a Linux host (requires `gcc` and `alsa-lib` development headers):

```bash
gcc -O1 -g -fsanitize=thread -pthread test_harness/test_bt_tsan.c -lasound -o test_harness/test_bt_tsan
./test_harness/test_bt_tsan
```

---

## Credits & License

- Built on [Rockbox](https://www.rockbox.org/) — licensed under the **GNU General Public License v2.0** (see [LICENSE](LICENSE)).
- AIGO EROS Q hosted target support by the Rockbox contributors.
