# EROS Q Bluetooth — Native Stack Port (HCI Passthrough)

Status: **Phase 1 + stack integration complete (build-verified); on-device validation pending.**
Branch: `native-bt-port` (based on gerrit series tip `ch8932`, Zephyr host stack).
Fallback: old BlueZ/ALSA patch preserved on `master`.

## 1. Background

Rockbox admin feedback on the original BlueZ/ALSA patch:
- Hosted ErosQ port is deprecated; native port is the future.
- Don't create bespoke single-platform BT integrations.
- Reuse the shared BT menu + config store from the in-flight erosqnative + rocker series.
- Use a dedicated audio sink, not an in-place mangled ALSA sink.
- Recommended: adapt the simulator's HCI passthrough, detach BlueZ, use the same native stack as native ports.

Gerrit series (fetched via `git://git.rockbox.org/rockbox`):

| Change | Content |
|--------|---------|
| 8927 | HAL: `bt_hal.h`, `bt_hci.h`, `bt_a2dp.h`, `bt_avrcp.h`, heap/stats, `bt_avrcp.c` |
| 8928 | HCI drivers: `hci-erosqnative.c`, `hci-agptekrocker.c`, `uisimulator/common/hci-sim.c` |
| 8929 | Codecs: SBC, aptX, aptX HD, LDAC |
| 8930 | Output, settings, shared menu (`apps/bluetooth/*`, `apps/menus/bluetooth_menu.c`) |
| 8931 | Bluedroid host stack (`lib/bluedroid/`) |
| 8932 | Zephyr host stack (`lib/zephyr-bt/`, default) |

The series base is ~824 commits newer than the old patch base (`8532749`), so the native port is built **on top of the series**, not backported.

## 2. Stock firmware research (HiByOS)

Source: `extracted/EROS Q （c口）_V2.1_20231209固件/upt_iso/ubifs_files/`

- Init script: `etc/init.d/S40bt_init` → `/usr/bin/bt_init`.
- `bt_init` sequence:
  1. `dbus-daemon --config-file=/etc/dbus-1/system.conf`
  2. `echo 1 > /sys/class/rfkill/rfkill0/state` (BT power on)
  3. BD address from `sa_config bt_addr`; patch `/etc/csr8811.psr` (`&0001 = <mac>`)
  4. `bccmd -t bcsp -d /dev/ttyS0 -b 115200 psload -r /etc/csr8811.psr` (load PSR)
  5. `hciattach -s 115200 ttyS0 any 3000000` (H4 UART @ 3 MHz, creates `hci0`)
  6. `hciconfig hci0 up`; `bccmd -t hci builddef w 1`; `hciconfig hci0 reset`
  7. BlueZ userspace: `bluetoothd`, `bt-agent`, `bt-monitor`, `bt-media`
- `bt_done`: `hciconfig hci0 down`, kill `bt-media`/`hciattach`/`bluetoothd`/`dbus-daemon`, `echo 0 > .../rfkill0/state`.
- Controller: **CSR8811**, transport **UART `/dev/ttyS0`**, H4, init baud 115200 → operational 3000000.
- Kernel: **Linux 3.10.14** (Buildroot 2014.05). `HCI_CHANNEL_USER` (kernel 3.14+) likely unavailable; `HCI_CHANNEL_RAW` or direct UART H4 is the path.

## 3. Implementation

### 3.1 Hosted HCI driver
`firmware/target/hosted/aigo/hci-aigoerosq.c`
- Implements `bt_hci.h`: `bt_hci_open(recv)`, `bt_hci_send(data,len)`, `bt_hci_close()`.
- Opens `/dev/ttyS0` via POSIX termios, raw mode, 3 MHz (`B3000000`), no flow control.
- RX thread frames H4 packets (event `0x04`: len at `buf[2]`; ACL `0x02`: len at `buf[3..4]`) and invokes the stack `recv` callback.
- Modeled on `hci-erosqnative.c` (UART H4) but uses termios instead of the Ingenic UART driver.
- Compiled under `EROS_Q && !SIMULATOR && !BOOTLOADER && HAVE_BLUETOOTH` in `firmware/SOURCES`.

### 3.2 Config
`firmware/export/config/aigoerosq.h`:
```c
#define HAVE_BLUETOOTH
#define HAVE_MULTIMEDIA_KEYS
```

