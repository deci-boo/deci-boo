# Deci-Boo! 👾🔊

**Monsters, Inc. / Monsters University Scare Games–inspired Smart Sound & Noise Arcade** built with `STM32F411RE` (`NUCLEO-F411RE`) and `ESP32-S3`.

## Overview

- **`KY-037` (Microphone Sensor):** Samples ambient sound / scream level via Analog (`PA0` / `ADC1_IN0` peak-to-peak) and Digital threshold (`PA1`).
- **`KY-040` (Rotary Encoder + Switch)** uses `PA6`/`PA7` to adjust the monitoring threshold or the threshold before an unranked turn. The button on `PA8` resets the monitoring threshold or starts a game turn.
- **`KY-009` (RGB SMD LED):** Displays 3-tier Green → Yellow → Blinking Red indicator via `TIM4` Hardware PWM (`PB6`, `PB8`, `PB9` with 220–330 Ω resistors).
- **`ESP32-S3` Wi-Fi Bridge:** Relays telemetry and commands between STM32 (`USART1` ↔ `Serial1`) and NETPIE 2020 (MQTT over Wi-Fi).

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

To update credentials through `POST /api/config`, send JSON with the browser page's exact HTTP origin, including its port. The server accepts its listening IP, localhost on loopback, or a hostname explicitly passed to `--host`.

Both tabs send commands through browser → Python server → NETPIE → ESP32 → STM32. Status and game results travel in the reverse direction. The computer running Python and the ESP32 can use different Internet connections.

### IoT and Game tabs

- **IoT** shows live amplitude, the KY-009 color state reported by the STM32, threshold ranges, and the alert count since boot. Yellow covers the range from half the alert threshold up to one unit below it. The board holds yellow for about 0.6 s and red for about 1.2 s after the sound drops. A continuous alert counts as one event. Turning the dial changes the alert threshold and pressing it restores 400.
- **Game** asks for two different nicknames and characters for a real match. Start a turn on the web or with the KY-040 button. After a 3 s countdown, the STM32 measures peak and time at or above the game threshold. A passing turn needs at least 0.2 s above the threshold. The score uses `th/10`, `(peak−th)/20`, and the percentage of the turn spent at or above the threshold. The higher total wins.
- The STM32 reports a single mode to every tab. Starting a match pauses monitoring, preserves its threshold, and locks its controls. Both IoT views label the retained sound reading as the last reading before the pause. Finishing, exiting, or losing contact with the game for 30 s returns the STM32 to monitoring.
- Both modes offer a slider and a number field for the threshold. Unranked play is the default. Choose **จัดอันดับ** to use 3 rounds per player, a 3 s roar window and threshold 2000. The Python server calculates Ranked scores from six STM32 results for the same match observed in NETPIE Device Shadow. Shadow stores the latest match and the top 10 board-verified scores, using each exact nickname's best total.

During a game, the ESP32 publishes game status to Shadow and pauses updates to the IoT Feed.

Python serves [`web/game.html`](web/game.html) directly. The development-only simulation at `/?sim=1` generates sample data in the browser, with no hardware connection or ranked scores. Hold Space to simulate sound and press Enter to simulate the KY-040 button.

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

1. Add the Device to the Dashboard with **Read Shadow** and **Read Feed**. The Dashboard uses read privileges. Use the Deci-Boo! web app to adjust thresholds and play games.
2. At the top of the IoT panel, use a native **Gauge** titled **ระดับเสียงล่าสุด**. Set the value to `#["deci-boo-bridge"]["shadow"]["amp"]`, units to ADC, scale to 0–4095 and decimals to 0. Turn off **Human Friendly Number** to show the exact scale.
3. Below the gauge, use a **Chart** titled **Peak History · 2 ชม.** with `#["deci-boo-bridge"]["feed"]` as its source and the numeric `peak` Datatag as its filter. Set the range to **2 Hours**, enable **Strict Time Range** and set the height to **4 blocks**. To inspect exact dates and times, use **Device → Feed → From - To**.
4. Below the chart, use **Text** widgets for **เหตุเสียงตั้งแต่บูต STM32** and **สถานะ IoT**. Use the [event count](docs/netpie/noise-events-value.txt) and [status](docs/netpie/monitoring-status-value.txt) expressions in each widget's **Editor**. For **เกณฑ์เสียง**, paste the [compact HTML widget](docs/netpie/monitoring-thresholds-widget.html) into an **HTML** widget and set **Height Blocks** to **1**. Replace `deci-boo-bridge` in the expressions if the Dashboard uses a different Device alias. The status indicates when the gauge is showing the reading from before a game paused monitoring.
5. Keep the game panel as a read-only **Leaderboard**. A Text widget can display `#["deci-boo-bridge"]["shadow"]["leaderboard_text"]`. The web app reads the same rankings via `GET /api/leaderboard`.

[NETPIE Device Shadow and Feed](https://docs.netpie.io/device-config.html) · [NETPIE Dashboard widgets](https://docs.netpie.io/dashboard.html)

To reuse the full layout, choose **… → Export** in the saved NETPIE Dashboard. The exported JSON can be selected through **… → Import** in a Dashboard with the same Device alias. Review the layout before saving.

The [compact Dashboard configuration](docs/netpie/dashboard-config-import.json) is based on the project’s NETPIE export. It keeps the gauge, history chart and leaderboard and groups the monitoring status, thresholds and event count below the chart.

For a cloud hardware check, start the Python server and open two tabs at localhost. Apply a monitoring threshold, start a Ranked match, and confirm that the second tab shows monitoring paused and the noise count stays unchanged. Finish the match and check that monitoring resumes with the previous threshold and the verified result appears in NETPIE. Repeat with the ESP32 and computer on different Internet connections.

## Docs

- [Week 1 Progress & Hardware Verification](docs/progress_update_2026-11-12.md)
- [Hardware and System Documentation](docs/hardware_and_system_doc.md)
