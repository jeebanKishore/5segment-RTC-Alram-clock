# 5-Digit 7-Segment RTC Alarm Clock (Firmware v2.3)

A bare-metal, interrupt-driven Casio-style 4-button alarm clock built on the **Arduino Pro Mini (ATmega328P, 5 V / 16 MHz)** and **DS3231** precision RTC. Designed with **zero external third-party libraries** (uses only `Wire.h`, `EEPROM.h`, and AVR-libc), deterministic Timer 1 display multiplexing, dual-redundant wear-leveling EEPROM storage, and ultra-low-power `PWR_DOWN` battery sleep.

---

## Table of Contents

- [Key Features](#key-features)
- [Hardware Architecture & Pinout](#hardware-architecture--pinout)
  - [MCU Pin Mapping](#mcu-pin-mapping)
  - [4-Button Analog Resistor Ladder](#4-button-analog-resistor-ladder)
  - [I²C Bus Devices](#i²c-bus-devices)
- [Firmware Architecture](#firmware-architecture)
  - [Interrupt & Timing Engine](#interrupt--timing-engine)
  - [Non-Blocking Cooperative Scheduler](#non-blocking-cooperative-scheduler)
  - [Dual Wear-Leveling Storage Engine](#dual-wear-leveling-storage-engine)
  - [Power Management & Deep Sleep](#power-management--deep-sleep)
  - [I²C Fault Tolerance & Recovery](#i²c-fault-tolerance--recovery)
- [Compile-Time Configuration & Build](#compile-time-configuration--build)
- [User Operating Guide](#user-operating-guide)
  - [Display Layout & Colon Indicators](#display-layout--colon-indicators)
  - [Button Controls & Time Mode](#button-controls--time-mode)
  - [Clock & System Settings Editor](#clock--system-settings-editor)
  - [Alarms & Repeat Schedules](#alarms--repeat-schedules)
  - [Alarm Ringing & Snooze](#alarm-ringing--snooze)
  - [Battery Deep Sleep Mode](#battery-deep-sleep-mode)
- [Factory Hardware Self-Test (`t1`–`t8`)](#factory-hardware-self-test-t1t8)
- [Error Codes & Status Messages](#error-codes--status-messages)
- [Firmware v2.3 Changelog](#firmware-v23-changelog)
- [License](#license)

---

## Key Features

- **Hardware-Timed 5-Digit Display**: 1 kHz Timer 1 CTC multiplexer (`200 Hz` full-display refresh) with `OCR1B` hardware-timed brightness control (5 levels) and ghost-free pre-blanking.
- **Software-PWM Colon LED**: 8-level (`125 Hz`) colon modulation featuring a physiological 60 BPM / 120 BPM *"lub-dub"* heartbeat on USB power, crisp power-saving blinks on battery, `0.5 Hz` snooze blink, and `4 Hz` alarm flash.
- **Dual Hardware Alarms (DS3231)**: Independent Alarm 1 and Alarm 2 with `onCE` (one-shot), `1-7` (daily), `1-5` (Mon–Fri), and `6-7` (Sat–Sun) schedules, 4-stage escalating piezo buzzer, 5-minute snooze (up to 3×), and 5-minute auto-silence.
- **Hourly Chime**: Optional double-beep at `:00` between `07:00` and `21:59`.
- **Single-Pin Drift-Tolerant Keypad**: Nearest-neighbor ADC classifier with upward-biased centers for contact oxidation tolerance, `20 ms` (4-sample) debouncing, accelerated auto-repeat, and `20 s` stuck-key / short-to-GND fault detection.
- **Auto-Detected USB / Battery Power**: Pre-charge drift test on `A7` detects whether a `100 kΩ / 100 kΩ` voltage divider is fitted, enabling automatic `PWR_DOWN` deep sleep on battery with `PCINT11` instant alarm wake.
- **Dual-Redundant Wear-Leveling EEPROM**: CRC-8 protected 16-byte records across an 8-slot internal ATmega328P ring and a 16-slot external AT24C32 ring with automatic cross-repair.
- **Built-In Factory Diagnostics**: 8-step hardware self-test (`t1`–`t8`) accessible at boot or from the settings menu.

---

## Hardware Architecture & Pinout

![Hardware Schematic](docs/schematic.svg)

### Power Bus & Battery Charging (`TP4056` + `18650` + `MT3608`)

![Power Bus Schematic](docs/power-bus.svg)

#### Why This Power-Path Architecture?

1. **Dual Schottky OR-ing (`D1` + `D2`) Prevents False `TP4056` Termination Lockout**
   A bare `TP4056` cannot distinguish between battery charging current and system load current. If the `MT3608` and LED display drew power directly from `TP4056 OUT+` while charging, the load current would keep the `TP4056` above its `C/10` termination threshold—holding the 18650 at `4.2 V` indefinitely. By OR-ing `V_USB` through **`D1`** (`~4.6–4.7 V` after Schottky drop) and `TP4056 OUT+` through **`D2`** (`<= 4.2 V`), `D1` naturally reverse-biases `D2` whenever USB is connected. The clock runs off USB while the `TP4056` sees *only* cell current and terminates cleanly; unplugging USB lets `D2` take over instantaneously with zero brownout.
2. **Protected `TP4056` (`DW01A` + `FS8205A`) Guards the 18650**
   A boost converter (`MT3608`) will keep drawing increasing current as cell voltage drops. Routing the 18650 through the `TP4056` protection MOSFETs enforces over-discharge, over-charge, and short-circuit cutoffs.
3. **`MT3608` Derated to `4.8 V` `V_BUS`**
   Setting the boost output to `4.8 V` instead of `5.0–5.2 V` gives safe voltage headroom for the `ATmega328P` (`16 MHz`), `DS3231`, and `ULN2003A` while reducing LED thermal dissipation and battery current draw—staying squarely inside the `t7` self-test pass band (`4.50 V – 5.50 V`, reading `U  48`).
4. **Upstream `100 kΩ / 100 kΩ (1/8 W)` USB Sense on `A7`**
   Tapping `V_USB` *before* `D1` guarantees an unambiguous `~2.5 V` (`~512` ADC) when USB is plugged in and `0 V` the instant it is removed (isolated from the battery/boost rail). Using `100 kΩ` resistors limits divider bleed on USB to `25 µA` (`~0.125 mW` per resistor, well below `1/8 W`) and `0 µA` on battery.

### MCU Pin Mapping

| Arduino Pin | AVR Port/Bit | Function | External Driver / Interface | Active State / Notes |
| :--- | :--- | :--- | :--- | :--- |
| **D2 – D7** | `PD2 – PD7` | Segments `a` – `f` | ULN2003 Darlington sink array | `HIGH` = Segment ON |
| **D8** | `PB0` | Segment `g` | ULN2003 Darlington sink array | `HIGH` = Segment ON |
| **D9** | `PB1` | Colon LEDs | Current-limited LED / driver | `HIGH` = ON (8-step software PWM) |
| **A0** | `PC0` | Digit 1 (Leftmost, `A`/`P`) | BC557 PNP high-side switch | `LOW` = Digit ON |
| **D13** | `PB5` | Digit 2 | BC557 PNP high-side switch | `LOW` = Digit ON |
| **D12** | `PB4` | Digit 3 | BC557 PNP high-side switch | `LOW` = Digit ON |
| **D11** | `PB3` | Digit 4 | BC557 PNP high-side switch | `LOW` = Digit ON |
| **D10** | `PB2` | Digit 5 (Rightmost) | BC557 PNP high-side switch | `LOW` = Digit ON |
| **A1** | `PC1` | Piezo Buzzer | BC547 NPN low-side driver | `HIGH` = Buzzer ON (atomic `PORTC` ops) |
| **A2** | `PC2` (`ADC2`) | 4-Button Keypad | External resistor ladder | Analog input (`DIDR0` digital buffer disabled) |
| **A3** | `PC3` (`PCINT11`) | DS3231 `SQW/INT` | `INPUT_PULLUP` | `LOW` = Alarm interrupt asserted |
| **A4 / A5** | `PC4 / PC5` | I²C Bus (`SDA` / `SCL`) | DS3231 + AT24C32 | 400 kHz Fast Mode with pull-ups |
| **A7** | `ADC7` | USB 5 V Sense | `100 kΩ / 100 kΩ` divider | `~2.5 V` (~512 ADC) = USB, `0 V` = Battery |

> [!NOTE]
> `BUZ_ON()` and `BUZ_OFF()` use single-bit `PORTC` operations, and `PORTB`/`PORTC` digit latches are pre-loaded `HIGH` before `DDR` configuration to prevent ghosting or ISR races with Digit 5 on `PC0`.

### 4-Button Analog Resistor Ladder

The keypad shares a single analog pin (`A2`) with no internal MCU pull-up (`VCC → 4.65 kΩ → A2 → 0.99 kΩ → SW1 → 2.18 kΩ → SW2 → 3.87 kΩ → SW3 → 10 kΩ → SW4`):

| Switch | Logical Button | Nominal ADC | Calibrated Center | Acceptance Window |
| :--- | :--- | :--- | :--- | :--- |
| **SW1** | `MODE` | `~176` | `185` | `±120` counts |
| **SW2** | `SET` | `~413` | `425` | `±120` counts |
| **SW3** | `UP` | `~615` | `625` | `±120` counts |
| **SW4** | `DOWN` | `~800` | `810` | `±120` counts |
| *Idle* | None | `~1023` | `> 930` | Open / idle |
| *Fault* | Short to GND | `< 90` | `< 90` (`KEY_FAULT`) | Triggers Error `E4` |

*Centers are biased `+10` to `+12` ADC counts upward to remain accurate as switch contact resistance increases over time.*

### I²C Bus Devices

| Device | 7-Bit Address | Purpose |
| :--- | :--- | :--- |
| **DS3231** | `0x68` | Timekeeping (`0x00`–`0x06`), Alarm 1/2 (`0x07`–`0x0D`), Control/Status (`0x0E`–`0x0F`), Temperature (`0x11`–`0x12`) |
| **AT24C32** | `0x57` | External 4 KB EEPROM backup ring (`0x0000`–`0x00FF`) + self-test scratchpad (`0x0FF0`–`0x0FFF`) |

---

## Firmware Architecture

### Interrupt & Timing Engine

- **`TIMER1_COMPA_vect` (1 kHz)**: CTC mode (`prescaler = 64`, `OCR1A = 249` → `1.000 ms` per slot). Blanks all digit PNPs before updating `PORTD` (`a–f`) and `PORTB` (`g`, colon), then energizes only the active digit if its segment mask is non-zero. Cycles across 5 digits (`200 Hz` refresh) and 8 colon PWM phases (`125 Hz`).
- **`TIMER1_COMPB_vect`**: Truncates the active digit and colon LED early within each `1 ms` slot using `BRIGHT_OCR[5]` (`30, 70, 120, 180, 0xFFFF` ticks × `4 µs`).
- **`WDT_vect`**: Periodic wake source (`~64 ms` or `~128 ms`) during battery `PWR_DOWN` sleep.
- **`PCINT1_vect`**: Pin-change wake on `A3` (`PCINT11`) for zero-latency DS3231 alarm wake-up from deep sleep.
- **`.init3` (`getMcusr`)**: When `ENABLE_WDT_RESET` is `1`, captures `MCUSR` reset flags into `.noinit` and disables the watchdog before `setup()` to prevent boot loops.

### Non-Blocking Cooperative Scheduler

`loop()` executes without blocking delays using rollover-safe `since(now, t)` arithmetic:
1. **Keypad polling (`5 ms`)**: 4-sample averaging, `20 ms` debounce, `EV_PRESS` / `EV_SHORT` / `EV_RELEASE` / `EV_LONG` (`2 s`) / `EV_REPEAT` (`450 ms` start, `150 ms` → `60 ms` after `2.5 s`).
2. **RTC polling (`50 ms` online, `2000 ms` offline)**: Syncs `secEdge` on second rollovers for phase-locked colon animations and triggers the hourly chime.
3. **SQW & USB polling**: Debounces `A3` (`>= 40 ms`) to dispatch alarms; polls `A7` every `500 ms` with hysteresis (`< 200` battery, `> 300` USB).
4. **Display compositor (`50 Hz`)**: Priority stack: `Active Error (E1–E8)` > `RTC Offline (E1)` > `Alarm Ringing` > `Temporary Message` > `Clock/Alarm Editor` > `Time/Alarm View`.

### Dual Wear-Leveling Storage Engine

Settings (`fmt24`, `keyBeep`, `chime`, `bright`, and `al[0..1]`) are packed into **16-byte records** (`REC_MAGIC = 0xC6`, `REC_VER = 2`) with a monotonic 16-bit sequence number (`cfgSeq`) and trailing **CRC-8** (polynomial `0x07`, seed `0xA5`):

- **Internal ATmega328P EEPROM**: `8` circular slots (`0x000`–`0x07F`), written via `EEPROM.update()` with read-back verification.
- **External AT24C32 EEPROM**: `16` circular slots (`0x0000`–`0x00FF`), written via page write with `15 ms` ACK polling and read-back verification.
- **Boot Reconciliation**: Compares both rings using wraparound-safe signed 16-bit sequence difference; automatically repairs the stale or missing copy (`"rESt"` shown if internal EEPROM was restored from external backup).
- **Deferred Writes**: Brightness adjustments batch-write after `3 s` of idle (`SAVE_IDLE_MS`) or immediately before entering deep sleep.

### Power Management & Deep Sleep

When `usbSenseOn` is active and USB is unplugged (`A7 < 200`), the clock enters `SLEEP_MODE_PWR_DOWN` after `4 s` (`AWAKE_MS`) of inactivity:
- Stops Timer 1 and blanks all segment/digit pins.
- Disables the ADC (`power_adc_disable()`) and Brown-Out Detector (`sleep_bod_disable()`).
- Gates unused peripherals at boot (`SPI`, `Timer 2`, `USART0`).
- Wakes every `~64 ms` via WDT to sample the keypad (with a `1.5 ms` glitch double-check) and every `~1 s` (`16` WDT cycles) to check for USB reconnection, or wakes instantly via `PCINT11` when an alarm fires.

### I²C Fault Tolerance & Recovery

- Configures `Wire` at `400 kHz` with `Wire.setWireTimeout(3000, true)` (when supported by the AVR core).
- If `SDA` is held `LOW` (e.g., MCU reset mid-transaction), `i2cRecover()` disables `TWCR`, bit-bangs up to 9 `SCL` clock pulses, issues a `STOP` condition, and re-initializes `Wire`.

---

## Compile-Time Configuration & Build

Edit the `#define` options at the top of [5digitclock.ino](file:///d:/5segment-RTC-Alram-clock/5digitclock/5digitclock.ino#L53-L71) before compiling:

| Option / Constant | Default | Description |
| :--- | :--- | :--- |
| `ENABLE_WDT_RESET` | `0` | `1` enables 2 s hardware watchdog reset (`E6`). **Use only with Optiboot bootloader.** |
| `USB_SENSE_MODE` | `1` | `0` = Always on, `1` = Auto-detect `A7` divider, `2` = Force `A7` sense on |
| `SLEEP_WDT_PERIOD` | `2` | Deep-sleep WDT wake interval: `2` (`~64 ms`) or `3` (`~128 ms`) |
| `SELFTEST_AT_BOOT` | `1` | `1` allows holding `SET` during power-up lamp test to enter self-test |
| `SERIAL_LOG` | `0` | `0` = Production (saves ~160 B SRAM / ~1.5 KB Flash), `1` = 115200 baud self-test log |
| `CHIME_FROM_H` / `CHIME_TO_H` | `7` / `22` | Hourly chime active window (`07:00` – `21:59`) |
| `AWAKE_MS` | `4000` | Battery mode display on-time after last keypress |
| `LONG_MS` | `2000` | Long-press hold threshold |
| `SNOOZE_MIN` / `MAX_SNOOZE` | `5` / `3` | 5-minute snooze, maximum 3 snoozes per alarm session |
| `RING_MAX_MS` | `300000` | Auto-silence unattended alarm after 5 minutes |

**Building & Flashing**:
1. Open [5digitclock/5digitclock.ino](file:///d:/5segment-RTC-Alram-clock/5digitclock/5digitclock.ino) in the Arduino IDE (or use `arduino-cli`).
2. Select **Board**: `Arduino Pro or Pro Mini` and **Processor**: `ATmega328P (5V, 16 MHz)`.
3. Compile and upload via FTDI/USB-UART (no external libraries required).

---

## User Operating Guide

### Display Layout & Colon Indicators

- **12-Hour Mode**: `[A/P] [H1] [H2] : [M1] [M2]` (e.g., `A02:34`, `P11:05`)
- **24-Hour Mode**: `[   ] [H1] [H2] : [M1] [M2]` (e.g., ` 14:30`, ` 00:05`)

| Power / State | No Alarm Armed | Alarm Armed |
| :--- | :--- | :--- |
| **USB Power** | Smooth `60 BPM` heartbeat (*lub-dub*) | `120 BPM` double-beat heartbeat |
| **Battery Power** | Crisp `1 Hz` blink (`0.5 s` ON / `0.5 s` OFF) | Crisp double-flash every second |
| **Snoozing** | Slow `0.5 Hz` blink (`1 s` ON / `1 s` OFF) | — |
| **Alarm Ringing** | Rapid `4 Hz` flash (display alternates Time & `AL  1`/`AL  2`) | — |

### Button Controls & Time Mode

- **`UP` (Tap)**: Cycles 3-second info sub-views:
  1. **Date**: `dDD:MM` (e.g., `d05:12`)
  2. **Year**: `yYYYY` (e.g., `y2026`)
  3. **Temperature**: `tXX:XC` (e.g., `t27:5C`, `-12:5C`; colon acts as decimal point)
  4. **Power Source**: ` USb ` or ` bAt ` *(shown only if USB sense is active)*
- **`DOWN` (Tap)**: Cycles brightness `1`–`5` (`br  1` … `br  5`); auto-saves after `3 s`.
- **`MODE` (Tap)**: Cycles screens `Time → Alarm 1 → Alarm 2 → Time` (auto-returns after `30 s` idle).
- **`SET` (Hold 2 s)**: Enters Clock & System Settings Editor.

### Clock & System Settings Editor

Hold **`SET` (2 s)** from Time Mode. Tap **`SET`** to step through fields `0`–`8`, **`UP`/`DOWN`** to adjust (hold for accelerated repeat):

| Step | Setting | Display | Notes |
| :--- | :--- | :--- | :--- |
| `0` | Time Format | ` 12H ` / ` 24H ` | Toggle 12-hour or 24-hour display |
| `1` | Hours | `HH:MM` (hours blink) | Adjusted internally `0`–`23` |
| `2` | Minutes | `HH:MM` (mins blink) | `0`–`59` |
| `3` | Day | `dDD:MM` (day blinks) | Clamped to month & leap year |
| `4` | Month | `dDD:MM` (month blinks) | `1`–`12` |
| `5` | Year | `yYYYY` | `2020`–`2099` |
| `6` | Key Beep | `bEP 1` / `bEP 0` | Tactile button click audio |
| `7` | Hourly Chime | `Ch  1` / `Ch  0` | Double-beep at `:00` (`07:00`–`21:59`) |
| `8` | Self-Test | `tESt ` | Tap **`UP`** to launch `t1`–`t8` diagnostics |

- **Hold `SET` (2 s)** at any step: Saves time (seconds reset to `:00`) and settings, shows `donE`.
- **Tap/Hold `MODE`** or **15 s idle**: Cancels and discards unsaved changes.

### Alarms & Repeat Schedules

In **`AL  1`** or **`AL  2`** view (steady colon = ON, colon off = OFF):
- **Tap `UP` / `DOWN`**: Toggles alarm ON (` on`) or OFF (` oFF`) and cancels any pending snooze for that alarm.
- **Tap `SET`**: Plays a 3-second summary (`AL  1` → `on`/`oFF` → repeat schedule).
- **Hold `SET` (2 s)**: Opens the 3-step Alarm Editor (`Hour` → `Minute` → `Repeat`):
  - `onCE`: Once only (auto-disables after ringing)
  - `1-7`: Every day (Mon–Sun)
  - `1-5`: Weekdays only (Mon–Fri)
  - `6-7`: Weekends only (Sat–Sun)
- **Hold `SET` (2 s)** to save & enable: Displays countdown until next ring (`XXhYY` under 48 h, `dXhYY` for 2+ days).

### Alarm Ringing & Snooze

- **Tap ANY button**: **Snooze** for `5` minutes (`Sn  1` … `Sn  3`, max 3 per session).
- **Hold ANY button (2 s)**: **Stop** and silence the alarm completely (also works in one continuous press-and-hold motion).

### Battery Deep Sleep Mode

On battery power, the display turns off after `4 s` of inactivity. Press **any button** to wake the display for `4 s`. Hardware alarms wake the clock automatically via the DS3231 `SQW` interrupt.

---

## Factory Hardware Self-Test (`t1`–`t8`)

Launch by **holding `SET` during the 0.9 s power-up lamp test (`88888:`)**, or from **Clock Editor Step 8 (`tESt ` → tap `UP`)**. Refused with `bUSy` if an alarm or snooze is due within `10` minutes.

| Test | Target | Procedure & Pass Criteria |
| :--- | :--- | :--- |
| **`t1`** | Display | Sweeps segments `a–g`, digits `1–5`, colon, `0–9`, `88888:`. Prompt `dISP`: `UP`=PASS, `DOWN`=FAIL, `MODE`=SKIP. |
| **`t2`** | Buzzer | Plays 3-tone sequence (`bEEP`). Prompt `bEEP`: `UP`=PASS, `DOWN`=FAIL, `MODE`=SKIP. |
| **`t3`** | Keypad | Checks idle `ADC > 950`, then prompts `PrS 1`…`PrS 4` in order (`MODE`, `SET`, `UP`, `DOWN`). |
| **`t4`** | DS3231 RTC | Verifies I²C response, `OSF == 0`, live seconds tick within `2.2 s`, and temp in `-20..+70 °C`. |
| **`t5`** | SQW Interrupt | Arms a `+2 s` test alarm on `A3`, verifies `SQW` pulls `LOW` and releases `HIGH` on clear. |
| **`t6`** | EEPROM | Nondestructively tests internal tail byte + ring validity, then AT24C32 scratchpad (`0x0FF0`) + ring sync (`nonE` if absent). |
| **`t7`** | VCC Rail | Measures VCC via internal `1.1 V` bandgap (`U  XX` in `0.1 V`); passes if `4.50 V – 5.50 V`. |
| **`t8`** | USB Sense | Displays raw `A7` ADC count (`USXXX`); passes if plausible (`nonE` if disabled/absent). |

---

## Error Codes & Status Messages

| Code | Meaning & Recovery |
| :--- | :--- |
| **`E1`** | DS3231 RTC not responding on I²C (check `SDA`/`SCL` wiring and RTC power). |
| **`E2`** | RTC Oscillator Stop Flag (`OSF=1`) detected at boot (dead coin cell / first boot) — opens Clock Editor automatically. |
| **`E3`** | RTC returned out-of-range/corrupt BCD time data for 10 consecutive reads (check I²C pull-ups / noise). |
| **`E4`** | Keypad fault: `A2` shorted to GND (`ADC < 90`) or a button stuck/held `>= 20 s`. |
| **`E5`** | EEPROM settings corrupted and reset to factory defaults. |
| **`E6`** | Watchdog timer reset occurred after a firmware hang (only when `ENABLE_WDT_RESET = 1`). |
| **`E7`** | DS3231 `SQW` pin stuck `LOW` after 3 flag-clear attempts; alarms disabled until fault clears. |
| **`E8`** | `A7` USB sense divider reading out of plausible range for 10 consecutive polls; clock stays awake as failsafe. |

| Status Message | Meaning |
| :--- | :--- |
| **`donE `** | Clock time and system settings saved. |
| **`rESt `** | Internal EEPROM was blank/damaged and automatically restored from AT24C32 backup. |
| **`bUSy `** | Menu self-test blocked because an alarm or snooze is due within 10 minutes. |
| **`br  X`** | Display brightness changed (`1`–`5`). |
| **`Sn  X`** | Alarm snoozed for 5 minutes (`1`–`3`). |
| **`-----`** | Waiting for first valid time read from DS3231. |

---

## Firmware v2.3 Changelog

1. **Snooze Tap Fallthrough Fix**: Emits `EV_SHORT` before `EV_RELEASE` in `pollKeys()` and swallows post-snooze `EV_SHORT`/`EV_REPEAT` events in `onKeyEvent()` so tapping `MODE` to snooze never accidentally enters Alarm 1 view.
2. **Pending Snooze Cancellation**: Toggling an alarm off, editing an alarm, or saving a new clock time cleanly cancels any pending snooze for that alarm.
3. **Repeat Label Alignment**: Centered `"1-7"` at digit position 1 to align with `"1-5"`, `"6-7"`, and `"onCE"`.
4. **Simultaneous `"onCE"` Handling & 16-Bit Heartbeat Math**: Ensures a one-shot alarm sharing a minute with another alarm still disables itself; replaced 32-bit divisions in `heartbeat()` with 16-bit integer math.

---

## License

This project is licensed under the **GNU General Public License v3.0** — see [LICENSE](file:///d:/5segment-RTC-Alram-clock/LICENSE) for details.