### 3.3 BlueZ detachment
`hosted-bt-init.sh` (repo root):
- rfkill on, PSR load, `hciattach` 3 MHz, `hciconfig hci0 up`.
- Stops BlueZ userspace (`bluetoothd`, `bt-agent`, `bt-monitor`, `bt-media`, `dbus-daemon`).
- `killall hciattach` to release `/dev/ttyS0` for Rockbox.
- Reversible: restore stock `S40bt_init` + reboot.

### 3.4 Stack / menu / audio
All from the upstream series (no bespoke code):
- Zephyr host stack (`lib/zephyr-bt/`), `bt_hal`, codecs, AVRCP.
- Shared menu `apps/menus/bluetooth_menu.c` + core `apps/bluetooth/bt*.c`.
- `bt_pcm_sink` registered in `firmware/pcm.c`; routing via `pcm_switch_sink(PCM_SINK_BLUETOOTH)`.
- Settings keys: `global_settings.bluetooth`, `bluetooth_auto_connect`, `bluetooth_codec`.

## 4. Build

```
mkdir rb-native-build && cd rb-native-build
../rockbox-src/tools/configure --target=245 --type=n
make -j$(nproc)
```
Verified: links `zephyr_bt_enable`, `bt_hal_start`, `bt_pcm_sink`, `bt_hci_open` into `rockbox.erosq`.

## 5. On-device test plan (the real gate)

1. Back up stock `/etc/init.d/S40bt_init`; install `hosted-bt-init.sh` as `S40bt_init` (or run manually).
2. Flash `rb-native-build/rockbox.erosq`.
3. Boot; check `/tmp/bt_init_ok`, `hciconfig -a hci0` before Rockbox takes over (or logs).
4. Open Rockbox → Settings → Bluetooth. Toggle on; pair/connect an A2DP headset.
5. Watch logs: HCI_Reset response, LE/Classic init, A2DP stream start.
6. Audio should route via `bt_pcm_sink` (Zephyr encodes to SBC/aptX/LDAC and sends over HCI — **not** ALSA `rb_bt`).

### Known risks / fallbacks
- **Controller reset on hciattach close**: CSR8811 may lose 3 MHz H4 state when the UART line discipline closes. Symptom: no HCI response after Rockbox opens `/dev/ttyS0`. Fallback: an `HCI_CHANNEL_RAW` socket driver that keeps `hciattach`/`hci0` alive and talks through the kernel HCI layer instead of raw UART.
- **UART not released**: `killall hciattach` may not free `/dev/ttyS0`; verify with `fuser /dev/ttyS0`.
- **PSR/BD address**: `bccmd psload` must succeed; check `/etc/csr8811.psr` and `sa_config bt_addr`.
- **Hosted ALSA volume/standby**: `bt_pcm_sink_volume` / `WANT_SINK_VOLUME_OVERRIDE` and the aigo ALSA `standby` op may need Phase 5 refinement if volume/power behavior is wrong.

## 6. Simulator validation (pre-device)

The series provides `uisimulator/common/hci-sim.c`:
- `--bluetooth=hci0`: passthrough to host controller via `HCI_CHANNEL_USER` (needs Linux + BlueZ headers + CAP_NET_ADMIN).
- `--bluetooth=<socket>`: connect to a virtual controller (SOCK_SEQPACKET).
- no `--bluetooth`: stub controller (init/scan/fail paths only).

This validates the shared menu, settings, stack init, and HCI framing without hardware. The aigo UART driver itself is device-only, but the HCI protocol/stack/UI are shared.

### Simulator validation results (this session)

- Configured agptekrocker native simulator: `../rockbox-src/tools/configure --target=239 --type=s`.
- Build: `make -j4` succeeds; binary `sim-bt-build/rockboxui`.
- Symbols present: `bluetooth_settings_menu`, `bt_hci_open` (sim), `zephyr_bt_enable`, `sim_bluetooth`.
- Headless smoke run: `SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 6 ./rockboxui` starts Rockbox, initializes audio/video, and exits cleanly (missing theme bitmaps in the empty simdisk are harmless). No BT-stack crash with the stub controller.
- Not yet tested: `--bluetooth=hci0` host passthrough (needs a real host controller + `CAP_NET_ADMIN`), and `--bluetooth=<socket>` virtual controller. These exercise real HCI framing and are the next sim step if a virtual BT controller (e.g. `btvirt` from BlueZ) is available.

