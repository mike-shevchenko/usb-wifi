# Autonomous USB reliability

## Goal

Make network-USB-network transitions deterministic for unattended experiments, with explicit write-idle and persistence state, byte-exact verification, and reproducible metrics.

## Current state

Firmware 1.0.2 is running on `ota_0` in network/uSD mode; internal FAT16 and uSD FAT16 have both passed repeated cycles. It adds `usb_write_idle_ms` and a USB-only `flush` action. Both `flush` and `network` pause new queued writes and return success only after a forced drain; failure does not change mode. `tools/autonomous_cycle.py` provides polled mode readiness, stable WRITE10-idle detection, explicit flush, upload, download, and SHA-256 verification without third-party packages. Polling requires restart and replug flags to be clear after finding a ready target mode.

## Next steps

- The usb-wifi reliability goal is complete. Agatha can restore the previous `IMAGE_A.CFG` from her local backup before selecting a different experiment image.

## Blockers

None. Agatha will leave the drive mode unchanged during local tests and can run a coordinated Gotek workload when requested.

## Reproduction

Use firmware 1.0.2 or later and Python 3 without additional packages:

```bash
python tools/autonomous_cycle.py --url http://10.1.30.125 upload image.hfe
python tools/autonomous_cycle.py --url http://10.1.30.125 mode usb
python tools/autonomous_cycle.py --url http://10.1.30.125 host-io
# Run the Gotek workload here. Do not use generic USB idle as write idle.
python tools/autonomous_cycle.py --url http://10.1.30.125 write-idle --ms 2000 --samples 3
python tools/autonomous_cycle.py --url http://10.1.30.125 status
python tools/autonomous_cycle.py --url http://10.1.30.125 mode network
python tools/autonomous_cycle.py --url http://10.1.30.125 verify image.hfe
python tools/autonomous_cycle.py --url http://10.1.30.125 mode usb
python tools/autonomous_cycle.py --url http://10.1.30.125 host-io
```

For an image intentionally modified by the host, use `download` and compare against the expected experiment result instead of `verify` against the original. The `mode network` response is the persistence barrier; a nonzero queue after write-idle is expected and does not require a fixed sleep. Use `flush` instead when the drive must remain in USB mode. Save the pre-drain `status` output because mode-change restarts reset cumulative metrics.

## Verification

- ESP-IDF build passed for 1.0.2 with mDNS 1.16.1.
- OTA boot passed on internal and uSD-capable firmware; `usb_write_idle_ms` is present and `null` before WRITE10.
- Network-mode `flush` correctly returns HTTP 409.
- Same-mode restart polling race was reproduced in the host tool and fixed by requiring pending flags to clear.
- Mocked polling checks passed for stale restart readiness, stable WRITE10 idle while READ10 counters continue increasing, and `--after` suppression of a previous workload's idle state.
- Four MiB deterministic test source SHA-256: `2f3cfd06871d69454e821a0411cef06cfdbf051b4a0de4fb108cb458a433a97a`.
- Internal flash completed eight network-USB-network cycles with real Gotek READ10/WRITE10 activity and the same 4 MiB hash after every cycle. One initial flush check caught new host writes after the barrier; rerunning with stable WRITE10-idle detection passed. Logs: `build/autonomy-internal.log`.
- The uSD completed five equivalent cycles with the same hash and no queue errors. Logs: `build/autonomy-sd.log`.
- Two coordinated no-power-cycle attempts did not restart the AT415 workload; queue high-water remained 8 with no errors. A forced network transition drained the final five pending sectors, after which both test files retained their expected hashes and FFLOG downloaded successfully. Evidence: `build/autonomy-stress-pre.json` and `build/autonomy-stress-fflog.txt`.
- FFLOG shows successful full-speed MSC enumeration and `FAYA-STRESS.HFE` selection after both no-progress attempts. The later sections contain no RDATA underrun or medium error; a host `USB UnrecoveredError` line is followed by clean re-enumeration. The failure to start IKP is therefore not attributed to usb-wifi startup or the repaired phase cable.
- The coordinated Agat power cycle restarted the workload successfully. The first real copy reached 4768 WRITE10 callbacks and 4219 pending sectors with zero queue errors; the background write-idle monitor completed normally.
- Re-plug remained pending during its pre-disconnect forced drain, then completed with `replug_pending=false` and all 4219 sectors flushed. Documentation now describes this timing explicitly. A final network barrier drained 11 newer sectors, preserved the 4 MiB test-file hash, and retrieved the resulting HFE with SHA-256 `241f5602a5c503a7dd428bd9963b5113f72037cf68571588ecd8313be5659487`.
- The host could not start a second consecutive copy, so a temporary 512-sector test build exercised the same saturation/backpressure code. It reached high-water 512, 13 full events, 3949 WRITE10 callbacks, and 4375 flushed sectors with zero queue errors. The final three sectors drained through `mode network`, and the 4 MiB control file retained its expected hash. Saturation evidence: `build/autonomy-sat512-final-usb.json`, `build/autonomy-sat512-write-idle.log`, and `build/autonomy-sat512-fflog.txt`.
- Production 1.0.2 was rebuilt and restored on `ota_0` in network/uSD mode. Its binary SHA-256 is `16adcee4d70a8fbdcf042b6913a603d79b464faaae0fedaf0f6640f392742c3d`. The saturation-test result HFE and FFLOG were retrieved before restoration.
