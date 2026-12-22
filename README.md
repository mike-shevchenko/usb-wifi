# ESP32-S3 USB Wi-Fi Drive

<img src="release-screenshots.png" alt="Boot, main, menu, and help screens in device outlines">

Firmware for the Waveshare ESP32-S3-LCD-1.47 board. It presents an internal-flash or microSD FAT volume as a standard USB mass-storage device and provides WebDAV file access over Wi-Fi. It is intended for computers, Gotek floppy emulators, and remote file-update automation.

The USB implementation is derived from [Espressif's TinyUSB mass-storage example](https://github.com/espressif/esp-idf/tree/v5.3/examples/peripherals/usb/device/tusb_msc). Board pins and display selection follow the [Waveshare board documentation](https://www.waveshare.com/wiki/ESP32-S3-LCD-1.47). The display is the onboard 172x320 ST7789 LCD.

## Quick start on Windows

- To flash a new device, download [`esptool.exe`](https://github.com/mike-shevchenko/usb-wifi/releases/download/1.2/esptool.exe) and [`usb-wifi-drive-1.2.bin`](https://github.com/mike-shevchenko/usb-wifi/releases/download/1.2/usb-wifi-drive-1.2.bin). Connect the board in bootloader mode (hold **BOOT**, tap **RESET**, then release **BOOT**), replace `COM5` with its port, and run this command in the download directory:
  ```cmd
  esptool.exe --chip esp32s3 --port COM5 --baud 460800 write_flash 0x0 usb-wifi-drive-1.2.bin
  ```
- Plug in the device.
- Connect to its Wi-Fi Access Point using the name and password shown on the screen.
- Open `<device_ip>/-config` in a browser. Enter your Wi-Fi credentials and click **Save configuration**, then **Restart now**.
- After restart, check the screen for the device's IP address.
- In cmd as Administrator, run `net start WebClient`.
- To upload or download files, type `<device_ip>` in the address bar of a browser or any folder.
- To control USB attachment:
  - Open `<device_ip>/-wifi` to switch from USB Mass Storage to Wi-Fi file access.
  - Open `<device_ip>/-usb` to switch from Wi-Fi file access to USB Mass Storage.

## Design

The same FAT volume must never be modified by the USB host and ESP32 at the same time. The firmware therefore has two persistent storage modes:

- **Wi-Fi file-access mode (WebDAV)**: the ESP32 mounts the volume, USB mass storage is disconnected, and Windows/Linux can read and write files over the network.
- **USB mode**: the USB host owns the volume, WebDAV file operations return HTTP 503, and a computer or Gotek sees a normal 512-byte-sector USB drive.

Wi-Fi, the configuration page, status, and remote control remain available in both modes. Mode changes use a short restart, which gives the USB host a clean detach/attach sequence and prevents shared FAT state. No physical interaction is needed after the initial flash and Wi-Fi setup.

Wear-leveling reads and writes are split at 4 KB virtual-page boundaries because adjacent logical pages are not necessarily contiguous in physical flash. This also fixes the unaligned cross-page handling missing from the ESP-IDF 5.3 implementation. USB writes use a bounded 4 MB PSRAM FIFO of 8192 owned sectors. Queue data and metadata are allocated from PSRAM only in USB mode. Reads return the newest queued sector when present, while other reads retain medium consistency through a lock shared with the flusher. SD reads issue one card block at a time; SD flush batches use an aligned internal DMA buffer without a WL erase. Only consecutive writes to the same LBA coalesce, preserving strict FIFO order. Flushing starts after one second of host inactivity; each flush processes the oldest consecutive run within one 4 KB page, using a single erase/write for full aligned internal-flash pages and partial runs. A failed batch retains every entry for an ordered retry. Cache sync, eject, application mount, mode change, and re-plug force a drain. A full queue applies bounded backpressure, and medium failures are reported on a subsequent command. If PSRAM initialization fails, the firmware falls back to synchronous writes with direct error reporting.

The `metrics` object in `/-control` contains cumulative `[count, max_us, total_us]` arrays for `usb_read`, `usb_write`, `fat_read`, `fat_write`, `fat_lock`, `sd_read`, `sd_write`, `wl_read`, `wl_write`, and `wl_erase`. They measure callback, card transaction, or lock duration since application start and allow READ10/WRITE10, FatFS, SDMMC, lock, and wear-leveling latency to be compared without a serial console. The `write_queue` array contains `[count, high_water, flushed, errors, last_error, batches, full_pages, full_events]`; `flushed` remains a sector count for compatibility, and `full_events` counts transitions into a completely full queue. The `queue_read_lock` array contains the standard `[count, max_us, total_us]` timing for reads waiting on the medium lock shared with flushes. `usb_idle_ms` is `null` before the first USB read or write after boot, then reports wrap-safe milliseconds since the most recent READ10 or WRITE10. `usb_write_idle_ms` is independent and reports only WRITE10 activity, allowing continuous Gotek READ10 traffic to coexist with write-idle detection. A polling session must still use the explicit `flush` or `wifi` barrier for persistence; write-idle alone does not mean queued sectors have reached the medium.

Storage options:

- Internal flash: approximately 13 MB before wear-leveling and FAT overhead, automatically formatted as FAT16 on first use only if no valid filesystem exists.
- microSD: selected automatically when present, or explicitly through the configuration page. SDMMC uses the board's 4-wire interface. Existing SD media is never formatted automatically.
- FAT16 or FAT32: selectable for an explicitly confirmed format. Automatic selection uses FAT16 for internal flash and FAT32 for microSD. FAT32 needs enough capacity; use FAT16 for the small internal volume.
- Both filesystems use 512-byte logical sectors, two FAT copies, long filenames, and a superfloppy layout without an MBR partition.

[FlashFloppy's setup guide specifies FAT32](https://github.com/keirf/flashfloppy/wiki/Initial-Setup) for conventional USB sticks, but the Gotek used during development successfully loaded an HFE image from this firmware's internal FAT16 volume. FAT16 is therefore valid for compatible Gotek setups; FAT32 microSD remains the recommended choice for the widest compatibility.

## Build and flash

Requirements: ESP-IDF 5.3, its ESP32-S3 toolchain, and the Waveshare ESP32-S3-LCD-1.47 with 16 MB flash. The component manager downloads Espressif's `esp_tinyusb` dependency during the first build.

On Windows, use the ESP-IDF 5.3 Command Prompt because ESP-IDF's Windows environment does not support MSYS directly:

```bat
cd /d C:\github\public\usb-wifi
idf.py set-target esp32s3
idf.py build
idf.py -p COM5 flash
```

Replace `COM5` with the device's bootloader port. If automatic entry into the bootloader fails, hold BOOT, press and release RESET, then release BOOT and retry. Do not run the serial monitor as a USB CDC console: the running firmware uses USB exclusively for mass storage.

On Linux:

```bash
. "$HOME/esp/esp-idf/export.sh"
cd /path/to/usb-wifi/
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyACM0 flash
```

The flash map contains two 1.5 MB OTA application slots and an 8 KB OTA selection partition. The internal storage partition remains at offset `0x310000` with size `0xCF0000` bytes. Do not use a partition table for a different flash size without adjusting `partitions.csv`.

## Display font generation

The default `USB_WIFI_LARGE_FONT` display uses the ZX Cyr 6x8 font at 4x scale in landscape orientation, with a centered grid of 13 columns and 5 rows. Its byte encoding follows FlashFloppy's reduced Cyrillic set: ASCII at `0x20-0x7E`, 64 Russian letters in KOI8-R order at `0xC0-0xFF`, and a hollow-square fallback at `0x7F`. Each glyph is eight uncompressed row bytes. The main screen colors `USB` bright yellow and `WIFI` light gray when plugged in, reverses them when ejected, and keeps the hyphen bright white. It also shows storage parameters, network state, and IP or error. Short BOOT opens MENU; BOOT hold changes the drive state. MENU uses short presses to cycle through RETURN, SET UP AP, the state action, and HELP, with a hold to activate. HELP shows Windows WebClient, Explorer, and browser instructions. Transient screens carry a bright-red KOI8-R museum banner. Leaving explicit AP SETUP restarts in station mode. The legacy portrait layout remains available by disabling `USB_WIFI_LARGE_FONT`.

The backlight uses 20 kHz hardware PWM at 50% duty to reduce its average power consumption.

MENU also shows a version-2-L QR code using 3x3-pixel modules. It encodes `HTTP://MUSEUM.COMPUTER/RE/USB-WIFI` in uppercase alphanumeric mode; the lowercase byte form would not fit version 2. Regenerate its packed C data from the editable 33x33 PNG with:

```bash
python tools/mk_project_qr.py fonts/project-qr.png main/project_qr.c
```

Regenerate the editable KOI8-R PNG from the retro-tools source, then regenerate the C table:

```bash
python tools/mk_zx_font.py prepare "/path/to/ZX Cyr 6x8px.ttf.files" \
    fonts/zx-cyr-6x8-koi8.png
python tools/mk_zx_font.py generate fonts/zx-cyr-6x8-koi8.png main/zx_font.c
```

The generator uses only the Python standard library. Edit the 32-by-8-cell PNG to change glyphs; the generate step validates all assigned cells and rejects unexpected unassigned ink.

## Initial Wi-Fi setup

1. Power the device. With no saved station credentials, or after requesting Setup AP, it starts the WPA2-protected AP `USB-WIFI-####` with password `usbwifi123`. The four decimal digits are stable for each device, derived from its factory MAC address.
2. Connect the computer to that AP and open `http://192.168.4.1/-config`.
3. Enter the common Wi-Fi SSID and password, select the storage medium, and save.
4. Click **Restart now** on the confirmation page. No RESET press is required.
5. The device joins the common network, so the computer can keep using its normal Wi-Fi internet connection. The display and `http://usb-wifi.local/-control` show the assigned IP address. mDNS availability depends on the host and network; the numeric address is the reliable option.

If station connection fails repeatedly, the device opens the setup AP while continuing to retry the saved station. The AP base name and password can be changed at build time under `idf.py menuconfig` in **USB Wi-Fi Drive**; the four-decimal suffix is appended automatically. Station credentials are stored in NVS, not in the source tree.

The second physical button is RESET. In the landscape UI, short BOOT opens MENU and a one-second BOOT hold changes the drive state; MENU uses short presses to cycle and a hold to activate. In the legacy UI, short BOOT switches USB and Wi-Fi file-access modes and holding BOOT for three seconds restarts into setup AP mode. All of these operations also have remote equivalents.

## Windows Explorer

In Wi-Fi file-access mode, use one of these forms in Explorer's address bar or **Map network drive**:

```text
http://192.168.1.50/
\\192.168.1.50\DavWWWRoot
http://usb-wifi.local/
```

Replace the example address with the displayed address. The Windows WebClient service must be available, as it is for any native Windows WebDAV folder. No custom driver or host script is used.

If the guest subnet overlaps a VPN route, add a nonpersistent host route through Keenetic. For the configured example, this PC is `192.168.1.70`, Keenetic is `192.168.1.1`, and the drive is `10.1.30.125`:

```bat
route add 10.1.30.125 mask 255.255.255.255 192.168.1.1 metric 1
```

Run this from an elevated Windows command prompt. It affects only the drive address and disappears after reboot. Remove it immediately with `route delete 10.1.30.125` if needed.

The configured Keenetic also reserves `10.1.30.125` for the drive. Its `USB-WIFI-PC` ACL on the home `Bridge0` interface permits only TCP port 80 from `192.168.1.70` to `10.1.30.125`; other guest access remains restricted. If the PC receives a different address, update this ACL as well as the host route.

## Linux

GNOME/GVFS and compatible file managers accept:

```text
dav://192.168.1.50/
```

From an MSYS2, Linux, or similar shell:

```bash
gio mount "dav://192.168.1.50/"
curl -X PROPFIND -H "Depth: 1" "http://192.168.1.50/"
curl -T DSKA0000.IMG "http://192.168.1.50/DSKA0000.IMG"
curl "http://192.168.1.50/DSKA0000.IMG" -o downloaded.img
```

`davfs2` can also mount the same HTTP URL. Nested directories, file upload/download, create-directory, delete, rename/move, file copy, and basic lock requests are supported. Recursive directory copy/delete is left to the client.

## Remote updates and logical USB re-plugging

Status is JSON:

```bash
curl "http://192.168.1.50/-control"
```

Control requests use a form-encoded `action` field:

```bash
# Disconnect USB and give the filesystem to WebDAV.
curl -d action=wifi "http://192.168.1.50/-control"

# Upload or modify disk images after the device reconnects.
curl -T DSKA0000.IMG "http://192.168.1.50/DSKA0000.IMG"

# Detach WebDAV and enumerate as a new USB drive on the Gotek or PC.
curl -d action=usb "http://192.168.1.50/-control"

# After WRITE10 activity stops, persist queued writes without changing USB mode.
# Returns 200 only after the queue is empty, or 500 without changing mode on failure.
curl -d action=flush "http://192.168.1.50/-control"

# Disconnect USB for one second and reconnect without restarting the ESP32.
# Available only with ready storage in USB mode; persistent settings are unchanged.
curl -d action=replug "http://192.168.1.50/-control"

# Restart without changing mode, for example after saving Wi-Fi settings.
curl -d action=restart "http://192.168.1.50/-control"
```

For manual browser use without scripting, open `/-wifi` to flush and restart into Wi-Fi file-access mode, or `/-usb` to restart into USB Mass Storage mode. These GET shortcuts return a small HTML confirmation with a status link. If the requested mode is already active, they report it without restarting. The root paths `-wifi` and `-usb` are reserved and cannot be used as WebDAV filenames. The POST API remains preferable for automation. Configuration, control, manual actions, and OTA share the single-hyphen endpoint prefix; older mode names and aliases are not retained.

A successful mode change returns HTTP 202. The `wifi`, `usb`, and `restart` actions restart one second later; `replug` instead keeps the firmware and Wi-Fi connection running, disconnects USB for one second, and reconnects it. During re-plugging, `/-control` reports `replug_pending: true`. Automation should poll `/-control` until the requested operation finishes and, after a mode change, the new mode and IP address are available. A typical AI workflow is `wifi`, wait, upload and verify files, `usb`, wait, then use the Gotek. Switching away from USB pauses new queued writes and performs a forced drain before saving the mode and restarting; HTTP 202 is emitted only after that drain succeeds, while HTTP 500 leaves USB mode active. Issue `wifi` only after the Gotek or computer has stopped writing, and eject a computer volume first when possible. The `flush` action provides the same persistence barrier without a restart and returns HTTP 200 after a clean drain. Continuous READ10 traffic does not prevent either explicit drain. The current `replug` action does not ask a Gotek to flush its cached writes; use it only while the attached host is idle.

`tools/autonomous_cycle.py` uses only the Python standard library. It polls mode readiness, distinguishes stable WRITE10 inactivity from a completed drain, and verifies SHA-256 readbacks:

```bash
python tools/autonomous_cycle.py --url http://192.168.1.50 upload image.hfe
python tools/autonomous_cycle.py --url http://192.168.1.50 mode usb
python tools/autonomous_cycle.py --url http://192.168.1.50 host-io
python tools/autonomous_cycle.py --url http://192.168.1.50 write-idle
python tools/autonomous_cycle.py --url http://192.168.1.50 mode wifi
python tools/autonomous_cycle.py --url http://192.168.1.50 verify image.hfe
python tools/autonomous_cycle.py --url http://192.168.1.50 mode usb
python tools/autonomous_cycle.py --url http://192.168.1.50 host-io
```

Use `flush` instead of `mode wifi` when persistence must be checked while remaining attached to the USB host. `write-idle` requires at least one observed WRITE10 and never treats continuous READ10 activity as write activity. For consecutive workloads, `write-idle --after COUNT` waits until the WRITE10 counter exceeds the previous workload's count before evaluating idle.

The re-plug request starts a dedicated FreeRTOS task so that the HTTP response can complete before USB changes state. After a 100 ms delay, `storage_replug()` pauses new queued writes and performs a forced drain, then calls TinyUSB `tud_disconnect()`, waits 1000 ms, and calls `tud_connect()`. `replug_pending` remains true during the entire drain/disconnect/reconnect operation, so a large queue can keep it true for much longer than one second. The HTTP 202 response means accepted, not completed; automation must wait for `replug_pending: false` and check queue errors. It does not unmount or format storage, restart the ESP32, reinstall the USB driver, or change the persistent USB/Wi-Fi mode. The response is `202 {"status":"replugging","disconnect_ms":1000}`. Requests made outside USB mode or without ready storage return HTTP 409; an overlapping restart, mode change, or re-plug also returns HTTP 409. A TinyUSB failure is recorded in the device log because the HTTP response has already been sent.

This was verified on the Waveshare board with its internal FAT16 volume attached to Windows. During two controlled requests, Windows observed the USB device disappear and return, `replug_pending` changed from `true` to `false`, and the network API remained available without a restart. The FAT volume then reappeared with the same drive letter and healthy status.

## Firmware OTA updates

After the OTA-enabled partition table has been flashed through the bootloader once, subsequent application updates can be uploaded in Wi-Fi file-access mode:

```bash
curl --data-binary "@build/usb_wifi_drive.bin" "http://192.168.1.50/-update"
```

The request must use POST with a known Content-Length. Firmware streams directly into the inactive OTA slot; it is not stored on the FAT volume. Images larger than the target slot are rejected, and ESP-IDF validates the completed image before the boot selection changes. A successful upload returns HTTP 202 and restarts one second later. Poll `/-control` after reconnecting and inspect `firmware.running`, `firmware.version`, and the other firmware status fields.

The first wired flash installs `ota_data_initial.bin` along with the bootloader, partition table, and application. It leaves the storage partition unchanged. Later updates require no BOOT or RESET interaction. A newly booted application is marked valid only after storage initialization succeeds and either the station connects or the setup AP becomes available. Until that self-test passes, a reset or power loss makes the bootloader roll back to the previous working application. The ROM bootloader remains available for wired recovery.

Firmware updates are accepted only in Wi-Fi file-access mode so that OTA flash writes cannot interfere with an active Gotek or USB host. OTA, restart, mode-change, and re-plug operations reject overlapping requests.

## Formatting

Open `/-config`, select the medium and FAT type, enable **Format during restart**, type `ERASE`, save, and restart remotely. The request remains pending across restarts until formatting and mounting succeed. Formatting destroys all data on the selected medium. Changing the FAT selection alone does not reformat an existing valid volume.

If storage initialization fails, Wi-Fi configuration and remote control still start. WebDAV returns the storage error, allowing recovery without USB access.

## Hardware validation

The Waveshare board with internal FAT16 storage passed 12 WebDAV upload/readback iterations of 2 MB each, totaling 25,165,824 verified bytes. The previous unaligned WL path failed on the second iteration with erased 512-byte sectors; the corrected path completed the same deterministic sequence without differences.

Native Windows USB testing passed four write/re-plug/readback cycles of 2 MB each, totaling 8,388,608 verified bytes. With a 512-byte MSC buffer, each 2 MB write took about 141 seconds and maximum WRITE10 latency was 599 ms. With the 8 KB buffer, the same writes took about 29 seconds and maximum WRITE10 latency was 169 ms. All optimized cycles passed readback comparison.

OTA was verified in both directions: `ota_0` to `ota_1` and back to `ota_0`. Both updates restarted remotely, rejoined the network, preserved the FAT volume, and reported the expected running slot and firmware version.

Firmware 0.3.0 passed the AT32F435 Gotek/Agat self-copy workload that previously failed. All 35 tracks and 560 sectors decoded, the resulting DSK matched the known-good reference with SHA-256 `995c559bd76e17512019a38d90e2c3ca2c2a78d6c03fa22c5f87ad977d0e6c41`, and FFLOG contained no RDATA underrun. Maximum WRITE10 callback time fell from 110155 us to 180 us. The write queue reached 4038 entries without overflow, drained fully before readback, and reported no errors.

Firmware 0.3.2 passed the same AT32F435 self-copy with identical decoded data and no RDATA underrun. Ordered 4 KB batching reduced WL erase calls from 4070 to 1141 and total erase time from 145.982 seconds to 35.973 seconds: 3.56 times fewer calls and 4.06 times less time. The run recorded 4051 flushed sectors in 1141 batches, including 186 full pages, with queue high-water 4021 and no errors. Remaining partial batches reflect interleaved FAT/log/data writes and page boundaries; nonconsecutive writes are not reordered to increase batch size.

Firmware 0.3.3 passed the AT32F435 workload on the 2 GB uSD card with all 560 sectors correct, the same reference DSK hash, and no RDATA underrun. The previous synchronous SD run failed 12 sectors and had WRITE10 callbacks up to 132917 us; queued SD writes reduced that callback maximum to 607 us. Slow card operations remained behind the queue: 1119 SD write batches totaled 19.641 seconds. The queue reached 3978 entries, drained fully, and reported no errors. A separate-file WebDAV stress test also verified 16777216 bytes on the card without differences.

Firmware 1.0.1 expanded the queue to 8192 sectors and moved both queue data and metadata to PSRAM, preserving 103577 bytes of static DIRAM for Wi-Fi file-access mode. Repeated OTA boot and a separate 2 MB WebDAV upload/readback passed. In the AT32F415 no-cache FlashFloppy workload, the queue reached 4776 entries with no full events, pre-drain read-lock maximum was 10 us, and FFLOG contained no RDATA underrun. A forced Wi-Fi transition flushed all 4776 sectors in 1486 batches with zero errors. The AT415 HFE still had sector errors, but the same AT415 FlashFloppy workload failed independently on JetFlash without RDATA underrun, isolating the remaining defect to the FlashFloppy/no-cache/HFE side rather than usb-wifi.

Firmware 1.0.2 adds write-specific idle metrics and an explicit flush barrier. Eight internal-flash and five uSD Wi-Fi-USB-Wi-Fi cycles each waited for actual Gotek storage I/O, detected stable WRITE10 inactivity despite continuing READ10 traffic, drained pending sectors, and verified the same 4 MB file after every cycle. The file SHA-256 remained `2f3cfd06871d69454e821a0411cef06cfdbf051b4a0de4fb108cb458a433a97a`; all queue error counters stayed zero. One deliberately early flush check detected new host writes arriving after the barrier, and the corrected write-idle-first sequence passed. A production-queue copy reached 4219 pending sectors and drained without errors after power-on enumeration succeeded. A temporary 512-sector build then exercised the same saturation/backpressure path with 13 full events, 3949 WRITE10 callbacks, and 4375 flushed sectors with zero queue errors. The final three sectors drained through the Wi-Fi barrier, the control-file hash remained unchanged, and production 1.0.2 was restored in Wi-Fi file-access mode.

Firmware 1.1 replaces the header's PLUG/EJCT text with state-colored USB-WIFI text and uses WIFI/USB naming for menu, POST, JSON, browser, and Python controls. The old `network` action returns HTTP 400, and the old browser shortcuts return HTTP 404. New `/-usb` and `/-wifi` browser actions completed a real Gotek USB/Wi-Fi cycle, after which the 4 MB control file retained its expected SHA-256.

Firmware 1.2 replaces the withdrawn 1.1 release and aligns the active-mode terminology in this document. Storage and control behavior is otherwise unchanged. ESP-IDF build and merged-image generation passed for 1.2.

## Security and limitations

The server uses plain HTTP without application authentication. Use a trusted LAN and change the default setup-AP password before deploying it. Anyone able to reach the device can modify files, install firmware, request formatting through the confirmation field, and switch USB modes. NVS credentials are not encrypted by this application.

The ESP32-S3 USB peripheral is full-speed, not high-speed. Internal-flash writes are slow and consume flash erase cycles despite wear leveling; use microSD for frequent or large updates. The Espressif development USB VID/PID is suitable for this prototype, not for a commercial product.