## 6. Deep check (this session)

- **Framing**: H4 event (`0x04`, len at `buf[2]`) and ACL (`0x02`, len at `buf[3..4]`) assembly verified correct; overflow/desync guard present.
- **Interface**: `bt_hci.h` matches the Zephyr glue (`rockbox_side.c`: `driver_open` → `bt_hci_open`, `driver_send` → `bt_hci_send`, `driver_close` → `bt_hci_close`).
- **Baud**: `B3000000` is defined in the MIPS toolchain (`0010015`), so 3 MHz termios applies.
- **Fork-free detach**: `system("killall …")` (which could deadlock in a multithreaded process) replaced with `/proc/<pid>/comm` scan + `kill()`.
- **Logging**: `/mnt/sd_0/.rockbox/bt_native.log` (fallbacks `/.rockbox/`, `/tmp`), `fsync`+`sync` per line, mutex-protected; records detach PIDs, open errors, and hex of every HCI TX/RX packet.
- **Build**: clean (no warnings); links `zephyr_bt_enable`, `bt_hal_start`, `bt_pcm_sink`, `bt_hci_open`.
- **Simulator**: `rockboxui` built with the series (target 239, `--type=s`); headless smoke run starts and exits cleanly with the stub controller. Real HCI framing via `--bluetooth=hci0`/`--bluetooth=<socket>` needs a host controller / virtual controller (not available here).

## 7. On-device runbook (final)

1. **Safety:** BT is `off` in `.rockbox/config.cfg` (backed up) — the device boots normally, no auto-start.
2. **Binary on SD:** `.rockbox/rockbox.erosq` MD5 `52419469cbb7f2acd655efc742908a67` (native-bt-port `b530a29f`).
3. Eject SD, boot, go to **Settings → Bluetooth → On**. Wait ~15 s.
4. Pair/connect a headset, play music.
5. Power off, reinsert SD, send back `.rockbox/bt_native.log`.
6. If it boot-loops: restore `backup_rockbox/rockbox.erosq.old-20261228-080358` and set `bluetooth: off` in `config.cfg`.

## 8. Commits

- `native-bt-port`: `b530a29f` fork-free detach + robust logging; `38ea3452` detach at open; `be095a11` RX wake on close; `3fb1e6b4` enable native stack.
- `master`: legacy BlueZ/ALSA fallback (`30f6a67c`, `c4b115b3`, `a4fd30ea`).
- outer repo: `6a8dd1b` (docs + init script), `9f03cef` (init script).

## 9. Deep test results (this session)

### Stack-size root cause confirmed

The sigaltstack context-switching used by hosted (sigaltstack) builds needs
more stack than the 2 KB (`0x800`) configured for native (assembly-thread)
targets. With 2 KB the workqueue thread's `make_context()` segfaulted during
init, preventing BT from ever starting (and producing no `bt_native.log`).

Increasing `CONFIG_BT_TX_PROCESSOR_STACK_SIZE` to `0x2000` (8 KB, matching
`glue_stack`) fixed the segfault. Verified on the agptekrocker native
simulator: BT now connects to a virtual controller (SOCK_SEQPACKET) and
reaches `bt_enable` (fails only because the stub controller is non-LE
capable — `zbt E Non-LE capable controller detected`).

### Current deployed binary

- `.rockbox/rockbox.erosq` MD5 `02d308fd0a488fcc775794e67903f4b0`
  (native-bt-port `f6a239e6`): stack fix + fork-free detach + raw-socket
  HCI transport + persistent file logging + 500 ms workqueue timeout +
  deferred auto-enable.
- Config: `bluetooth: off` (safe boot).
- Old BlueZ/ALSA build preserved on `master` (`rb-build/rockbox.erosq`).

### On-device test instructions (final)

1. Eject SD, boot — should start normally (BT off).
2. **Settings → Bluetooth → On** — wait ~15 s. With the stack-size fix,
   `bt_hci_open` should now be reached and the controller initialized.
