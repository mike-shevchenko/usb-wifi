# USB Wi-Fi Drive 1.2

Version 1.2 replaces the withdrawn 1.1 release and corrects the active-mode terminology in the README. Storage and control behavior is otherwise unchanged. This release improves Gotek write reliability and makes remote storage experiments deterministic, in addition to refining the display and control terminology.

## Screenshots

![Boot, main, menu, and help screens in physical device outlines](https://github.com/mike-shevchenko/usb-wifi/releases/download/1.2/release-screenshots.png)

## Core storage and reliability

- Expanded the asynchronous USB write queue from 4096 to 8192 owned sectors, providing a 4 MB FIFO in PSRAM. Queue data and metadata are allocated from PSRAM only in USB mode, preserving Wi-Fi-mode internal RAM usage.
- Added the `full_events` queue-saturation counter and `queue_read_lock` latency metrics.
- Added `usb_write_idle_ms` to detect stable WRITE10 inactivity even while the USB host continues issuing READ10 requests.
- Added the explicit `flush` control action. It returns HTTP 200 only after a clean drain and reports HTTP 500 on failure without changing the USB/Wi-Fi mode.
- Made Wi-Fi transitions a persistence barrier: queued writes are drained before the mode is saved and the device restarts. Continuous READ10 traffic no longer prevents either an explicit flush or a Wi-Fi transition from draining the queue.

## Autonomous operation

- Added `tools/autonomous_cycle.py`, a standard-library Python tool for file upload, USB/Wi-Fi mode changes, host-I/O detection, write-idle detection, explicit draining, and SHA-256 readback verification.
- Added write-idle polling that can wait for a new workload by requiring the WRITE10 counter to exceed a previous count.
- Documented the distinction between host write inactivity and completed persistence. Automation can now wait for actual storage activity, drain pending sectors, verify the exact bytes written, and return the same medium to USB without physical interaction.

## Display and control interface

- Replaced the separate `PLUG`/`EJCT` header text with a state-colored `USB-WIFI` title: the active side is yellow, the inactive side is light gray, and the hyphen remains white.
- Renamed the menu actions to `TO WIFI` and `TO USB`.
- Unified control actions and reported modes as `wifi` and `usb`.
- Added browser shortcuts `/-wifi` and `/-usb`.
- Removed the old `network` action and the old `/-eject` and `/-plug-in` browser aliases. Clients must use the new names.
- Added `lilygo.md` with an assessment of porting the firmware to the similar LILYGO board.

## Hardware validation

- Passed eight internal-flash and five uSD Wi-Fi-USB-Wi-Fi cycles, including actual Gotek storage I/O, write-idle detection, pending-write drains, and byte-exact 4 MB file verification after every cycle. Queue error counters remained zero.
- A production-queue Gotek copy reached 4219 pending sectors and drained without errors after successful power-on enumeration.
- A deliberate saturation test with a temporary 512-sector queue exercised backpressure through 13 full events and flushed 4375 sectors with zero queue errors.
- Verified the final 1.1 browser and POST controls through a real USB-to-Wi-Fi cycle, including OTA operation and unchanged control-file contents.
- ESP-IDF build and merged-image generation passed for firmware 1.2.
