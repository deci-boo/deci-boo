# Deci-Boo! — Hardware Wiring & System Documentation (Draft)

> เอกสารฉบับร่างสำหรับใช้จัดทำ Final Project Report (Word / Google Docs) แยกจากบันทึกความคืบหน้ารายสัปดาห์

---

## 1. รายการอุปกรณ์หลัก (Bill of Materials)

| ลำดับ | อุปกรณ์ | รุ่น / โมดูล | หน้าที่ในระบบ |
|---|---|---|---|
| 1 | **Main MCU** | `STM32 NUCLEO-F411RE` (`STM32F411RET6`) | อ่านค่าเซนเซอร์ ประมวลผลเสียง/โหมดเกม และขับสี RGB LED |
| 2 | **Wi-Fi Bridge MCU** | `ESP32-S3-N16R8` (`DevKitC-1`) | รับ–ส่งข้อมูลกับ STM32 ผ่าน UART และติดต่อ NETPIE ผ่าน MQTT บน Wi-Fi 2.4 GHz |
| 3 | **Microphone Sensor** | `KY-037` | ตรวจจับระดับความดังเสียงรอบโต๊ะทำงานและเสียงคำรามในเกม (`A0` Analog + `D0` Digital) |
| 4 | **RGB SMD LED** | `KY-009` | แสดงสถานะสีไฟด้วย Hardware PWM (`TIM4`) |
| 5 | **Rotary Encoder + Switch** | `KY-040` | หมุนปรับค่า Threshold และกดปุ่ม `SW` เพื่อรีเซ็ตเกณฑ์หรือเริ่มตาเกม |
| 6 | **Current-Limiting Resistors** | `220Ω–330Ω` (3 ตัว) | จำกัดกระแสเข้าขา `R`, `G`, `B` ของ `KY-009` บนแรงดัน `3.3V` |
| 7 | **Breadboard & Jumper Wires** | Breadboard 830 รู (1 อัน) | เชื่อมรางไฟ `3.3V` / `GND` ร่วมและติดตั้งโมดูลเซนเซอร์ |

---

## 2. แผนผังการต่อสายไฟ (Hardware Wiring Diagram)

![Deci-Boo! 2D Wiring Diagram](images/wiring_diagram.png)

*(ไฟล์เวกเตอร์ต้นฉบับสำหรับขยายชัดในรายงาน: [`wiring_diagram.svg`](images/wiring_diagram.svg))*

### 2.1 ระบบไฟเลี้ยงและกราวด์ร่วม (Power & Common Ground)
- `NUCLEO-F411RE (3V3)` → ราง `+` ของ Breadboard → เลี้ยงไฟขา `+` ของ **`KY-037`** และ **`KY-040`**
- `NUCLEO-F411RE (GND)` → ราง `-` ของ Breadboard → เชื่อมขา `-` / `GND` ของ **`KY-037`**, **`KY-009`**, **`KY-040`**, และ **`ESP32-S3-N16R8 (GND)`** เข้าด้วยกันทั้งหมด
- **`ESP32-S3-N16R8`** ใช้สาย **USB-C แยก** สำหรับเลี้ยงไฟ `5V` *(ไม่ดึงไฟ `3V3` จากบอร์ด Nucleo มาเลี้ยง ESP32 เพื่อป้องกันไฟตกช่วงส่งสัญญาณ Wi-Fi)*

### 2.2 ตารางเชื่อมต่อขาอุปกรณ์ทั้งหมด (Pin Mapping Table)

#### A. ฝั่งเซนเซอร์และเอาต์พุตบน `NUCLEO-F411RE`

