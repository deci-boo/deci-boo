# Deci-Boo! 👾🔊

**Monsters, Inc. / Monsters University Scare Games–inspired Smart Sound & Noise Arcade** built with `STM32F411RE` (`NUCLEO-F411RE`) and `ESP32-S3`.

## Overview

- **`KY-037` (Microphone Sensor):** Samples ambient sound / scream level via Analog (`PA0` / `ADC1_IN0` peak-to-peak) and Digital threshold (`PA1`).
- **`KY-040` (Rotary Encoder + Switch)** uses `PA6`/`PA7` to adjust the monitoring threshold or the threshold before an unranked turn. The button on `PA8` resets the monitoring threshold or starts a game turn.
- **`KY-009` (RGB SMD LED):** Displays 3-tier Green → Yellow → Blinking Red indicator via `TIM4` Hardware PWM (`PB6`, `PB8`, `PB9` with 220–330 Ω resistors).
- **`ESP32-S3` Wi-Fi Bridge:** Bidirectional UART (`USART1` ↔ `Serial1`) hosting a real-time Web Dashboard & threshold control over Wi-Fi.

## Pin Mapping (`NUCLEO-F411RE` ↔ Modules)

| Module | Pin | STM32F411RE / ESP32-S3 | Function |
|---|---|---|---|
| `KY-037` | `A0` / `D0` | `PA0` (`ADC1_IN0`) / `PA1` (`GPIO_Input`) | Sound amplitude & digital comparator |
| `KY-040` | `CLK` / `DT` / `SW` | `PA6` (`TIM3_CH1`) / `PA7` (`TIM3_CH2`) / `PA8` (`Pull-up`) | Threshold dial & button |
| `KY-009` | `R` / `G` / `B` | `PB6` (`TIM4_CH1`) / `PB8` (`TIM4_CH3`) / `PB9` (`TIM4_CH4`) | PWM RGB indicator (via 220–330 Ω R) |
| UART Bridge | `TX` / `RX` | `PA9` (`USART1_TX`) → `GPIO 18`, `PA10` (`USART1_RX`) ← `GPIO 17` | Bidirectional STM32 ↔ ESP32-S3 link |

## Team (Group `:)` — Embedded System Lab)

- `6731315721` Natthakorn Yiengyongphan
- `6731332321` Poonnawit Supawasuwat
- `6731362121` Sukrit Kankrasang
- `6731365021` Aut Suttitanamongkol

## Firmware Structure

- **STM32CubeIDE (`NUCLEO-F411RE`):** [`firmware/stm32/test_ky`](firmware/stm32/test_ky)
- **ESP32-S3 (`Arduino IDE`):** [`firmware/esp32/deci_boo_bridge/deci_boo_bridge.ino`](firmware/esp32/deci_boo_bridge/deci_boo_bridge.ino)
  - Install `PubSubClient`. Copy `secrets.example.h` to `secrets.h` in the sketch directory and fill in the 2.4 GHz Wi-Fi and NETPIE Device credentials.
  - Flash both boards for shared mode and event counts. Use `ESP32S3 Dev Module` with `USB CDC On Boot` enabled for the native USB Serial Monitor.

## Web app through NETPIE

Flash both boards from the same revision. From the repository root, run:

```sh
python3 web/server.py
```

Open `http://localhost:8000/` and look for **NETPIE Cloud · STM32 Online**. The Python server reads the NETPIE Client ID and Device Token from the sketch's `secrets.h`, environment variables or `web/.env` (use `web/.env.example` as a template). The REST command topic is `deciboo/cmd`; the ESP32 subscribes to `@msg/deciboo/cmd` over MQTT.

Both tabs use the same path: browser → Python server → NETPIE → ESP32 → STM32 for commands, and the reverse for status and game results. The browser and ESP32 can use different Internet connections. Use the cloud page for the cross-network demo.

Cloud Ranked scores are calculated by the Python server from six STM32 results belonging to the same match and stored in the NETPIE Device Shadow. During a game, the ESP32 publishes game status to Shadow without recording the game sound in the IoT Feed.

## Web app on the local network

Open `http://<ESP32-IP>/` using the address printed in the ESP32 Serial Monitor at 115200. The old `/dash` link redirects here.

