# LILYGO T-Dongle-S3 port assessment

## Identification

The connected device was examined on 2026-12-20 through COM5. It has an ESP32-S3 revision 0.2 with native USB, 16 MB quad-SPI flash, and no embedded PSRAM. Its USB descriptors and factory application metadata do not identify a board model.

These capabilities match the original LILYGO T-Dongle-S3 rather than the PSRAM-equipped Plus. This assessment assumes the screen-equipped T-Dongle-S3; USB alone cannot distinguish variants with identical silicon.

## Hardware comparison

- Processor: both boards use ESP32-S3, but the Waveshare ESP32-S3-LCD-1.47 has an ESP32-S3R8 with 8 MB octal PSRAM, while the original T-Dongle-S3 has no PSRAM.
- Flash: both have 16 MB, so the existing partition table, internal storage capacity, and dual OTA slots can remain unchanged.
- Display: Waveshare has a 172x320 ST7789 SPI panel; LILYGO has a 160x80 ST7735 SPI panel requiring BGR color order, inversion, and panel-specific offsets.
- microSD: both support 4-wire SDMMC, but use different GPIO assignments.
- USB: both have a native USB-A connection suitable for TinyUSB mass storage.
- Button: both expose BOOT on GPIO0, so the existing short-press and hold interface can be shared.

## Shared firmware

An estimated 80-90% of the source can remain common: TinyUSB mass storage, FAT16/FAT32 handling, storage-mode switching, ordered write batching, WebDAV, Wi-Fi configuration, control endpoints, OTA, settings, metrics, fonts, and flash partitioning.

One repository should produce two board-specific binaries using board-selected configuration headers, separate `sdkconfig.defaults` files and build directories, and a common display API with ST7789 and ST7735 implementations. Release artifacts and OTA status should identify the board, and OTA should reject an image built for the wrong board to prevent a remote device from becoming inaccessible.

## Required work

### Board configuration

Move the SD definitions currently in `main/storage.c` and display definitions in `main/display.c` into board configuration. BOOT handling and the partition table can remain shared.

### Display and interface

Add an ST7735 display driver and a board-specific layout. In landscape orientation, the 160x80 panel can retain the existing 13x5 character grid with the ZX font at 2x scale instead of 4x. The QR code needs a separate screen or a different layout because it cannot retain the current side-by-side menu arrangement.

### Write buffering

The current 8192-sector queue consumes 4 MB and allocates its data and metadata from PSRAM in `main/write_queue.c`. On the LILYGO these allocations will fail, leaving synchronous writes that work for ordinary PC use but reintroduce Gotek read starvation under demanding workloads.

The current Waveshare memory map leaves about 101 KB of static DIRAM. The smaller LILYGO framebuffer frees another 84,480 bytes, giving roughly 184 KB of potential static headroom before configuration and runtime differences. A smaller internal-SRAM queue is feasible, but it cannot absorb the approximately 2 MB bursts observed in successful Gotek tests. Full Gotek latency parity may require a flash-backed spool or a materially different flushing strategy rather than a simple queue resize.

## Estimate

- Experimental startup, display, pin mapping, and basic USB/network operation: 0.5-1 day.
- Polished dual-board support for normal USB and Wi-Fi use: 2-3 days, including ST7735 UI, board-safe OTA, documentation, both builds, and storage-integrity tests.
- Attempted Gotek parity: an additional 2-4 days for queue redesign and real hardware validation, with no guarantee using internal SRAM alone.

The recommended initial scope is a secondary LILYGO build for normal USB/Wi-Fi use, with the Waveshare write queue unchanged and LILYGO Gotek support marked experimental until validated.

## Sources

- [LILYGO T-Dongle-S3 specifications and pinout](https://wiki.lilygo.cc/products/t-dongle-series/t-dongle-s3/)
- [LILYGO ST7735 display configuration](https://github.com/Xinyuan-LilyGO/T-Dongle-S3/blob/main/lib/TFT_eSPI/User_Setups/Setup209_LilyGo_T_Dongle_S3.h)
- [LILYGO SDMMC and USB mass-storage example](https://github.com/Xinyuan-LilyGO/T-Dongle-S3/blob/main/examples/usb_mass_storage/usb_mass_storage.ino)
- [Waveshare ESP32-S3-LCD-1.47 specifications](https://www.waveshare.com/wiki/ESP32-S3-LCD-1.47)