3. Pair/connect a headset, play music.
4. Power off, reinsert SD, send `.rockbox/bt_native.log`.

The log now records the full HCI trail (detach → raw-socket/UART open →
TX/RX packets) and the transport used.

### Rollback

Restore `backup_rockbox/rockbox.erosq.old-20261228-080358` and set
`bluetooth: off` in `config.cfg`.

## Native stack reaches A2DP audio: HCISETRAW + logging fix

### Kernel raw-mode passthrough (`HCISETRAW`)

Linux 3.10 has no `HCI_CHANNEL_USER`, so a raw HCI socket on hci0 leaves the
kernel HCI core processing the same connection: it answered L2CAP on its own
and its extra ACL packets corrupted Zephyr's Number-of-Completed-Packets
accounting (`hci_core.c:837` assert). The kernel-3.10 equivalent of USER
channel is `ioctl(HCISETRAW, 1)` (verified in `net/bluetooth/hci_sock.c`):

- `hci_rx_work` still copies every event/ACL to raw sockets (promisc) and
  then drops them without processing when `HCI_RAW` is set;
- `hci_sock_sendmsg` queues our commands/ACL on `hdev->raw_q` straight to
  `hci_send_frame` → hciattach UART.

So hciattach stays alive (working UART/baud/PSR untouched) and acts like the
simulator's `hci-sim.c` passthrough. Direct-UART attempts returned no
response even after `TIOCSETD(N_TTY)` (writes then returned 4), so the raw
socket in raw mode is the working transport.

### Why the audio stuttered (bitpool collapsing to 14)

Log analysis of a successful connection showed the SBC encoder produced
audio at ~real time (RTP timestamps advanced ~0.95x wall clock), but only
~13 media packets/s reached the controller (needed ~69/s at 44.1 kHz, 5
frames/packet). ~75% of packets were dropped by `bt_hal_packet_send`
(`a2d_q_drops`) and the dynamic bitpool stepped 53 → 41 → 29 → 17 → 14
(floor = ~115 kbps) because `media_queued` backed up.

Root cause: diagnostic logging in the streaming hot path.
- `bt_diag_log()` (lib/zephyr-bt/port/kernel.c) opened/appended/closed the
  file and called `sync()` on **every call**, and was called for every Zephyr
  work item (`work_thread` wake/run/done).
- `bt_logf()` (hci-aigoerosq.c) did `fsync()` on **every HCI log line**
  (2+ lines per ACL packet).

On the SD card each `sync()`/`fsync()` blocks the cooperative scheduler for
tens of ms. Removed: per-call `sync()` from `bt_diag_log` (and the hot-path
work_thread instrumentation), per-line `fsync()` from `bt_logf` (kept
`fflush`). `fsync`/`sync` remain only on log open/close.

### Current deployed binary

- `.rockbox/rockbox.erosq` MD5 `70b72959c9c536b45095104369777b0b`
  (native-bt-port `HEAD` after the logging fix).
- Config: `bluetooth: off` (safe boot).
- Old BlueZ/ALSA build preserved on `master` (`rb-build/rockbox.erosq`).

### Screen on/off audio stall (investigating)

With the logging fixed, A2DP plays continuously (bitpool holds 53; commit
`25adfe72`). Toggling the screen on/off still causes ~1 s audio glitches.

The HCI log shows the **host** stalling (e.g. 253 ms between a
Number-of-Completed-Packets event and the next TX; clusters of 200-800 ms
gaps), so the cooperative scheduler is blocked, not the link. Suspect:
a blocking syscall in the screen path on this port — `lcd_enable()`
(`ioctl FB_BLANK_UNBLANK / FB_BLANK_POWERDOWN`, memset+redraw) and
`backlight_hw_on/off()` (sysfs writes to `/sys/class/graphics/fb0/blank`
and the brightness file).

Instrumented (`f40adac3`): `lcd-linuxfb.c` and `backlight-unix.c` now log
`perf: ... took N us` to `zephyr_debug.log` around those calls.

### Screen on/off audio stall — root cause and fix

Measured with `f40adac3` instrumentation (`zephyr_debug.log`):

