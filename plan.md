# Clean-Slate-hw — Project Plan & Status

## Goal
Maintain stable, OTA-updatable `esp32` firmware (`main` branch, `ESP-IDF v6.0.2`) for the 64×32 HUB75 Clean Slate display with Home Assistant MQTT, Smart Remote, and FastAPI backend integration.

## Current State (as of 2026-12-26)
- `main` branch is at firmware **v0.3.10** (latest commit `1036dc5`, 2026-12-24).
- Recent changes: HA MQTT integration + Smart Remote click labels (`111a4f4`, `8485280`), `mqtt_task` stack overflow boot-loop fix (`eb1ad85`), OTA check-first on Wi-Fi connect + 30 s deferred rollback confirmation (`3d74f9a`).
- Sibling worktree `C:\git\Clean-Slate-hw-s31` holds the `port/esp32s31-idf61` branch for the next-gen ESP32-S31/S3 PCB.

## Next Steps
- [ ] Monitor field devices running v0.3.10 for OTA stability (30 s rollback confirmation) and HA MQTT Smart Remote reliability.
- [ ] When ready, evaluate which `main` features (`ha_mqtt`, `remote_ui.html`, `push_firmware.ps1`, `v0.3.10` OTA flow) need to be merged/rebased into `port/esp32s31-idf61` (`C:\git\Clean-Slate-hw-s31`).

## Completed Milestones
- [x] Implemented zero-flicker I2S0 parallel HUB75 driver, local SNTP + bitmap overlay compositor, streaming zlib `sprite_strip` alerts, and DFPlayer audio.
- [x] Added Captive Portal onboarding, live 64×32 web mirror (`web_portal.c`), and `push_firmware.ps1` / `idf.py push` OTA workflow.
- [x] Added Home Assistant MQTT integration, Smart Remote, `mqtt_task` stack fix, and v0.3.10 OTA hardening.

## Known Issues / Blockers / Open Questions
- `port/esp32s31-idf61` (`C:\git\Clean-Slate-hw-s31`) diverged earlier from `main` (v0.1.43 era) and does not yet include `ha_mqtt` or `v0.3.10` changes.

## Session Handoff Note
Update `Current State`, version numbers, and checkboxes in this file before ending a session.
