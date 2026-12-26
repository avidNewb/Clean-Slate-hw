# Clean-Slate-hw — Project Rules & Context

> Keep [plan.md](plan.md) updated at the end of each work session.
> Sibling worktree: `C:\git\Clean-Slate-hw-s31` (`port/esp32s31-idf61` branch) shares `.git` history with this repo—do not confuse `main` (`esp32` v0.3.10) with the S31 port.

## Project Overview & Hardware Stack
- **Goal**: Thin-client ESP32 firmware (`clean_slate_hw`, v`0.3.10` on `main`) driving a 64×32 HUB75 LED matrix (`Sports_Display` pinout), DFPlayer Mini audio, rotary encoder, button, ambient light sensor, Home Assistant MQTT + Smart Remote, and HTTPS OTA updates from the Clean Slate FastAPI backend.
- **SDK**: ESP-IDF `v6.0.2`, target `esp32`.
- **Hardware Pinout (`main/board_pins.h`)**:
  - HUB75 Data: `R1=2, G1=15, B1=4`, `R2=14, G2=27, B2=23` (`GPIO 2` is dedicated to `R1`—no onboard LED)
  - HUB75 Addr: `A=5, B=18, C=19, D=21, E=12` (keep `GPIO 12` low at boot for 3.3 V flash)
  - HUB75 Ctrl: `CLK=22, LAT=26, OE=25`
  - Controls (input-only): Push Button `GPIO 35`, Rotary Encoder `A=39, B=36`, Ambient Light `GPIO 34` (`ADC1_CH6`)
  - DFPlayer Mini (`UART1`, 9600 8N1): `RX=13, TX=0` (keep `GPIO 0` unpulled on reset)

## Repository Map
- `main/` — Firmware (`main.c`, `hub75_driver.c`, `api_client.c`, `dfplayer.c`, `ha_mqtt.c`, `web_portal.c`, `web_ui.html`, `remote_ui.html`, `peripherals.c`, `settings_store.c`, `sntp_time.c`, `wifi_manager.c`, `gfx_font.c`, `board_pins.h`)
- `docs/API_CONTRACT.md` — Clean Slate FastAPI v1 endpoints (`/config`, `/frame`, `/apps`, `/firmware/check`, `/firmware/download`)
- `partitions.csv` — Dual-OTA layout (`ota_0` / `ota_1`)
- `push_firmware.ps1` & `scripts/push_firmware.py` & `idf_ext.py` — Build + OTA upload helper (`idf.py push`)
- `sdkconfig.defaults` / `sdkconfig.dev` — Default Kconfig settings

## Build, Flash & OTA Push Commands
```powershell
. "C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1"
idf.py set-target esp32
idf.py build
idf.py -p COMx flash monitor

# Build + bump version + push OTA to Clean Slate server:
.\push_firmware.ps1 -Bump -Notes "Release summary"
# Or via idf.py push (reads CS_OTA_ADMIN_TOKEN / .env.ota):
idf.py push --notes "Release summary"
```

## Architecture & Operational Invariants
- **Boot & OTA Safety (`3d74f9a`)**: Firmware checks OTA updates first on Wi-Fi connect and defers OTA rollback confirmation by **30 s** so crash loops auto-revert.
- **MQTT Task Stack (`eb1ad85`)**: Keep `mqtt_task` stack sized adequately for HA MQTT connect/discovery payloads to prevent boot loops.
- **Soundpack Layout**: `/01/001..003.mp3` (team songs), `/02/001..004.mp3` (scoring cues), `/03/001.mp3` (hourly chime), `/03/002.mp3` (boot tone).
- **Secrets**: Never commit `.env.ota`, `CS_OTA_ADMIN_TOKEN`, or Wi-Fi credentials.

## Hard Guardrails & Handoff Protocol
- Do not repurpose `GPIO 2` (`R1`), `GPIO 12` (boot strap), or `GPIO 0` (boot strap / DFPlayer TX) without hardware changes.
- **Handoff**: Update [plan.md](plan.md) with any firmware version bumps, OTA pushes, or API/HA MQTT changes.