| call | time |
|---|---|
| `FB_BLANK_UNBLANK` / `FB_BLANK_POWERDOWN` | 17-37 us |
| `lcd_off` memset+redraw | 10-15 ms |
| `sysfs bl_power <- 0/1` | 0.1-3 ms |
| `sysfs brightness <- N` (pwm-backlight) | **2-50 ms**, ~50 times per fade |

The HiBy Linux backlight driver's sysfs brightness store is slow. Rockbox's
software fading (`CONFIG_BACKLIGHT_FADING = BACKLIGHT_FADING_SW_SETTING`,
`BRIGHTNESS_STEP 5`, `FADE_DELAY 20 ms`) writes ~50 brightness steps on
every screen on/off; each blocks the cooperative scheduler for 2-50 ms,
stalling audio for ~2 s.

Fix (`d1867b59`): `HAVE_ASYNC_BACKLIGHT_BRIGHTNESS` (aigoerosq.h) makes
`backlight_hw_brightness()` hand the latest value to a detached pthread that
does the sysfs write (values coalesce; the fade is preserved). Falls back to
a synchronous write if `pthread_create` fails. `bl_power` stays synchronous.

Binary: MD5 `e265012cbaee4cfa2a686d6327ba7ed5`.

### Screen on/off stall, second attempt (async brightness)

The async brightness worker (`d1867b59`) did run (perf showed writes 6-80 ms
on the pthread), yet audio still stalled at fade time. The perf
instrumentation itself was calling `bt_diag_log()` (fopen/fprintf/fclose on
the SD card) from the worker thread every fade step, contending with the
main thread's bt_native.log writes on the same filesystem.

Commit `e380afd7` removes the perf instrumentation (`lcd-linuxfb.c` back to
original, `backlight-unix.c` plain) and keeps only the async brightness
write (`HAVE_ASYNC_BACKLIGHT_BRIGHTNESS` in aigoerosq.h). Binary MD5
`429b337f55cc7537a7256e45e833daa0`.

### Screen stall: verifying the async writer

The fade is kept (disabling it is only a last resort, not the fix). Next
build (`HEAD` after e380afd7) logs `pthread_create` result once at the first
brightness write, so we can confirm the worker thread exists when screen
toggles are tested. Binary MD5 `d1bf02fdf5849c521a57242c7f0caf4b`.

### SD card dirty bit: playlist control file error

"Error accessing playlist control file" / can't play music / no logs: the FAT
dirty bit was set. A host-side (udisks) vfat mount sets the dirty bit; if
the card is pulled while mounted, the device kernel mounts the volume
read-only and every write fails (`.playlist_control` O_CREAT/O_TRUNC, log
files, settings).

Fix: `fsck.vfat -a /dev/mmcblk0p1` before mounting, and always cleanly
unmount after deploying (`udisksctl unmount` / `deploy_and_fix.sh` does it).

### Screen stall: TX timing instrumentation

Proof the async writer exists: `backlight: async brightness writer
pthread_create -> 0 (ok)`, yet two screen-toggle windows (32.5 s, 50.5 s)
still show main-thread stalls (T->TX-done 15-57 ms, bitpool 53 -> 14).

Now the TX path measures and logs the duration of the log write vs the
socket write: `TX done (N/N) log=<us> w=<us>`. Binary MD5
`1bf5f6633865a67099053d285d9b06aa`.

### Screen stall: the HCI socket write() blocks, not the logging

Instrumentation result: during a fade the log write stays ~120-180 us but the
HCI raw-socket write blocks 14-46 ms (normal ~270 us); then the bitpool
collapses (53 -> 14 at 136.9-139.5) and recovers over ~20 s. The kernel's
related clear log shows the controller still completes packets (slowly).

`write()` on the HCI socket can sleep in `sock_alloc_send_skb` waiting for
`sk_wmem` space (`sk_sndbuf - sk_wmem_alloc`), so next build logs SO_SNDBUF
at open and TIOCOUTQ per TX (`q=...`). Binary MD5
`3a443d7e066df68aa73d39af3613817e`.

### Published artifacts

- Branch `native-bt-port` in the local rockbox-src checkout, exported here as
  `native_bt_port.patch` (diff vs gerrit series tip `ch8932`), 10 files,
  +899/-10.
- GitHub issue opened for the remaining screen on/off stall (backlight fade ->
  scheduler starvation).