| อุปกรณ์ | ขาบนโมดูล | ขาบน Nucleo (Header) | ขาชิป / Peripheral | หน้าที่ |
|---|---|---|---|---|
| **`KY-037`** (Mic) | `+` | `3V3` *(ผ่าน Breadboard)* | Power | ไฟเลี้ยง `3.3V` |
| | `G` | `GND` *(ผ่าน Breadboard)* | Ground | กราวด์ร่วม |
| | `A0` | **`A0`** | `PA0` (`ADC1_IN0`) | สุ่มอ่าน Peak-to-Peak (`50 ms` window) |
| | `D0` | **`A1`** | `PA1` (`GPIO_Input`) | อ่านสัญญาณ Digital Comparator |
| **`KY-009`** (RGB LED) | `-` | `GND` *(ผ่าน Breadboard)* | Ground | Common Cathode |
| *(ผ่าน R `220Ω–330Ω`)* | `R` | **`D10`** | `PB6` (`TIM4_CH1`) | ขับสีแดง (PWM `1 kHz`, `ARR=999`) |
| *(ผ่าน R `220Ω–330Ω`)* | `G` | **`D15`** | `PB8` (`TIM4_CH3`) | ขับสีเขียว (PWM `1 kHz`, `ARR=999`) |
| *(ผ่าน R `220Ω–330Ω`)* | `B` | **`D14`** | `PB9` (`TIM4_CH4`) | ขับสีน้ำเงิน (PWM `1 kHz`, `ARR=999`) |
| **`KY-040`** (Encoder) | `+` | `3V3` *(ผ่าน Breadboard)* | Power | ไฟเลี้ยง `3.3V` |
| | `GND` | `GND` *(ผ่าน Breadboard)* | Ground | กราวด์ร่วม |
| | `CLK` | **`D12`** | `PA6` (`TIM3_CH1`) | นับพัลส์การหมุน (`Encoder Mode TI12`, Filter `15`) |
| | `DT` | **`D11`** | `PA7` (`TIM3_CH2`) | ตรวจสอบทิศทางการหมุน |
| | `SW` | **`D7`** | `PA8` (`GPIO_Input Pull-up`) | ปุ่มกด Active-Low (รีเซ็ต Threshold / เริ่มตาเกม) |

#### B. การเชื่อมต่อ UART ระหว่าง `STM32` ↔ `ESP32-S3-N16R8` (`115200` baud, `8N1`)

| ต้นทาง | ทิศทาง | ปลายทาง | หน้าที่ |
|---|---|---|---|
| `NUCLEO D8` (`PA9` / `USART1_TX`) | → | `ESP32-S3 GPIO 18` (`Serial1 RX`) | ส่งค่าความดัง (`STAT`), ผลรอบเกม (`RES`), การกดปุ่ม (`BTN`) |
| `NUCLEO D2` (`PA10` / `USART1_RX`) | ← | `ESP32-S3 GPIO 17` (`Serial1 TX`) | ส่งคำสั่งเปลี่ยน Threshold (`SET_TH`), สลับโหมดเกม (`GAME`), คุมไฟ (`LED`), เริ่มจับเสียง (`ROAR`) |
| `NUCLEO GND` | ↔ | `ESP32-S3 GND` | กราวด์อ้างอิงร่วมสำหรับสัญญาณ UART `3.3V` |

---

## 3. สถาปัตยกรรมซอฟต์แวร์และการสื่อสาร (Software & UART Protocol)

1. **Firmware ฝั่ง STM32 ([`firmware/stm32/test_ky/Core/Src/main.c`](../firmware/stm32/test_ky/Core/Src/main.c)):**
   - **โหมดเริ่มต้น (`game_mode = 0` — Smart Noise Monitor):**
     - แบ่งระดับเสียงเป็น 3 ช่วง: เงียบ (`amp < alert_th / 2` → เขียว), เริ่มดัง (เหลือง), ดังเกินเกณฑ์ (`amp >= alert_th` → แดงกระพริบ)
     - หมุน `KY-040` ปรับค่า `alert_th` (`100–4000`, ขั้นละ `25`), กด `SW` เพื่อรีเซ็ตเป็น `400`
   - **โหมดเกม (`game_mode = 1` — Roar Games):**
     - เว็บควบคุมสีไฟ `KY-009` ตามจังหวะ (`LED,Y`, `LED,F` fade 3 วินาที, `LED,G`, `LED,R`, `GLED_LISTEN`)
     - เมื่อได้รับคำสั่ง `ROAR,<th>,<ms>` จะจับค่า `peak` และเวลารวมที่ดังเกินเกณฑ์ (`hold_ms >= 200 ms` เพื่อป้องกันเสียงกระทบสั้นๆ) แล้วส่งผล `RES,<peak>,<hold_ms>,<pass>` กลับทาง `USART1`
     - การกดปุ่ม `SW` บน `KY-040` จะส่ง `BTN` ขึ้นไปเริ่มตาถัดไปบนหน้าเว็บ

