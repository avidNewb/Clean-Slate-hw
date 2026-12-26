# Clean-Slate-hw-s31 — Project Plan & Status

## Goal
Complete the ESP-IDF 6.1 port of `clean_slate_hw` for **ESP32-S31 (`ESP32-S31-WROOM-1-N16R16V`)** and **ESP32-S3** on `port/esp32s31-idf61`, validate on hardware, and reconcile with `main` (`v0.3.10`).

## Current State (as of 2026-12-26)
- Git worktree on branch `port/esp32s31-idf61` (latest commit `7084333`, 2026-12-24: `Update ESP32-S31 port: board pins, HUB75/DFPlayer drivers, minimp3, and per-target sdkconfig`).
- `build/` and `managed_components/` are present locally from ESP-IDF 6.1 build work.
- Branch is currently based on `v0.1.43` (`9635ce3`) and lacks `main`'s `v0.3.x` features (`ha_mqtt`, Smart Remote, `push_firmware.ps1`, 30 s OTA rollback deferral).

## Next Steps
- [ ] Verify clean `idf.py build` for both `esp32s31` (`sdkconfig.defaults.esp32s31`) and `esp32s3` (`sdkconfig.defaults.esp32s3`) under ESP-IDF 6.1.
- [ ] Test HUB75 display output (`hub75_driver.c`), DFPlayer/audio (`dfplayer.c` + `minimp3.h`), and peripherals on `CleanSlate_S3` / `ESP32-S31` hardware.
- [ ] Merge or rebase `main` (`v0.3.10`) into `port/esp32s31-idf61` so S31/S3 gets `ha_mqtt`, Smart Remote, `push_firmware.ps1`, and OTA rollback hardening.
- [ ] Once validated on both `esp32` and `esp32s31`/`esp32s3`, unify into `main` or tag a dedicated S31 release.

## Completed Milestones
- [x] Created `port/esp32s31-idf61` worktree and per-target `sdkconfig.defaults.esp32s3` / `sdkconfig.defaults.esp32s31`.
- [x] Ported `board_pins.h`, `hub75_driver.c`, `dfplayer.c`, `peripherals.c`, and integrated `minimp3.h` (`7084333`).

## Known Issues / Blockers / Open Questions
- `port/esp32s31-idf61` is behind `main` (`v0.3.10`) on HA MQTT, Smart Remote, and `push_firmware.ps1`; expect merge conflicts in `main.c`, `web_portal.c`, `web_ui.html`, and `partitions.csv` when reconciling.

## Session Handoff Note
Update `Current State`, build/hardware test results, and checkboxes in this file before ending a session.