- **IoT** shows live amplitude, the KY-009 color state reported by the STM32, threshold ranges, and the alert count since boot. Yellow covers the range from half the alert threshold up to one unit below it. The board holds yellow for about 0.6 s and red for about 1.2 s after the sound drops. A continuous alert counts as one event. Turning the dial changes the alert threshold and pressing it restores 400.
- **Game** asks for two different nicknames and characters for a real match. Start a turn on the web or with the KY-040 button. After a 3 s countdown, the STM32 measures peak and time at or above the game threshold. A passing turn needs at least 0.2 s above the threshold. The score uses `th/10`, `(peak−th)/20`, and the percentage of the turn spent at or above the threshold. The higher total wins.
- The STM32 reports a single mode to every tab. Starting a match pauses monitoring, preserves its threshold, and locks its controls. Finishing, exiting, or losing contact with the game for 30 s returns the STM32 to monitoring.
- Both modes offer a slider and a number field for the threshold. Unranked play is the default. Choose **จัดอันดับ** to use 3 rounds per player, a 3 s roar window and threshold 2000. The leaderboard keeps the best board-verified total per exact nickname. The ESP32 keeps the top 10 and the most recent 24 matches in flash and uses match IDs to deduplicate retries within that history.

Edit [`web/game.html`](web/game.html) and run `python3 tools/embed_html.py` to regenerate the ESP32 header. Development simulation is available at `/?sim=1`. Hold Space for simulated sound and press Enter to simulate the KY-040 button.

### UART protocol

Each message ends with `\n`.

| Direction | Message | Meaning |
|---|---|---|
| ESP32 → STM32 | `GAME,1` / `GAME,KEEP` / `GAME,0` | Enter, renew, or leave game mode |
| ESP32 → STM32 | `SET_TH,<th>` | Set the monitoring threshold while monitoring |
| ESP32 → STM32 | `LED,Y` / `LED,F` / `LED,G` / `LED,R` / `LED,OFF` | Set the game LED |
| ESP32 → STM32 | `ROAR,<th>,<ms>` | Start a roar window with its own threshold |
| STM32 → ESP32 | `STAT,<amp>,<warn>,<alert>,<state>,<mode>,<noise_events>,<game_encoder_steps>` | Mode 0 is monitoring and mode 1 is playing. The encoder field is a wrapping count of game dial steps. |
| STM32 → ESP32 | `RES,<peak>,<hold_ms>,<pass>` / `BTN` | Roar result or KY-040 game button press |

### NETPIE Dashboard

1. Create a Device in NETPIE, configure its credentials, and connect both boards. Verify that `amp`, `mode` and `noise_events` update in Device Shadow.
2. In the Dashboard, add the Device as a data source with **Read Shadow**. Add a Gauge for `amp` and Text widgets for `monitor_active` and `noise_events`. A value of zero for `monitor_active` means monitoring is paused or the STM32 is unavailable. During a game, the Shadow retains the last monitoring readings and the Feed receives no new monitoring samples.
3. For a history chart, create numeric Datatags for `peak` and `noise_events`, and give the Dashboard **Read Feed**. For a threshold slider, enable **Publish Message**, disable the control while `monitor_active` is zero, and send Private Message topic `cmd` with value `"SET_TH," + value`.
4. Add a Text widget bound to `leaderboard_text` for cloud Ranked scores. The Python server publishes `leaderboard` and `lastMatch` after a cloud match. LAN matches use the ESP32's flash, where `GET /api/leaderboard` returns the local ranking and `GET /api/matches` returns the local match history.

[NETPIE Device Shadow and Feed](https://docs.netpie.io/device-config.html) · [NETPIE Dashboard widgets](https://docs.netpie.io/dashboard.html)

For a cloud hardware check, start the Python server and open two tabs at localhost. Apply a monitoring threshold, start a Ranked match, and confirm that the second tab shows monitoring paused and the noise count stays unchanged. Finish the match and check that monitoring resumes with the previous threshold and the verified result appears in NETPIE. Repeat with the ESP32 and computer on different Internet connections.

## Docs

- [Week 1 Progress & Hardware Verification](docs/progress_update_2026-11-12.md)