2. **Firmware ฝั่ง ESP32-S3 ([`firmware/esp32/deci_boo_bridge/deci_boo_bridge.ino`](../firmware/esp32/deci_boo_bridge/deci_boo_bridge.ino)):**
   - รับสถานะและผลเกมจาก `Serial1` แล้วส่งเป็น JSON ไปยัง NETPIE Device Shadow ผ่าน MQTT
   - รับคำสั่งจาก NETPIE ผ่าน MQTT แล้วส่งลง UART ไปยัง STM32

3. **เว็บ Deci-Boo! ([`web/server.py`](../web/server.py)):**
   - Python ให้บริการทั้งแท็บ IoT และ Game และอ่านข้อมูลฮาร์ดแวร์จาก NETPIE ผ่าน HTTPS REST API
   - หน้าเว็บอ่านสถานะจาก `/api/status` และส่งคำสั่งผ่าน `/api/set` หรือ `/api/cmd` ให้ Python ส่งต่อผ่าน NETPIE

---

## 4. การเชื่อมต่อ Cloud & Internet

### 4.1 แพลตฟอร์มและเส้นทางข้อมูล

Deci-Boo! ใช้ **NETPIE 2020** ให้ผู้ใช้ดูข้อมูลและควบคุมบอร์ดผ่านอินเทอร์เน็ต STM32 อ่านเซนเซอร์และส่งค่าผ่าน UART ให้ ESP32-S3 จากนั้น ESP32-S3 ส่งข้อมูล JSON ไปยัง `mqtt.netpie.io:1883` ที่หัวข้อ `@shadow/data/update` ส่วน `web/server.py` อ่านและเขียน Device Shadow ผ่าน HTTPS REST API ให้หน้าเว็บ Deci-Boo! ใช้ข้อมูลชุดเดียวกันในแท็บ IoT และ Game ผู้ใช้เปิดหน้าเว็บที่ `http://localhost:8000/` บนเครื่องที่รัน Python ได้ แม้เครื่องนั้นกับ ESP32 จะใช้อินเทอร์เน็ตคนละเครือข่าย [คู่มือ MQTT](https://docs.netpie.io/mqtt-api.html) · [คู่มือ REST API](https://docs.netpie.io/device-api.html)

คำสั่งจากหน้าเว็บส่งย้อนผ่าน Python → NETPIE → ESP32-S3 → STM32 โดย Python ส่งไปยัง REST topic `deciboo/cmd` และ ESP32 รับจาก MQTT topic `@msg/deciboo/cmd` ตัวอย่างคำสั่งที่ระบบใช้คือ `SET_TH,800` สำหรับปรับเกณฑ์เสียง และ `ROAR,2000,3000` สำหรับเริ่มวัดเสียงในตาจัดอันดับ คำสั่งเกมมีรหัสแมตช์กำกับ ผู้ใช้ปรับเกณฑ์และเล่นเกมผ่านเว็บ Deci-Boo! ส่วน NETPIE Dashboard ใช้แสดงข้อมูลจาก Shadow และ Feed [คู่มือ Dashboard](https://docs.netpie.io/dashboard.html)

ESP32-S3 แยกการเชื่อมต่อและรับส่ง MQTT ออกจากลูปหลักที่อ่าน UART หาก NETPIE ติดต่อไม่ได้ งาน MQTT จะลองเชื่อมต่อใหม่หลังเว้น 5 วินาที STM32 ยังวัดเสียงและควบคุมไฟได้ที่บอร์ด ส่วนหน้าเว็บรอข้อมูลและการรับส่งคำสั่งผ่าน NETPIE กลับมา

### 4.2 ข้อมูลใน Device Shadow และ Feed

| โหมดหรือข้อมูล | ฟิลด์ใน Device Shadow | การใช้งาน |
|---|---|---|
| เฝ้าระวังเสียง | `amp`, `peak`, `warn`, `alert`, `state`, `noise_events` | แสดงความดังปัจจุบัน ค่าสูงสุดระหว่างการส่ง เกณฑ์ สีไฟ และจำนวนเหตุเสียงสะสม ค่าความดังเป็นหน่วย ADC |
| สถานะบอร์ด | `stm`, `mode`, `monitor_active` | แสดงสถานะ STM32 และโหมดเฝ้าระวังหรือเล่นเกม ค่า `monitor_active=0` หมายถึงระบบพักเฝ้าระวังหรือ STM32 ไม่พร้อม |
| ผลแต่ละตา | `gameAmp`, `roarSeq`, `roarPeak`, `roarHold`, `roarPass`, `roar_match`, `roar_threshold`, `roar_duration` | แสดงเสียงขณะเล่นเกมและผลจาก STM32 พร้อมเลขลำดับ รหัสแมตช์ เกณฑ์ และระยะเวลาที่ใช้ตรวจผล |
| ผลแมตช์บน Cloud | `lastMatch`, `leaderboard`, `leaderboard_text` | Python บันทึกผลล่าสุดและปรับอันดับสูงสุด 10 ชื่อเมื่อยืนยันผล STM32 ครบ 6 ตาในแมตช์เดียวกัน คนละ 3 ตา ตาละ 3 วินาที ที่เกณฑ์ 2000 |

ในโหมดเฝ้าระวัง ESP32 ส่งข้อมูลประมาณทุก 2 วินาที และส่งเร็วขึ้นได้เมื่อสถานะหรือเกณฑ์เปลี่ยน ในโหมดเกม ESP32 ส่งสถานะเกมประมาณทุก 350 มิลลิวินาที และส่งเมื่อมีผลตาใหม่ โดยกำหนด `store: false` และ `trigger: false` ให้ข้อมูลเกม ค่าความดังล่าสุดของโหมดเฝ้าระวังจึงยังปรากฏบน Shadow และกราฟ Peak History ใน Feed ไม่มีจุดเฝ้าระวังเพิ่มระหว่างเกม กราฟของทีมใช้ Datatag `peak` เก็บย้อนหลัง 7 วัน [คู่มือ Device Shadow และ Feed](https://docs.netpie.io/device-config.html)

หน้า IoT และ [NETPIE Dashboard](../README.md#netpie-dashboard) แสดงระดับเสียง เกณฑ์ สถานะไฟ และจำนวนเหตุเสียงตั้งแต่ STM32 บูตครั้งล่าสุดจาก Device Shadow ชุดเดียวกัน ตัวนับเริ่มจากศูนย์เมื่อเปิดเครื่องหรือรีเซ็ต STM32 เมื่อเข้าโหมดเกม ทั้งคู่แสดงสถานะพักเฝ้าระวังพร้อมระบุว่าค่าระดับเสียงเป็นค่าล่าสุดก่อนพัก Dashboard แสดงเกจระดับเสียงและกราฟ Peak History จาก Feed ย้อนหลัง 2 ชั่วโมง พร้อม Leaderboard ชุดเดียวกับหน้าเว็บ

### 4.3 Cloud Dashboard และหลักฐานการทดสอบ

![NETPIE Dashboard ของ Deci-Boo! แสดงเสียง 22 ADC เหตุเสียง 7 ครั้ง กราฟ Peak History และอันดับ A 1,073 คะแนน กับ B 944 คะแนน](images/netpie_dashboard_2026-12-02.jpg)

*รูปที่ 4.1 ภาพ NETPIE Dashboard ของทีม วันที่ 2 ธันวาคม 2569 จากเอกสาร Deci-Boo! Team Update and Final Report Plan หน้า 6*

ผลทดสอบวันที่ 2 ธันวาคม 2569 แสดงว่าข้อมูลจากชุดอุปกรณ์จริงมาถึง NETPIE Dashboard เกจ Live Sound แสดง 22 ADC ตัวนับแสดง 7 เหตุการณ์ และกราฟ Peak History แสดงข้อมูลย้อนหลัง ตารางบน Cloud แสดง A 1,073 คะแนน และ B 944 คะแนน ตรงกับผลเกมที่บันทึกไว้ในเอกสารทีมหน้า 5

การทดสอบคำสั่งและผลเกมแบบข้ามเครือข่ายของเฟิร์มแวร์รุ่นปัจจุบันยังไม่มีผลยืนยัน ขั้นตอนคือให้ ESP32 ใช้ Wi-Fi 2.4 GHz ของแล็บ ส่วนเครื่องที่รัน `web/server.py` ใช้ฮอตสปอตมือถือ แล้วปรับเกณฑ์จากหน้าเว็บ ดูค่าที่ STM32 รายงานกลับมา เล่น Ranked จนครบ 6 ตา และเทียบผลกับอันดับบน Dashboard ระหว่างเกมให้ตรวจว่า Feed ไม่มีจุดเฝ้าระวังเพิ่มและหลังจบเกมระบบกลับมาใช้เกณฑ์เดิม
