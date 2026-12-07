// =====================================================================
//  CASIO-STYLE 4-BUTTON LED CLOCK  -  firmware v2.3
//  Platform: Arduino Pro Mini (ATmega328P, 5 V / 16 MHz). Libraries: Wire + EEPROM only.
//
//  HARDWARE CIRCUIT DESIGN:
//  ------------------------
//  Pins : D2-D8  Segments a-g    (HIGH = ON, driven via ULN2003 Darlington array)
//         D9     Colon LEDs      (HIGH = ON, software-PWM brightness modulated)
//         D10-D13 + A0 Digits 1-5 (Active LOW via BC557 PNP high-side switches)
//         A1     Buzzer driver   (Active HIGH via BC547 NPN transistor)
//         A2     Keypad ladder   (Analog input, external resistor ladder, no MCU pullup)
//         A3     DS3231 SQW pin  (Active LOW alarm interrupt, INPUT_PULLUP)
//         A4/A5  I2C Bus         (DS3231 RTC @ 0x68 + AT24C32 EEPROM @ 0x57)
//         A7     USB Sense       (Analog divider 100k/100k monitoring 5V rail)
//
//  KEYPAD LADDER (VCC -> 4.65k -> A2 -> 0.99k -> SW1 -> 2.18k -> SW2 -> 3.87k -> SW3 -> 10k -> SW4):
//  -------------------------------------------------------------------------------------------------
//  SW1 -> MODE   (Measured ~176 | Cycles views: Time -> Alarm 1 -> Alarm 2 -> Time; cancels edit)
//  SW2 -> SET    (Measured ~413 | Tap: advance edit field; Hold: enter/save time or alarm config)
//  SW3 -> UP     (Measured ~615 | Increment field; toggle info views: Date -> Year -> Temp -> Power)
//  SW4 -> DOWN   (Measured ~800 | Decrement field; cycle display brightness 1 to 5)
//
//  v2.3 FIXES & REFINEMENTS:
//  -------------------------
//  1. Snooze Tap Fallthrough Fix: Push EV_SHORT before EV_RELEASE in pollKeys() and
//     swallow post-snooze EV_SHORT/EV_REPEAT events in onKeyEvent() so tapping MODE
//     to snooze never accidentally enters Alarm 1 view.
//  2. Pending Snooze Cancellation: Toggling an alarm off, editing an alarm, or saving
//     a new clock time now cancels any pending snooze for that alarm cleanly.
//  3. Repeat Label Alignment: Centered "1-7" at digit position 1 to match "1-5", "6-7",
//     and "onCE".
//  4. Simultaneous "onCE" Alarm Handling & 16-bit Heartbeat Math: Ensures a one-shot
//     alarm sharing a minute with another alarm still disables itself; replaced 32-bit
//     divisions in heartbeat() with 16-bit integer math.
// =====================================================================
#include <Wire.h>
#include <EEPROM.h>
#include <avr/pgmspace.h>
#include <avr/sleep.h>
#include <avr/wdt.h>
#include <avr/power.h>
#include <avr/interrupt.h>

// Forward declarations for Arduino auto-prototype generator
struct Tm;
struct AlarmCfg;
struct Settings;
struct KeyEv;
struct EdClock;
struct EdAlarm;
struct Scan;

// ------------------------------ OPTIONS ------------------------------
#define ENABLE_WDT_RESET 0     // 1 = Watchdog reboots clock if code hangs (Error E6).
                               //     CAUTION: Use ONLY with Optiboot bootloader; older bootloaders
                               //     will boot-loop endlessly if WDT fires without an ISP reflash.
#define USB_SENSE_MODE   1     // 0 = Off (display always on), 1 = Auto-detect A7 divider, 2 = Force on
#define SLEEP_WDT_PERIOD 2     // Battery sleep wake interval: 2 = ~64 ms (snappy key response), 3 = ~128 ms
#define SELFTEST_AT_BOOT 1     // 1 = Holding SET during power-up enters factory hardware self-test
#define SERIAL_LOG       0     // 0 = Production mode (saves ~160 B SRAM / ~1.5 KB Flash). Set to 1 for bench debug.

const uint8_t  CHIME_FROM_H = 7, CHIME_TO_H = 22;        // Hourly chime allowed between 07:00 and 21:59
const uint16_t AWAKE_MS = 4000;                          // Battery mode: display on-time after last key press
const uint16_t EDIT_TIMEOUT_MS = 15000;                  // Menus abort and discard changes after 15s idle
const uint16_t MODE_TIMEOUT_MS = 30000;                  // Alarm inspection screens return to time after 30s
const uint16_t LONG_MS = 2000;                           // Keypad hold duration required for long-press event (2s)
const uint8_t  MAX_SNOOZE = 3;                           // Maximum consecutive snoozes allowed per alarm
const uint8_t  SNOOZE_MIN = 5;                           // Snooze duration in minutes
const uint32_t RING_MAX_MS = 300000UL;                   // Alarm sounds for at most 5 minutes if unattended
const uint8_t  SELFTEST_GUARD_MIN = 10;                  // Menu self-test refused if an alarm is due within 10 min
const uint16_t SAVE_IDLE_MS = 3000;                      // Minor settings (brightness) write to EEPROM after 3s idle

// -------------------------- PINS AND PORT MASKS ----------------------
#define SEG_AF   0b11111100    // PD2-PD7 = Segments a-f (via ULN2003 high-voltage sink)
#define SEG_G    0b00000001    // PB0 = Segment g
#define DOT      0b00000010    // PB1 = Colon center dots (Arduino D9)
#define SEG_G_DP 0b00000011    // PB0 | PB1 mask for port B clearing
#define DIG_B    0b00111100    // PB2-PB5 = Digits 1-4 (active LOW high-side PNP drive)
#define DIG5     0b00000001    // PC0     = Digit 5   (active LOW high-side PNP drive)
#define BUZ_MASK 0b00000010    // PC1 = A1  Buzzer driver (HIGH = beep)
#define SQW_MASK 0b00001000    // PC3 = A3  DS3231 SQW open-drain interrupt (LOW = alarm active)
#define SDA_MASK 0b00010000    // PC4 = A4  I2C Data line
#define SCL_MASK 0b00100000    // PC5 = A5  I2C Clock line

// Atomic single-bit PORTC operations (prevents ISR race with Digit 5 on PC0):
#define BUZ_ON()  (PORTC |= BUZ_MASK)
#define BUZ_OFF() (PORTC &= ~BUZ_MASK)
#define sqwLow()  (!(PINC & SQW_MASK))
#define sdaLow()  (!(PINC & SDA_MASK))
const uint8_t PIN_BUZ = A1, PIN_KEY = A2, PIN_SQW = A3, PIN_USB = A7;

// ------------------------------ DATA STRUCTURES --------------------------------
#define REC_LEN 16
struct Tm { uint8_t s, mi, h, d, mo, dow; uint16_t y; };          // dow: 1=Mon ... 7=Sun
struct AlarmCfg { uint8_t h, m, en, rep; };                       // rep: 0 once, 1 daily, 2 Mon-Fri, 3 Sat-Sun
struct Settings { uint8_t fmt24, keyBeep, chime, bright; AlarmCfg al[2]; };
struct KeyEv { uint8_t btn, type; };
struct EdClock { uint8_t step, fmt24, h, mi, d, mo, beep, chime; uint16_t y; };
struct EdAlarm { uint8_t step, idx, h, mi, rep; };
struct Scan { bool valid, junk, legacy; uint8_t slot; uint16_t seq; uint8_t rec[REC_LEN]; };
enum { MODE_TIME = 0, MODE_AL1 = 1, MODE_AL2 = 2 };
enum { ED_NONE = 0, ED_CLOCK = 1, ED_ALARM = 2 };

// ------------------------------ BUTTONS & RESISTOR LADDER ------------------------------
enum { B_MODE = 0, B_SET = 1, B_UP = 2, B_DOWN = 3 };
const uint8_t  SW_TO_BTN[4]   PROGMEM = { B_MODE, B_SET, B_UP, B_DOWN };

// Measured nominal values: SW1=176, SW2=413, SW3=615, SW4=800.
// Centers are biased ~10-12 counts upward because switch contact oxidation only increases resistance:
const uint16_t KEY_CENTERS[4] PROGMEM = { 185, 425, 625, 810 };
const uint16_t KEY_FAULT              = 90;              // Any reading below 90 indicates short to GND
enum { EV_PRESS = 1, EV_RELEASE, EV_SHORT, EV_LONG, EV_REPEAT };

// Maps a physical switch index (0..3 from the resistor ladder) to its logical button ID (B_MODE..B_DOWN).
static inline uint8_t btnForSw(uint8_t sw) { return pgm_read_byte(&SW_TO_BTN[sw]); }

// ------------------------------ GLOBAL SYSTEM STATE ------------------------------
volatile uint8_t dispBuf[5];                      // 7-segment bitmasks for digits 1..5 (left to right), read by Timer 1 ISR
volatile uint8_t colonLvl = 0;                    // Colon LED software-PWM brightness level: 0 (off) .. 8 (100% on)

const uint16_t BRIGHT_OCR[5] PROGMEM = { 30, 70, 120, 180, 0xFFFF }; // OCR1B compare values per 1 ms tick (x4 us on-time; 0xFFFF = full duty)

Settings cfg;                                     // Active user configuration mirrored in EEPROM
uint16_t cfgSeq = 0;                              // Monotonic sequence number of the newest saved settings record
uint8_t  intNext = 0, extNext = 0;                // Next circular ring-buffer slot index (internal EEPROM / external AT24C32)
bool extPresent = false, extBehind = false, cfgDirty = false; // External EEPROM status and deferred-save flag
uint32_t lastExtTry = 0, lastRecoverMs = 0; bool haveRecovered = false; // Retry/recovery timestamps for external EEPROM and I2C

Tm nowTm = {0, 0, 0, 1, 1, 1, 2026};              // Most recently polled date/time from DS3231
bool haveTime = false, rtcOk = true, rtcBad = false, rtcLost = false, needProgram = false; // RTC validity & alarm sync flags
uint32_t secEdge = 0, lastRtcMs = 0, lastKeyMs = 0; // Timestamps for second transition, last RTC poll, and last user activity
uint8_t rtcFail = 0, rtcBadCnt = 0;               // Consecutive I2C failure and out-of-range time counters

bool usbSenseOn = false, usbPresent = true, usbFault = false; // USB divider presence, 5 V rail state, and ADC plausibility fault
#if USB_SENSE_MODE != 0
uint32_t lastUsbMs = 0; uint8_t usbBadCnt = 0;    // USB polling timer and consecutive implausible ADC counter
#endif

uint8_t mode = MODE_TIME, viewIdx = 0, edit = ED_NONE; // Active UI screen, time sub-view (0..4), and edit state
uint32_t viewUntil = 0, alInfoStart = 0; uint16_t alInfoMs = 0; // Auto-revert timers for sub-views and alarm info banner
EdClock ed; EdAlarm ea;                           // Staging buffers for clock and alarm editing sessions

char msgTxt[6] = "     "; uint32_t msgUntil = 0; bool msgColon = false, msgActive = false; // Temporary 5-char overlay message state
uint8_t errCode = 0; uint32_t errUntil = 0; bool errActive = false; // Active error overlay code (E1..E8) and expiry
int16_t tempQ = 0;                                // DS3231 temperature in quarter-degrees C (resolution = 0.25 C)

bool ringing = false, snoozing = false, pressSnoozed = false, alarmFault = false; // Alarm playback, snooze, and SQW fault states
uint8_t ringIdx = 0, snoozeIdx = 0, snoozeH = 0, snoozeM = 0, sessionSnoozes = 0, sqwStuck = 0; // Active/snoozed alarm metadata
uint32_t ringStart = 0, lastSqwMs = 0;            // Alarm ring start timestamp and SQW debounce timestamp
int8_t lastChimeKey = -1;                         // Last hour (0..23) for which the hourly chime played

// Keypad debouncer state machine:
uint8_t kStable = 4, kCand = 4, kN = 0; uint32_t kT0 = 0, kRepNext = 0, kLastPoll = 0; // 4 = idle (no key), 5 = short fault
bool kLong = false, kSwallow = false, kStuck = false; // Long-press latch, post-wake swallow, and 20s stuck-key lockout
KeyEv evq[8]; uint8_t evH = 0, evT = 0;           // 8-entry circular ring buffer for debounced button events

// Buzzer state machine (sequences stored in PROGMEM as alternating ON/OFF durations in ms, 0-terminated):
const uint16_t* bzSeq = 0; uint8_t bzIdx = 0; uint32_t bzT = 0; bool bzOnFlag = false; uint8_t bzLevel = 0;
const uint16_t SEQ_TICK[]  PROGMEM = { 12, 0 };
const uint16_t SEQ_SAVED[] PROGMEM = { 60, 80, 60, 0 };
const uint16_t SEQ_OFF[]   PROGMEM = { 300, 0 };
const uint16_t SEQ_BAD[]   PROGMEM = { 12, 70, 12, 70, 12, 0 };
const uint16_t SEQ_ERR3[]  PROGMEM = { 80, 100, 80, 100, 80, 0 };
const uint16_t SEQ_BOOT[]  PROGMEM = { 12, 0 };
const uint16_t SEQ_CHIME[] PROGMEM = { 40, 120, 40, 0 };
const uint16_t SEQ_ST[]    PROGMEM = { 15, 400, 60, 400, 200, 0 };

#if ENABLE_WDT_RESET
uint8_t mcusrCopy __attribute__((section(".noinit")));
void getMcusr(void) __attribute__((naked)) __attribute__((used)) __attribute__((section(".init3")));
// Early boot hook (.init3): captures reset flags from MCUSR and disables WDT before C runtime/setup to prevent boot loops.
void getMcusr(void) { mcusrCopy = MCUSR; MCUSR = 0; wdt_disable(); }
#endif

// =====================================================================
//  TIME DIFFERENCE & DEADLINE HELPERS (ROLLOVER SAFE)
// =====================================================================

// Returns elapsed ms since timestamp `t` relative to `now`, handling 32-bit millis() wraparound
// and clamping tiny negative jitter (within 2 s, e.g., ISR/poll skew) to 0.
static inline uint32_t since(uint32_t now, uint32_t t) {
  int32_t d = (int32_t)(now - t);
  return (d < 0 && d > -2000L) ? 0 : (uint32_t)d;
}

// Returns true while an active error banner (E1..E8) has not yet expired; clears errActive on timeout.
static bool errShowing(uint32_t now) {
  if (!errActive) return false;
  if ((int32_t)(errUntil - now) > 0) return true;
  errActive = false; return false;
}

// Returns true while a temporary status message (e.g., "donE", "Sn  1") is still within its display window.
static bool msgShowing(uint32_t now) {
  if (!msgActive) return false;
  if ((int32_t)(msgUntil - now) > 0) return true;
  msgActive = false; return false;
}

// =====================================================================
//  7-SEGMENT FONT TABLE (Bit 0=a, 1=b, 2=c, 3=d, 4=e, 5=f, 6=g)
// =====================================================================

// Converts an ASCII character into a 7-segment bitmask (a=bit0 .. g=bit6); unknown chars return 0 (blank).
static uint8_t seg(char c) {
  switch (c) {
    case '0': return 0x3F; case '1': return 0x06; case '2': return 0x5B; case '3': return 0x4F;
    case '4': return 0x66; case '5': return 0x6D; case '6': return 0x7D; case '7': return 0x07;
    case '8': return 0x7F; case '9': return 0x6F;
    case 'A': return 0x77; case 'b': return 0x7C; case 'C': return 0x39; case 'c': return 0x58;
    case 'd': return 0x5E; case 'E': return 0x79; case 'F': return 0x71; case 'H': return 0x76;
    case 'h': return 0x74; case 'I': return 0x30; case 'L': return 0x38; case 'n': return 0x54;
    case 'o': return 0x5C; case 'P': return 0x73; case 'r': return 0x50; case 'S': return 0x6D;
    case 't': return 0x78; case 'U': return 0x3E; case 'u': return 0x1C; case 'y': return 0x6E;
    case '-': return 0x40; case '_': return 0x08; case '*': return 0x63;   // '*' = degree symbol
    default:  return 0;
  }
}

// =====================================================================
//  DISPLAY MULTIPLEXER (Hardware Timer 1 CTC Engine)
// =====================================================================

// Timer 1 Compare Match A ISR (1 kHz): steps through digits 0..4 (200 Hz full-display refresh)
// and software-PWMs the colon LED across 8 phase steps (125 Hz) using colonLvl.
ISR(TIMER1_COMPA_vect) {
  static uint8_t d = 0, ph = 0;                           // d = active digit index (0..4), ph = colon PWM phase (0..7)
  PORTB |= DIG_B; PORTC |= DIG5;                          // Blank all digits first (high = PNP off, prevents ghosting)
  uint8_t p = dispBuf[d];                                 // Fetch segment mask for current digit
  PORTD = (PORTD & ~SEG_AF) | ((p & 0x3F) << 2);          // Output segments a-f onto PD2-PD7
  uint8_t b = (p >> 6) & 0x01;                            // Extract segment g onto PB0
  if (colonLvl > ph) b |= 0x02;                           // Drive colon LED (PB1 / D9) when PWM duty exceeds phase
  PORTB = (PORTB & ~SEG_G_DP) | b;                        // Update PB0 (seg g) and PB1 (colon) atomically
  if (p) {                                                // Only energize digit transistor if any segment is lit
    if (d == 0) PORTC &= ~DIG5;                    // Digit 1 (leftmost, 'A'/'P') -> Pin A0
    else        PORTB &= ~(0x20 >> (d - 1));       // Digit 2 -> D13, Digit 3 -> D12, Digit 4 -> D11, Digit 5 -> D10
  }
  if (++d >= 5) d = 0;                                    // Advance to next digit (wrap 5 -> 0)
  if (++ph >= 8) ph = 0;                                  // Advance colon PWM phase (wrap 8 -> 0)
}

// Timer 1 Compare Match B ISR: turns off the active digit and colon LED early within the 1 ms slot
// to implement hardware-timed display brightness control (BRIGHT_OCR levels 1..4; level 5 disables truncation).
ISR(TIMER1_COMPB_vect) {
  PORTB |= DIG_B; PORTC |= DIG5; PORTB &= ~DOT;           // Deactivate all digit PNPs and colon LED
}

// Watchdog interrupt handler: wakes the CPU periodically from PWR_DOWN deep sleep on battery power.
ISR(WDT_vect) {}

// Pin Change Interrupt 1 handler (Port C): wakes the CPU immediately when DS3231 SQW (A3/PCINT11) pulls LOW.
ISR(PCINT1_vect) {}

// Clamps cfg.bright to 1..5 and updates Timer 1 OCR1B atomically to apply the selected brightness level.
static void applyBright() {
  if (cfg.bright < 1 || cfg.bright > 5) cfg.bright = 4;   // Fallback to level 4 if out of range
  noInterrupts();
  OCR1B = pgm_read_word(&BRIGHT_OCR[cfg.bright - 1]);     // Load compare threshold from Flash
  interrupts();
}

// Configures and starts Timer 1 in CTC mode (/64 prescaler, 1 kHz tick) and enables both COMPA and COMPB interrupts.
static void displayStart() {
  noInterrupts();
  TCCR1A = 0; TCCR1B = _BV(WGM12) | _BV(CS11) | _BV(CS10);  // Mode 4 (CTC, top=OCR1A), prescaler = 64 (4 us/tick @ 16 MHz)
  TCNT1 = 0; OCR1A = (F_CPU / 64UL / 1000UL) - 1;           // 249 -> 250 * 4 us = 1.000 ms period (1 kHz)
  OCR1B = pgm_read_word(&BRIGHT_OCR[(cfg.bright >= 1 && cfg.bright <= 5) ? cfg.bright - 1 : 3]); // Apply current brightness
  TIFR1 = _BV(OCF1A) | _BV(OCF1B);                          // Clear pending interrupt flags before enabling
  TIMSK1 = _BV(OCIE1A) | _BV(OCIE1B);                       // Enable digit scan (A) and PWM blanking (B) ISRs
  interrupts();
}

// Halts Timer 1 multiplexing and drives all digit and segment pins to their OFF state (used before deep sleep).
static void displayStop() {
  noInterrupts(); TIMSK1 = 0; TCCR1B = 0; interrupts();     // Disable Timer 1 interrupts and stop clock
  PORTB |= DIG_B; PORTC |= DIG5; PORTD &= ~SEG_AF; PORTB &= ~SEG_G_DP; // Blank digits (HIGH) and segments/colon (LOW)
}

// Atomically copies a 5-byte segment frame `b` and colon brightness `colon` (0..8) into the live ISR display buffer.
static void setDisp(const uint8_t* b, uint8_t colon) {
  noInterrupts(); for (uint8_t i = 0; i < 5; i++) dispBuf[i] = b[i]; colonLvl = colon; interrupts();
}

// Renders a null-terminated ASCII string `s` into segment buffer `b` starting at digit index `pos` (0..4).
static void putTxt(uint8_t* b, uint8_t pos, const char* s) {
  for (uint8_t i = 0; s[i] && pos + i < 5; i++) b[pos + i] = seg(s[i]);
}

// Renders a 2-digit zero-padded decimal value `v` (00..99) into segment buffer `b` at indices `pos` and `pos + 1`.
static void put2(uint8_t* b, uint8_t pos, uint8_t v) {
  b[pos] = seg('0' + (v / 10) % 10); b[pos + 1] = seg('0' + v % 10);
}

// =====================================================================
//  DATE & TIME CALCULATION HELPERS
// =====================================================================

// Returns true if Gregorian year `y` is a leap year.
static bool isLeap(uint16_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

// Returns the number of days in month `m` (1..12) of year `y`, accounting for leap-year February.
static uint8_t dim(uint8_t m, uint16_t y) {
  static const uint8_t t[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  return (m == 2 && isLeap(y)) ? 29 : t[(m - 1) % 12];
}

// Computes the ISO day-of-week (1 = Monday .. 7 = Sunday) for date `y`-`m`-`d` using Sakamoto's algorithm.
static uint8_t dowMon1(uint16_t y, uint8_t m, uint8_t d) {          // Mon=1 .. Sun=7
  static const uint8_t t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
  if (m < 3) y--;
  uint8_t w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;   // 0 = Sunday .. 6 = Saturday
  return (w + 6) % 7 + 1;                                           // Shift so Monday = 1 .. Sunday = 7
}

// Returns true if alarm repeat schedule `rep` (0=once, 1=daily, 2=Mon-Fri, 3=Sat-Sun) permits firing on `dow` (1..7).
static bool allowedDow(uint8_t rep, uint8_t dow) {
  if (rep == 2) return dow <= 5;
  if (rep == 3) return dow >= 6;
  return true;
}

// =====================================================================
//  I2C BUS HEALTH & FAULT RECOVERY
// =====================================================================

// Initializes the hardware TWI/I2C peripheral at 400 kHz Fast Mode with a 3 ms bus timeout (if supported by core).
static void i2cInit() {
  Wire.begin(); Wire.setClock(400000);
#ifdef WIRE_HAS_TIMEOUT
  Wire.setWireTimeout(3000, true);                        // Abort hung transactions after 3000 us and reset TWI
#endif
}

// Recovers an I2C bus wedged with SDA held LOW (e.g., mid-transfer MCU reset) by bit-banging up to 9 SCL clock
// pulses followed by a STOP condition, then re-initializes Wire. Returns true if SDA was released.
static bool i2cRecover() {
  TWCR = 0;                                               // Release TWI peripheral control over PC4/PC5
  PORTC |= SDA_MASK; PORTC |= SCL_MASK;                   // Enable pull-ups / idle high state
  DDRC &= ~SDA_MASK; DDRC &= ~SCL_MASK;                   // Configure SDA and SCL as open-drain inputs
  delayMicroseconds(10);
  for (uint8_t i = 0; i < 9 && sdaLow(); i++) {           // Clock SCL up to 9 times until slave releases SDA
    PORTC &= ~SCL_MASK; DDRC |= SCL_MASK;                 // Drive SCL LOW
    delayMicroseconds(6);
    DDRC &= ~SCL_MASK; PORTC |= SCL_MASK;                 // Release SCL HIGH
    delayMicroseconds(6);
  }
  PORTC &= ~SDA_MASK; DDRC |= SDA_MASK;                   // Pull SDA LOW while SCL is HIGH
  delayMicroseconds(6);
  DDRC &= ~SDA_MASK; PORTC |= SDA_MASK;                   // Release SDA HIGH -> generates I2C STOP condition
  delayMicroseconds(6);
  i2cInit();                                              // Re-enable hardware I2C at 400 kHz
  return !sdaLow();                                       // Confirm SDA line is now idle HIGH
}

// =====================================================================
//  DS3231 REAL TIME CLOCK DRIVER
// =====================================================================
#define RTC_ADDR 0x68                                     // 7-bit I2C address of DS3231 RTC

// Converts a binary integer (0..99) to packed BCD for DS3231 registers.
static uint8_t toBcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

// Converts a packed BCD byte from DS3231 registers to binary (0..99).
static uint8_t fromBcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }

// Reads a single byte from DS3231 register `reg`; returns 0..255 on success or -1 on I2C error.
static int16_t rtcReg(uint8_t reg) {
  Wire.beginTransmission(RTC_ADDR); Wire.write(reg);
  if (Wire.endTransmission() != 0) return -1;
  if (Wire.requestFrom((uint8_t)RTC_ADDR, (uint8_t)1) != 1) return -1;
  return Wire.read();
}

// Writes `n` consecutive bytes from `d` starting at DS3231 register `reg`; returns true on ACK success.
static bool rtcPut(uint8_t reg, const uint8_t* d, uint8_t n) {
  Wire.beginTransmission(RTC_ADDR); Wire.write(reg);
  for (uint8_t i = 0; i < n; i++) Wire.write(d[i]);
  return Wire.endTransmission() == 0;
}

// Reads current time and date registers (0x00..0x06) from the DS3231 into `t` (converting 12h/24h to 24h).
// Returns: 0 = valid time, 1 = I2C communication error, 2 = out-of-range/corrupt BCD fields.
static uint8_t rtcRead(Tm& t) {
  Wire.beginTransmission(RTC_ADDR); Wire.write((uint8_t)0);
  if (Wire.endTransmission() != 0) return 1;
  if (Wire.requestFrom((uint8_t)RTC_ADDR, (uint8_t)7) != 7) return 1;
  uint8_t r[7]; for (uint8_t i = 0; i < 7; i++) r[i] = Wire.read();
  t.s = fromBcd(r[0] & 0x7F); t.mi = fromBcd(r[1] & 0x7F);
  if (r[2] & 0x40) {                                      // Handle DS3231 12-hour bit if chip was externally configured
    uint8_t h = fromBcd(r[2] & 0x1F);
    if (h == 12) h = 0;
    if (r[2] & 0x20) h += 12;                             // Bit 5 = PM indicator in 12h mode
    t.h = h;
  } else {
    t.h = fromBcd(r[2] & 0x3F);                           // Standard 24-hour register format
  }
  t.d = fromBcd(r[4] & 0x3F); t.mo = fromBcd(r[5] & 0x1F); t.y = 2000 + fromBcd(r[6]);
  if (t.s > 59 || t.mi > 59 || t.h > 23 || t.mo < 1 || t.mo > 12 || t.d < 1 || t.d > dim(t.mo, t.y)) return 2;
  t.dow = dowMon1(t.y, t.mo, t.d);                        // Derive reliable ISO weekday instead of trusting RTC DOW reg
  return 0;
}

// Writes a new 24-hour time and date to the DS3231 and clears the Oscillator Stop Flag (OSF) and alarm flags.
static bool rtcWriteTime(uint8_t h, uint8_t mi, uint8_t s, uint8_t d, uint8_t mo, uint16_t y) {
  uint8_t dowSun1 = dowMon1(y, mo, d) % 7 + 1;            // Map Mon=1..Sun=7 to DS3231 Sun=1..Sat=7
  uint8_t b[7] = { toBcd(s), toBcd(mi), toBcd(h), dowSun1, toBcd(d), toBcd(mo), toBcd(y - 2000) };
  if (!rtcPut(0x00, b, 7)) return false;
  int16_t st = rtcReg(0x0F);
  if (st >= 0) { uint8_t v = st & ~0x83; rtcPut(0x0F, &v, 1); }     // Clear OSF (bit 7) + A2F/A1F (bits 1..0)
  return true;
}

// Reads the DS3231 internal temperature sensor (registers 0x11..0x12) into `q` in quarter-degrees C
// (e.g., 110 = 27.5 C). Register 0x11 = signed whole degrees; top two bits of 0x12 = +0.25 C steps.
static bool rtcTempQ(int16_t& q) {
  Wire.beginTransmission(RTC_ADDR); Wire.write((uint8_t)0x11);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom((uint8_t)RTC_ADDR, (uint8_t)2) != 2) return false;
  uint8_t msb = Wire.read(), lsb = Wire.read();
  q = (int16_t)((int8_t)msb) * 4 + (lsb >> 6);
  return true;
}

// Programs DS3231 hardware Alarm 1 and Alarm 2 registers (matching HH:MM daily, with seconds=0 on Alarm 1),
// configures INTCN + A1IE/A2IE on register 0x0E so SQW asserts LOW on match, and clears pending flags.
// Active snooze overrides the snoozed alarm's scheduled target with (snoozeH, snoozeM).
static bool programAlarms() {
  uint8_t ctrl = 0x04;                                              // INTCN=1: SQW/INT pin acts as active-LOW alarm interrupt
  bool ok = true;
  for (uint8_t i = 0; i < 2; i++) {
    bool en; uint8_t h, m;
    if (snoozing && snoozeIdx == i) { en = true; h = snoozeH; m = snoozeM; } // Substitute snooze target if active
    else { en = cfg.al[i].en && !alarmFault; h = cfg.al[i].h; m = cfg.al[i].m; }
    if (i == 0) { uint8_t a[4] = { 0x00, toBcd(m), toBcd(h), 0x80 }; ok &= rtcPut(0x07, a, 4); } // Alarm 1: match s=0, m, h (DY/DT masked)
    else        { uint8_t a[3] = { toBcd(m), toBcd(h), 0x80 };       ok &= rtcPut(0x0B, a, 3); } // Alarm 2: match m, h (DY/DT masked)
    if (en) ctrl |= (i == 0) ? 0x01 : 0x02;                         // Enable A1IE or A2IE bit
  }
  ok &= rtcPut(0x0E, &ctrl, 1);                                     // Write Control register
  int16_t st = rtcReg(0x0F);
  if (st >= 0) { uint8_t v = st & ~0x03; ok &= rtcPut(0x0F, &v, 1); } // Clear A1F/A2F flags so SQW releases immediately
  return ok;
}

// =====================================================================
//  SETTINGS STORAGE: DUAL WEAR-LEVELING RING BUFFER ENGINE
// =====================================================================
#define EXT_ADDR     0x57                                 // 7-bit I2C address of AT24C32 external EEPROM
#ifndef REC_LEN
#define REC_LEN      16                                   // Fixed 16-byte record size (matches AT24C32 half-page)
#endif
#define INT_SLOTS    8                                    // 8 circular slots in internal AVR EEPROM (bytes 0..127)
#define EXT_SLOTS    16                                   // 16 circular slots in external AT24C32 (0x0000..0x00FF)
#define INT_BASE     0                                    // Starting byte address in internal EEPROM
#define EXT_BASE     0x0000                               // Starting byte address in external AT24C32
#define EXT_SCRATCH  0x0FF0                               // 16-byte scratchpad in AT24C32 used by self-test t6
#define REC_MAGIC    0xC6                                 // Record header magic byte identifying valid v2 records
#define REC_VER      2                                    // Record schema version

// Computes CRC-8 (polynomial 0x07, seed 0xA5) over `n` bytes starting at `p`.
static uint8_t crc8(const uint8_t* p, uint8_t n) {
  uint8_t c = 0xA5;
  while (n--) {
    c ^= *p++;
    for (uint8_t i = 0; i < 8; i++) c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x07) : (uint8_t)(c << 1);
  }
  return c;
}

// Serializes global `cfg` and sequence number `seq` into a 16-byte wear-leveling record `r` with CRC-8.
static void recEncode(uint8_t* r, uint16_t seq) {
  r[0] = REC_MAGIC; r[1] = REC_VER; r[2] = seq & 0xFF; r[3] = seq >> 8; // Magic, version, little-endian sequence number
  r[4] = (cfg.fmt24 & 1) | ((cfg.keyBeep & 1) << 1) | ((cfg.chime & 1) << 2); // Packed boolean option flags
  r[5] = cfg.bright;                                      // Display brightness (1..5)
  for (uint8_t i = 0; i < 2; i++) {                       // Alarm 1 and Alarm 2 parameters (4 bytes each)
    r[6 + i * 4] = cfg.al[i].h; r[7 + i * 4] = cfg.al[i].m;
    r[8 + i * 4] = cfg.al[i].en; r[9 + i * 4] = cfg.al[i].rep;
  }
  r[14] = 0; r[15] = crc8(r, 15);                         // Reserved byte + trailing CRC-8 checksum
}

// Validates and unpacks a 16-byte record `r` into `seq` and `s`; returns false on bad magic, CRC, or out-of-range fields.
static bool recDecode(const uint8_t* r, uint16_t& seq, Settings& s) {
  if (r[0] != REC_MAGIC || r[1] != REC_VER || r[15] != crc8(r, 15)) return false; // Verify header & checksum
  if (r[4] & 0xF8) return false;                          // Reject records with undefined upper flag bits set
  s.fmt24 = r[4] & 1; s.keyBeep = (r[4] >> 1) & 1; s.chime = (r[4] >> 2) & 1;
  s.bright = r[5]; if (s.bright < 1 || s.bright > 5) return false;
  for (uint8_t i = 0; i < 2; i++) {
    s.al[i].h = r[6 + i * 4]; s.al[i].m = r[7 + i * 4]; s.al[i].en = r[8 + i * 4]; s.al[i].rep = r[9 + i * 4];
    if (s.al[i].h >= 24 || s.al[i].m >= 60 || s.al[i].en > 1 || s.al[i].rep > 3) return false; // Range-check fields
  }
  seq = r[2] | ((uint16_t)r[3] << 8);
  return true;
}

// Probes the I2C bus for the presence of the AT24C32 external EEPROM; returns true if it ACKs.
static bool extProbe() { Wire.beginTransmission(EXT_ADDR); return Wire.endTransmission() == 0; }

// Reads `n` sequential bytes starting at 16-bit address `a` from the AT24C32 into `b`; returns false on I2C failure.
static bool extReadBytes(uint16_t a, uint8_t* b, uint8_t n) {
  Wire.beginTransmission(EXT_ADDR);
  Wire.write((uint8_t)(a >> 8)); Wire.write((uint8_t)(a & 0xFF)); // 16-bit big-endian memory address
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom((uint8_t)EXT_ADDR, n) != n) return false;
  for (uint8_t i = 0; i < n; i++) b[i] = Wire.read();
  return true;
}

// Writes `n` bytes (within a single 32-byte page) to AT24C32 at address `a` and polls ACK up to 15 ms for write completion.
static bool extPageWrite(uint16_t a, const uint8_t* b, uint8_t n) {
  Wire.beginTransmission(EXT_ADDR);
  Wire.write((uint8_t)(a >> 8)); Wire.write((uint8_t)(a & 0xFF));
  for (uint8_t i = 0; i < n; i++) Wire.write(b[i]);
  if (Wire.endTransmission() != 0) return false;
  uint32_t t0 = millis();
  for (;;) {                                              // Acknowledge polling: chip NACKs while internal write cycle runs
    Wire.beginTransmission(EXT_ADDR);
    if (Wire.endTransmission() == 0) return true;
    if (since(millis(), t0) >= 15) return false;          // AT24C32 max tWR is ~10 ms; 15 ms guards against hang
  }
}

// Writes a 16-byte settings record `rec` to AT24C32 ring slot `slot` and verifies it via read-back comparison.
static bool extWriteRec(uint8_t slot, const uint8_t* rec) {
  uint16_t a = EXT_BASE + (uint16_t)slot * REC_LEN; uint8_t chk[REC_LEN];
  if (!extPageWrite(a, rec, REC_LEN)) return false;
  if (!extReadBytes(a, chk, REC_LEN)) return false;
  return memcmp(chk, rec, REC_LEN) == 0;
}

// Writes a 16-byte settings record `rec` to internal ATmega EEPROM ring slot `slot` using EEPROM.update(), then verifies.
static bool intWrite(uint8_t slot, const uint8_t* rec) {
  uint16_t a = INT_BASE + (uint16_t)slot * REC_LEN; bool ok = true;
  for (uint8_t i = 0; i < REC_LEN; i++) EEPROM.update(a + i, rec[i]); // update() skips unchanged bytes to save wear
  for (uint8_t i = 0; i < REC_LEN; i++) if (EEPROM.read(a + i) != rec[i]) ok = false;
  return ok;
}

// Clears a Scan accumulator struct before scanning a ring buffer.
static void scanReset(Scan& s) { memset(&s, 0, sizeof(s)); }

// Feeds one raw 16-byte slot `r` at index `slot` into `s`, tracking the newest sequence number, legacy v1 records, or junk.
static void scanFeed(Scan& s, uint8_t slot, const uint8_t* r) {
  bool allFF = true;
  for (uint8_t i = 0; i < REC_LEN; i++) if (r[i] != 0xFF) { allFF = false; break; }
  if (allFF) return;                                      // Erased/unwritten EEPROM slot (0xFF) is ignored
  uint16_t q; Settings tmp;
  if (recDecode(r, q, tmp)) {
    if (!s.valid || (int16_t)(q - s.seq) > 0) {           // Signed 16-bit diff handles cfgSeq wraparound cleanly
      s.valid = true; s.slot = slot; s.seq = q; memcpy(s.rec, r, REC_LEN);
    }
  } else if (slot == 0 && r[0] == 0xC5 && r[1] == 1) {
    s.legacy = true;                                      // Recognize clean v1 firmware slot so it won't trigger Error E5
  } else {
    s.junk = true;                                        // Corrupt/unrecognized non-FF data present
  }
}

// Scans all INT_SLOTS in internal ATmega EEPROM and populates `s` with the newest valid record found.
static void scanInt(Scan& s) {
  uint8_t r[REC_LEN]; scanReset(s);
  for (uint8_t i = 0; i < INT_SLOTS; i++) {
    for (uint8_t j = 0; j < REC_LEN; j++) r[j] = EEPROM.read(INT_BASE + i * REC_LEN + j);
    scanFeed(s, i, r);
  }
}

// Scans all EXT_SLOTS in external AT24C32 EEPROM into `s`; resets `s` and returns false if an I2C read fails.
static bool scanExt(Scan& s) {
  uint8_t r[REC_LEN]; scanReset(s);
  for (uint8_t i = 0; i < EXT_SLOTS; i++) {
    if (!extReadBytes(EXT_BASE + (uint16_t)i * REC_LEN, r, REC_LEN)) { scanReset(s); return false; }
    scanFeed(s, i, r);
  }
  return true;
}

// Resets active `cfg` to factory defaults (12h, keyBeep ON, chime OFF, bright 4, AL1 07:00 OFF daily, AL2 19:00 OFF once).
static void defaultSettings() {
  cfg.fmt24 = 0; cfg.keyBeep = 1; cfg.chime = 0; cfg.bright = 4;
  cfg.al[0] = { 7, 0, 0, 1 }; cfg.al[1] = { 19, 0, 0, 0 };
}

// Immediately increments `cfgSeq` and writes current `cfg` to the next internal and external EEPROM ring slots.
static void saveNow() {
  cfgSeq++; uint8_t rec[REC_LEN]; recEncode(rec, cfgSeq);
  intWrite(intNext, rec); intNext = (intNext + 1) % INT_SLOTS;
  if (extPresent) {
    if (extWriteRec(extNext, rec)) { extNext = (extNext + 1) % EXT_SLOTS; extBehind = false; }
    else extBehind = true;                                // Mark external copy stale so loop() retries later
  }
  cfgDirty = false;
}

// Flags `cfg` as modified so minor changes (like brightness stepping) are batch-written after SAVE_IDLE_MS.
static void markDirty() { cfgDirty = true; }

// Attempts to sync a pending `cfg` record to the external AT24C32 when `extBehind` is set.
static void retryExtSave() {
  uint8_t rec[REC_LEN]; recEncode(rec, cfgSeq);
  if (extWriteRec(extNext, rec)) { extNext = (extNext + 1) % EXT_SLOTS; extBehind = false; }
}

// Loads settings at boot by reconciling internal and external EEPROM rings, auto-repairing whichever copy is older/missing.
// Returns: 0 = OK, 1 = fresh defaults written (blank/legacy), 2 = defaults written after corruption (triggers E5),
//          3 = restored from external backup chip (shows "rESt").
static uint8_t loadSettings() {
  Scan si, se; scanInt(si); scanReset(se);
  extPresent = extProbe();
  if (extPresent && !scanExt(se)) extBehind = true;
  bool repairInt = false, repairExt = false; uint8_t code = 0; const Scan* win = 0;
  if (si.valid && se.valid) {                             // Both copies valid: pick higher sequence number
    int16_t d = (int16_t)(si.seq - se.seq);
    win = (d >= 0) ? &si : &se;
    if (d < 0) repairInt = true;
    else if (d > 0 || memcmp(si.rec, se.rec, REC_LEN)) repairExt = true;
  } else if (si.valid) {                                  // Only internal valid: mirror to external if present
    win = &si; repairExt = extPresent && !extBehind;
  } else if (se.valid) {                                  // Only external valid: restore internal and notify user
    win = &se; repairInt = true; code = 3;
  }
  if (win) {
    Settings tmp; recDecode(win->rec, cfgSeq, tmp); cfg = tmp;
    intNext = si.valid ? (si.slot + 1) % INT_SLOTS : 0;
    extNext = se.valid ? (se.slot + 1) % EXT_SLOTS : 0;
    uint8_t rec[REC_LEN]; memcpy(rec, win->rec, REC_LEN);
    if (repairInt) { intWrite(intNext, rec); intNext = (intNext + 1) % INT_SLOTS; }
    if (repairExt) { if (extWriteRec(extNext, rec)) extNext = (extNext + 1) % EXT_SLOTS; else extBehind = true; }
    return code;
  }
  defaultSettings(); cfgSeq = 0; intNext = 0; extNext = 0; // Neither ring had valid data: initialize factory defaults
  uint8_t r = (si.junk || se.junk) ? 2 : 1;               // Report E5 only if unexpected corrupt data was seen
  saveNow();
  return r;
}

// =====================================================================
//  BUZZER ENGINE (NON-BLOCKING, PROGMEM SEQUENCES)
// =====================================================================

// Drives the piezo buzzer pin (A1) ON or OFF only when state changes, caching `bzLevel` to avoid redundant port writes.
static inline void bzSet(uint8_t on) {
  if (on == bzLevel) return;
  bzLevel = on;
  if (on) BUZ_ON(); else BUZ_OFF();
}

// Starts non-blocking playback of a PROGMEM tone sequence `s` (ignored while an alarm is actively ringing).
static void bzPlay(const uint16_t* s) {
  if (ringing) return;
  bzSeq = s; bzIdx = 0; bzT = millis(); bzOnFlag = true; bzSet(1);
}

// Immediately silences the buzzer and cancels any active tone sequence.
static void bzStop() { bzSeq = 0; bzSet(0); }

// Computes the 4-stage escalating alarm buzzer gate (true = beep ON) for elapsed ring time `e` (ms):
// 0-20s: gentle 15ms/2s ping; 20-40s: 50ms/1s; 40-60s: double-beep/1s; 60s+: continuous rapid pulse.
static bool alarmPattern(uint32_t e) {
  if (e < 20000UL) return (e % 2000) < 15;
  if (e < 40000UL) return (e % 1000) < 50;
  if (e < 60000UL) { uint16_t p = e % 1000; return p < 100 || (p >= 200 && p < 300); }
  return ((e % 1000) % 250) < 150;
}

// Advances the non-blocking buzzer state machine (called frequently from loop() and self-test waits).
static void bzUpdate(uint32_t now) {
  if (ringing) { bzSet(alarmPattern(since(now, ringStart)) ? 1 : 0); return; } // Alarm ring overrides short UI tones
  if (!bzSeq) return;
  uint16_t dur = pgm_read_word(&bzSeq[bzIdx]);            // Read current segment duration (ms) from Flash
  if (since(now, bzT) >= dur) {
    bzIdx++; bzT = now;
    if (pgm_read_word(&bzSeq[bzIdx]) == 0) { bzStop(); return; } // 0-ms terminator ends sequence
    bzOnFlag = !bzOnFlag; bzSet(bzOnFlag ? 1 : 0);        // Alternate ON/OFF on each array element
  }
}

// =====================================================================
//  KEYPAD ENGINE (NEAREST-NEIGHBOR DRIFT-TOLERANT CLASSIFIER)
// =====================================================================

// Averages 4 consecutive ADC readings from the keypad resistor ladder on A2 to suppress noise.
static uint16_t readKeyAdc() {
  uint16_t s = 0;
  for (uint8_t i = 0; i < 4; i++) s += analogRead(PIN_KEY);
  return s >> 2;
}

// Classifies an averaged ADC reading `a` (0..1023) using nearest-neighbor matching against PROGMEM KEY_CENTERS.
// Returns: 0..3 = switch index SW1..SW4, 4 = idle/no key, 5 = short-to-GND fault (< KEY_FAULT).
static uint8_t classifyKey(uint16_t a) {
  if (a < KEY_FAULT) return 5;                           // Short circuit fault (< ~0.44 V)
  if (a > 930)       return 4;                           // Open / idle (near VCC)

  uint8_t best = 4;
  uint16_t minDiff = 0xFFFF;
  for (uint8_t i = 0; i < 4; i++) {
    uint16_t ctr = pgm_read_word(&KEY_CENTERS[i]);
    uint16_t diff = (a > ctr) ? (a - ctr) : (ctr - a);
    if (diff < minDiff) {
      minDiff = diff;
      best = i;
    }
  }
  return (minDiff < 120) ? best : 4;                     // Accept only within +/-120 counts of expected ladder center
}

// Enqueues button event `(b, t)` into the 8-slot circular keypad queue; silently drops if full.
static void evPush(uint8_t b, uint8_t t) {
  uint8_t n = (evH + 1) & 7;
  if (n == evT) return;
  evq[evH].btn = b; evq[evH].type = t; evH = n;
}

// Pops the oldest pending button event into `e`; returns false when the queue is empty.
static bool evPop(KeyEv& e) {
  if (evH == evT) return false;
  e = evq[evT]; evT = (evT + 1) & 7;
  return true;
}

// Activates temporary error overlay `code` (displays "E<code>") for `ms` milliseconds.
static void showError(uint8_t code, uint16_t ms) { errCode = code; errUntil = millis() + ms; errActive = true; }

// Resets all keypad debouncer state and flushes any queued events.
static void kpReset() { kStable = kCand = 4; kN = 0; kLong = kSwallow = kStuck = false; evH = evT = 0; }

// Adopts an already-pressed switch `c` upon waking from deep sleep without firing an initial EV_PRESS/EV_SHORT.
static void kpAdoptPress(uint8_t c) {
  kStable = kCand = c; kN = 0; kT0 = millis(); kLong = false; kStuck = false; kSwallow = true; kRepNext = kT0 + 450;
}

// Polls the keypad every 5 ms, applies 4-sample (20 ms) debouncing, detects 20s stuck-key faults (E4),
// and emits EV_PRESS, EV_SHORT, EV_RELEASE, EV_LONG (at LONG_MS), and accelerated EV_REPEAT (for UP/DOWN).
static void pollKeys(uint32_t now) {
  if (since(now, kLastPoll) < 5) return;
  kLastPoll = now;
  uint8_t c = classifyKey(readKeyAdc());

  if (c != kStable) {
    if (c == kCand) kN++; else { kCand = c; kN = 1; }
    if (kN >= 4) {                                        // State confirmed after 4 matching samples (20 ms)
      uint8_t old = kStable; kStable = c; kN = 0;
      if (old < 4) {                                      // Previous key was released
        if (!kSwallow && !kStuck) {
          uint8_t ob = btnForSw(old);
          if (!kLong) evPush(ob, EV_SHORT);               // Emit EV_SHORT before EV_RELEASE for clean ordering
          evPush(ob, EV_RELEASE);
        }
      }
      kSwallow = false; kLong = false; kStuck = false;
      if (c == 5) showError(4, 2000);                     // Ladder shorted to GND -> E4
      if (c < 4) {                                        // New key pressed
        kT0 = now; kRepNext = now + 450;                  // 450 ms initial delay before auto-repeat
        evPush(btnForSw(c), EV_PRESS);
      }
    }
    return;
  }

  kCand = kStable; kN = 0;
  if (kStable < 4 && !kStuck) {                           // Key held steady: evaluate hold duration
    uint32_t held = since(now, kT0); uint8_t b = btnForSw(kStable);
    if (held >= 20000UL) { kStuck = true; showError(4, 2000); return; } // Lock out key if held >= 20 s (E4)
    if (kSwallow) return;
    if (!kLong && held >= LONG_MS) { kLong = true; evPush(b, EV_LONG); }
    if ((b == B_UP || b == B_DOWN) && held >= 450 && (int32_t)(now - kRepNext) >= 0) {
      evPush(b, EV_REPEAT);
      kRepNext = now + (held > 2500 ? 60 : 150);          // Accelerate repeat rate after 2.5 s hold
    }
  }
}

// =====================================================================
//  USB-PRESENT SENSE (A7 ANALOG DIVIDER)
// =====================================================================

// Performs a single raw ADC conversion using the supplied ADMUX channel/reference value after a 120 us settle delay.
static uint16_t adcRaw(uint8_t admux) {
  ADMUX = admux;
  delayMicroseconds(120);                                 // Allow internal sample-and-hold / bandgap reference to settle
  ADCSRA |= _BV(ADSC);                                    // Start single ADC conversion
  while (ADCSRA & _BV(ADSC)) {}                           // Wait for hardware conversion complete
  return ADC;
}

#if USB_SENSE_MODE != 0
// Discards one MUX-switch sample and averages 4 readings of the USB sense divider on A7.
static uint16_t readUsbAdc() {
  analogRead(PIN_USB);                                    // Dummy read to flush S/H capacitor after MUX switch
  uint16_t s = 0;
  for (uint8_t i = 0; i < 4; i++) s += analogRead(PIN_USB);
  return s >> 2;
}

// Returns true if raw A7 ADC value `v` matches either a pulled-down battery state (~0 V) or valid 5V/2 divider (~2.5 V).
static bool usbPlausible(uint16_t v) { return v <= KEY_FAULT || (v >= 380 && v <= 720); }
#endif

// Auto-detects at boot whether the 100k/100k USB sense divider is physically installed on floating/wired pin A7.
// Alternately pre-charges the ADC MUX against GND (0x0F) and 1.1V bandgap (0x0E) before reading A7; a real divider
// holds a steady plausible voltage while a floating pin drifts widely between the two pre-charge measurements.
static bool detectUsbSense() {
#if USB_SENSE_MODE == 0
  return false;
#elif USB_SENSE_MODE == 2
  return true;
#else
  uint32_t sg = 0, sb = 0; uint16_t mn = 1023, mx = 0;
  for (uint8_t i = 0; i < 6; i++) {
    adcRaw(0x40 | 0x0F); uint16_t g = analogRead(PIN_USB); // Pre-charge S/H cap to GND, then read A7
    adcRaw(0x40 | 0x0E); uint16_t b = analogRead(PIN_USB); // Pre-charge S/H cap to 1.1 V, then read A7
    sg += g; sb += b;
    if (g < mn) mn = g; if (b < mn) mn = b;
    if (g > mx) mx = g; if (b > mx) mx = b;
  }
  uint16_t ag = sg / 6, ab = sb / 6;
  uint16_t diff = ag > ab ? ag - ab : ab - ag;
  return diff <= 12 && (mx - mn) <= 30 && usbPlausible(ag); // Low drift + low spread + plausible level = divider present
#endif
}

// Polls A7 every 500 ms (or immediately when `force` is true) to update `usbPresent` with hysteresis (200..300)
// and detect divider hardware faults (10 consecutive implausible readings -> Error E8).
static void updateUsb(uint32_t now, bool force) {
#if USB_SENSE_MODE == 0
  (void)now; (void)force;
  usbPresent = true;
#else
  if (!usbSenseOn) { usbPresent = true; return; }
  if (!force && since(now, lastUsbMs) < 500) return;
  lastUsbMs = now;
  uint16_t v = readUsbAdc();
  if (!usbPlausible(v)) {
    if (++usbBadCnt >= 10) usbFault = true;               // Latch fault E8 after 10 bad readings; stay awake as failsafe
    usbPresent = true; return;
  }
  usbBadCnt = 0; usbFault = false;
  bool was = usbPresent;
  if (v > 300) usbPresent = true; else if (v < 200) usbPresent = false; // Hysteresis band (200..300) prevents chatter
  if (was && !usbPresent) lastKeyMs = millis();           // Reset 4s awake window when USB is unplugged
#endif
}

// =====================================================================
//  BATTERY POWER MANAGEMENT & DEEP SLEEP (PWR_DOWN)
// =====================================================================

// Enables the Watchdog Timer in interrupt-only mode (no system reset) to periodically wake from PWR_DOWN sleep.
static void wdtSleepOn() {
  cli(); wdt_reset(); MCUSR &= ~_BV(WDRF);                // Clear WDRF so WDE cannot stay latched
  WDTCSR |= _BV(WDCE) | _BV(WDE);                         // Timed unlock sequence for WDTCSR
  WDTCSR = _BV(WDIE) | SLEEP_WDT_PERIOD;                  // Interrupt-only wake (~64 ms or ~128 ms)
  sei();
}

// Disables the sleep-wake WDT interrupt and restores the optional 2s hardware watchdog reset if enabled.
static void wdtSleepOff() {
  cli(); wdt_reset(); MCUSR &= ~_BV(WDRF);
  WDTCSR |= _BV(WDCE) | _BV(WDE);
  WDTCSR = 0;
  sei();
#if ENABLE_WDT_RESET
  wdt_enable(WDTO_2S);
#endif
}

// Stops display/buzzer and puts the ATmega328P into PWR_DOWN sleep with BOD disabled.
// Wakes periodically via WDT to sample keypad (with 1500 us glitch double-check) and USB (~1 s),
// or instantly via PCINT11 if DS3231 SQW pulls LOW for an alarm.
static void sleepUntilEvent() {
  displayStop(); bzStop();
  PCIFR |= _BV(PCIF1); PCMSK1 |= _BV(PCINT11); PCICR |= _BV(PCIE1); // Arm pin-change interrupt on A3 (PCINT11)
  uint8_t n = 0;

  for (;;) {
    if (sqwLow()) break;                                  // Exit immediately if RTC alarm is already asserted

    ADCSRA &= ~_BV(ADEN); power_adc_disable();            // Power down ADC before deep sleep
    wdtSleepOn();
    set_sleep_mode(SLEEP_MODE_PWR_DOWN);
    cli();
    sleep_enable();
    sleep_bod_disable();                                  // Disable brown-out detector during sleep for uA draw
    sei();
    sleep_cpu();                                          // CPU halts here until WDT_vect or PCINT1_vect fires
    sleep_disable();
    wdtSleepOff();

    power_adc_enable(); ADCSRA |= _BV(ADEN);              // Restore ADC to sample keypad / USB

    if (sqwLow()) break;                                  // Alarm interrupt woke us

    uint8_t c = classifyKey(readKeyAdc());
    if (c < 4) {
      delayMicroseconds(1500);                            // Glitch filter: confirm key is still pressed 1.5 ms later
      if (classifyKey(readKeyAdc()) == c) {
        kpAdoptPress(c);                                  // Hand off held button cleanly to debouncer without missed edge
        break;
      }
    }

    if ((++n & 15) == 0) { updateUsb(millis(), true); if (usbPresent) break; } // Check USB plug-in every ~16 WDT cycles
  }

  PCICR &= ~_BV(PCIE1); PCMSK1 &= ~_BV(PCINT11);          // Disarm SQW pin-change interrupt while awake
  displayStart();
  lastKeyMs = millis(); lastRtcMs = 0;                    // Force immediate RTC refresh and start 4s awake timer
}

// =====================================================================
//  ALARM ENGINE
// =====================================================================

// Refreshes the user-activity timestamp so display sleep/menu timeouts reset.
static void wakeUi() { lastKeyMs = millis(); }

// Stops an active or snoozed alarm, clears snooze counters, reprograms RTC alarms, and resets idle timer.
static void ringStop() {
  ringing = false; snoozing = false; pressSnoozed = false; sessionSnoozes = 0;
  bzStop(); programAlarms(); wakeUi();
}

// Displays a 5-character status string `s` (padded with spaces) for `ms` milliseconds with optional `colon`.
static void showMsg(const char* s, uint16_t ms, bool colon) {
  uint8_t i = 0;
  for (; i < 5 && s[i]; i++) msgTxt[i] = s[i];
  for (; i < 5; i++) msgTxt[i] = ' ';
  msgTxt[5] = 0;
  msgUntil = millis() + ms; msgColon = colon; msgActive = true;
}

// Pauses the ringing alarm and schedules a snooze wake-up SNOOZE_MIN minutes ahead (up to MAX_SNOOZE times).
// Sets `pressSnoozed` so releasing or continuing to hold the same key can upgrade to ringStop() without fallthrough.
static void ringSnooze() {
  if (sessionSnoozes >= MAX_SNOOZE) return;
  uint32_t sod = (uint32_t)nowTm.h * 3600UL + nowTm.mi * 60UL + nowTm.s + SNOOZE_MIN * 60UL;
  uint16_t minutes = ((sod + 30) / 60) % 1440;            // Round to nearest minute, wrapping past midnight
  snoozeH = minutes / 60; snoozeM = minutes % 60; snoozeIdx = ringIdx;
  snoozing = true; ringing = false; sessionSnoozes++; pressSnoozed = true;
  bzStop(); programAlarms();                              // Program RTC with temporary snooze target
  char t[6] = "Sn  0"; t[4] = '0' + sessionSnoozes;
  showMsg(t, 1500, false);                                // Show "Sn  1" .. "Sn  3"
}

// Handles a triggered DS3231 alarm flag for alarm index `i` (0 or 1): checks day-of-week schedule,
// auto-disables one-shot ("onCE") alarms, and starts ringing if not already ringing.
static void onAlarmFlag(uint8_t i) {
  bool isSnooze = snoozing && snoozeIdx == i;
  if (!isSnooze && !allowedDow(cfg.al[i].rep, nowTm.dow)) return; // Ignore if weekday doesn't match repeat rule
  if (!isSnooze && cfg.al[i].rep == 0) { cfg.al[i].en = 0; saveNow(); programAlarms(); } // One-shot disables after trigger
  if (ringing) return;                                    // If another alarm already rings, keep current ring active
  ringing = true; ringIdx = i; ringStart = millis(); edit = ED_NONE; mode = MODE_TIME; viewIdx = 0;
  if (!isSnooze) sessionSnoozes = 0;
  if (isSnooze) { snoozing = false; programAlarms(); }    // Restore permanent alarm target after snooze fires
  wakeUi();
}

// Returns true if alarm `i` is currently armed (either snoozing or enabled without an SQW hardware fault).
static bool alarmArmed(uint8_t i) { return (snoozing && snoozeIdx == i) || (cfg.al[i].en && !alarmFault); }

// Monitors the active-LOW DS3231 SQW interrupt pin (A3), clears latched A1F/A2F flags over I2C, dispatches
// triggered alarms, and latches Error E7 (`alarmFault`) if SQW remains stuck LOW after 3 checks.
static void checkAlarmPin(uint32_t now) {
  if (!sqwLow()) { sqwStuck = 0; return; }
  if (since(now, lastSqwMs) < 40) return;                 // Throttle polling to >= 40 ms intervals
  lastSqwMs = now;
  int16_t st = rtcReg(0x0F);
  if (st < 0) return;
  uint8_t flags = st & 0x03;                              // Extract A1F (bit 0) and A2F (bit 1)
  if (flags) { uint8_t v = st & ~0x03; rtcPut(0x0F, &v, 1); } // Clear alarm flags in DS3231 status register
  Tm t; if (rtcRead(t) == 0) nowTm = t;                   // Refresh `nowTm` so `dow` is current before schedule check
  if ((flags & 1) && alarmArmed(0)) onAlarmFlag(0);
  if ((flags & 2) && alarmArmed(1)) onAlarmFlag(1);
  if (sqwLow()) {                                         // If SQW failed to release after clearing flags, suspect hardware fault
    if (++sqwStuck >= 3 && !alarmFault) { alarmFault = true; showError(7, 3000); programAlarms(); }
  } else sqwStuck = 0;
}

// =====================================================================
//  UI: TIME-LEFT, EDITING WORKFLOWS
// =====================================================================

// Calculates minutes remaining from `nowTm` until the next valid occurrence of alarm `a` (searching up to 7 days).
static long minsToAlarm(const AlarmCfg& a) {
  long nowM = (long)nowTm.h * 60 + nowTm.mi, alM = (long)a.h * 60 + a.m;
  for (uint8_t off = 0; off <= 7; off++) {
    uint8_t dw = (nowTm.dow - 1 + off) % 7 + 1;           // Day-of-week `off` days from today (1..7)
    if (!allowedDow(a.rep, dw)) continue;
    long delta = (long)off * 1440 + alM - nowM;
    if (delta > 0) return delta;
  }
  return 0;
}

// Displays a 2.5 s countdown message until alarm `a` fires ("XXhYY" under 48h, or "dXhYY" for >= 48h).
static void timeLeftMsg(const AlarmCfg& a) {
  long d = minsToAlarm(a); char t[6] = "-----";
  if (haveTime && d > 0) {
    if (d >= 48L * 60) {
      long days = d / 1440, h = (d % 1440) / 60;
      t[0] = 'd'; t[1] = '0' + days % 10; t[2] = 'h'; t[3] = '0' + h / 10; t[4] = '0' + h % 10;
    } else {
      long h = d / 60, m = d % 60;
      t[0] = h >= 10 ? '0' + h / 10 : ' '; t[1] = '0' + h % 10; t[2] = 'h'; t[3] = '0' + m / 10; t[4] = '0' + m % 10;
    }
  }
  showMsg(t, 2500, false);
}

// Seeds the clock editor fields (`ed`) from firmware compile-time `__DATE__` and `__TIME__` macros
// (used as a helpful starting point when RTC time was lost).
static void compileDefaults() {
  static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char* D = __DATE__; const char* T = __TIME__;
  uint8_t mo = 1;
  for (uint8_t i = 0; i < 12; i++) {
    if (D[0] == mon[i * 3] && D[1] == mon[i * 3 + 1] && D[2] == mon[i * 3 + 2]) mo = i + 1;
  }
  ed.mo = mo;
  ed.d = (D[4] == ' ' ? 0 : D[4] - '0') * 10 + (D[5] - '0');
  uint16_t y = (D[7] - '0') * 1000 + (D[8] - '0') * 100 + (D[9] - '0') * 10 + (D[10] - '0');
  ed.y = (y < 2020 || y > 2099) ? 2026 : y;
  ed.h = (T[0] - '0') * 10 + (T[1] - '0');
  ed.mi = (T[3] - '0') * 10 + (T[4] - '0');
  if (ed.d < 1 || ed.d > 31) ed.d = 1;
}

// Opens the 9-step clock/settings editor, initializing from live RTC time or compile defaults if `fromCompile` is true.
static void startEditClock(bool fromCompile) {
  if (!fromCompile && haveTime && rtcOk) {
    ed.h = nowTm.h; ed.mi = nowTm.mi; ed.d = nowTm.d; ed.mo = nowTm.mo; ed.y = nowTm.y;
  } else compileDefaults();
  ed.step = 0; ed.fmt24 = cfg.fmt24; ed.beep = cfg.keyBeep; ed.chime = cfg.chime;
  edit = ED_CLOCK; viewIdx = 0; lastKeyMs = millis();
}

// Opens the 3-step alarm editor (Hour -> Minute -> Repeat) for alarm `idx` (0 or 1).
static void startEditAlarm(uint8_t idx) {
  ea.step = 0; ea.idx = idx; ea.h = cfg.al[idx].h; ea.mi = cfg.al[idx].m; ea.rep = cfg.al[idx].rep;
  edit = ED_ALARM; lastKeyMs = millis();
}

// Commits clock editor values to the DS3231 (with seconds reset to 00) and saves settings to EEPROM.
static void saveClock() {
  uint8_t dm = dim(ed.mo, ed.y); if (ed.d > dm) ed.d = dm; // Clamp day to valid month length (e.g., Feb 28/29)
  bool ok = rtcWriteTime(ed.h, ed.mi, 0, ed.d, ed.mo, ed.y);
  cfg.fmt24 = ed.fmt24; cfg.keyBeep = ed.beep; cfg.chime = ed.chime;
  saveNow();
  edit = ED_NONE; mode = MODE_TIME;
  if (ok) {
    rtcLost = false; snoozing = false; sessionSnoozes = 0; // Clear stale OSF/snooze state after time change
    programAlarms(); bzPlay(SEQ_SAVED); showMsg("donE", 1500, false);
    lastRtcMs = 0; lastChimeKey = -1;
  } else {
    bzPlay(SEQ_ERR3); showError(1, 2000);
  }
}

// Commits alarm editor values to `cfg.al[ea.idx]`, enables the alarm, saves to EEPROM, and shows time remaining.
static void saveAlarm() {
  cfg.al[ea.idx].h = ea.h; cfg.al[ea.idx].m = ea.mi; cfg.al[ea.idx].rep = ea.rep; cfg.al[ea.idx].en = 1;
  if (snoozing && snoozeIdx == ea.idx) { snoozing = false; sessionSnoozes = 0; } // Cancel pending snooze for edited alarm
  saveNow(); programAlarms(); edit = ED_NONE; bzPlay(SEQ_SAVED);
  timeLeftMsg(cfg.al[ea.idx]);
}

// Increments (`dir = +1`) or decrements (`dir = -1`) the currently selected clock editor field `ed.step` (0..7).
static void adjustClock(int8_t dir) {
  switch (ed.step) {
    case 0: ed.fmt24 ^= 1; break;                                   // 12H <-> 24H
    case 1: ed.h = (ed.h + 24 + dir) % 24; break;                   // Hours (0..23)
    case 2: ed.mi = (ed.mi + 60 + dir) % 60; break;                 // Minutes (0..59)
    case 3: { uint8_t dm = dim(ed.mo, ed.y); ed.d = (ed.d - 1 + dm + dir) % dm + 1; } break; // Day (1..days-in-month)
    case 4: ed.mo = (ed.mo - 1 + 12 + dir) % 12 + 1; if (ed.d > dim(ed.mo, ed.y)) ed.d = dim(ed.mo, ed.y); break; // Month
    case 5: ed.y = (ed.y + dir < 2020) ? 2099 : (ed.y + dir > 2099 ? 2020 : ed.y + dir); if (ed.d > dim(ed.mo, ed.y)) ed.d = dim(ed.mo, ed.y); break; // Year (2020..2099)
    case 6: ed.beep ^= 1; break;                                    // Key beep (0/1)
    case 7: ed.chime ^= 1; break;                                   // Hourly chime (0/1)
  }
}

static void selfTest();

// Returns true if an armed or snoozed alarm is scheduled within SELFTEST_GUARD_MIN (10 min),
// preventing the blocking self-test from causing a missed alarm.
static bool alarmDueSoon() {
  if (!rtcOk || !haveTime) return false;
  if (snoozing) return true;
  for (uint8_t i = 0; i < 2; i++) {
    if (!alarmArmed(i)) continue;
    long d = minsToAlarm(cfg.al[i]);
    if (d > 0 && d <= SELFTEST_GUARD_MIN) return true;
  }
  return false;
}

// Dispatches keypad events while inside the clock/settings editor (ED_CLOCK).
static void editClockEv(const KeyEv& e) {
  if (e.btn == B_MODE && (e.type == EV_SHORT || e.type == EV_LONG)) { edit = ED_NONE; return; } // Cancel without saving
  if (e.btn == B_SET && e.type == EV_SHORT) { ed.step = (ed.step + 1) % 9; return; }            // Next field (0..8)
  if (e.btn == B_SET && e.type == EV_LONG) { saveClock(); return; }                             // Hold SET to save & exit
  if (e.btn == B_UP && e.type == EV_PRESS && ed.step == 8) {                                    // Step 8 ("tESt"): UP runs self-test
    edit = ED_NONE;
    if (alarmDueSoon()) { showMsg("bUSy", 2000, false); bzPlay(SEQ_BAD); }
    else selfTest();
    return;
  }
  if (e.type == EV_PRESS || e.type == EV_REPEAT) {
    if (e.btn == B_UP) adjustClock(+1); else if (e.btn == B_DOWN) adjustClock(-1);
  }
}

// Dispatches keypad events while inside the alarm editor (ED_ALARM).
static void editAlarmEv(const KeyEv& e) {
  if (e.btn == B_MODE && (e.type == EV_SHORT || e.type == EV_LONG)) { edit = ED_NONE; return; } // Cancel without saving
  if (e.btn == B_SET && e.type == EV_SHORT) { ea.step = (ea.step + 1) % 3; return; }            // Step: Hour -> Min -> Repeat
  if (e.btn == B_SET && e.type == EV_LONG) { saveAlarm(); return; }                             // Hold SET to save & enable
  if (e.type == EV_PRESS || e.type == EV_REPEAT) {
    int8_t dir = (e.btn == B_UP) ? 1 : (e.btn == B_DOWN ? -1 : 0);
    if (!dir) return;
    if (ea.step == 0) ea.h = (ea.h + 24 + dir) % 24;
    else if (ea.step == 1) ea.mi = (ea.mi + 60 + dir) % 60;
    else ea.rep = (ea.rep + 4 + dir) % 4;
  }
}

// Advances the temporary info sub-view in TIME mode (0=Time -> 1=Date -> 2=Year -> 3=Temp -> 4=Power -> 0)
// for 3 seconds; view 4 (USb/bAt) is omitted if USB sense hardware is absent.
static void nextView(uint32_t now) {
  uint8_t maxView = usbSenseOn ? 4 : 3;
  viewIdx = (viewIdx >= maxView) ? 0 : viewIdx + 1;
  if (viewIdx == 3) { int16_t q; if (rtcTempQ(q)) tempQ = q; } // Refresh DS3231 temperature on demand
  viewUntil = now + 3000;
}

// Starts the 1-second-per-frame alarm info banner (`frames` = 1 for label only, 3 for label + state + repeat).
static void alarmInfo(uint8_t frames, uint32_t now) { alInfoStart = now; alInfoMs = (uint16_t)frames * 1000U; }

// Dispatches keypad events in normal TIME view (mode == MODE_TIME).
static void timeEv(const KeyEv& e, uint32_t now) {
  if (e.btn == B_MODE && e.type == EV_SHORT) { mode = MODE_AL1; viewIdx = 0; alarmInfo(1, now); } // Enter Alarm 1 screen
  else if (e.btn == B_SET && e.type == EV_LONG) startEditClock(false);                          // Hold SET -> edit clock
  else if (e.btn == B_UP && e.type == EV_PRESS) nextView(now);                                  // Tap UP -> cycle info views
  else if (e.btn == B_DOWN && e.type == EV_PRESS) {                                             // Tap DOWN -> brightness 1..5
    cfg.bright = cfg.bright % 5 + 1; applyBright(); markDirty();
    char t[6] = "br  0"; t[4] = '0' + cfg.bright; showMsg(t, 1200, false);
  }
}

// Dispatches keypad events in Alarm 1 or Alarm 2 view (MODE_AL1 / MODE_AL2).
static void alarmEv(const KeyEv& e, uint32_t now) {
  uint8_t idx = mode - MODE_AL1;
  if (e.btn == B_MODE && e.type == EV_SHORT) {
    if (mode == MODE_AL1) { mode = MODE_AL2; alarmInfo(1, now); } // AL1 -> AL2 -> TIME
    else mode = MODE_TIME;
  }
  else if (e.btn == B_MODE && e.type == EV_LONG) mode = MODE_TIME; // Hold MODE -> jump directly back to TIME
  else if ((e.btn == B_UP || e.btn == B_DOWN) && e.type == EV_PRESS) { // Toggle alarm ON/OFF
    if (alarmFault) { showError(7, 2000); bzPlay(SEQ_BAD); return; }
    cfg.al[idx].en ^= 1;
    if (snoozing && snoozeIdx == idx) { snoozing = false; sessionSnoozes = 0; } // Cancel snooze when disabled/toggled
    saveNow(); programAlarms();
    if (cfg.al[idx].en) { bzPlay(SEQ_SAVED); showMsg(" on", 1000, false); }
    else { bzPlay(SEQ_OFF); showMsg(" oFF", 1000, false); }
  }
  else if (e.btn == B_SET && e.type == EV_LONG) startEditAlarm(idx); // Hold SET -> edit alarm time & repeat
  else if (e.btn == B_SET && e.type == EV_SHORT) alarmInfo(3, now);  // Tap SET -> show 3-frame alarm summary
}

// Top-level keypad event router: handles key-click audio, post-snooze key release/hold-to-stop,
// ringing snooze/stop, active editors, and view modes.
static void onKeyEvent(const KeyEv& e, uint32_t now) {
  if (e.type == EV_PRESS) { if (cfg.keyBeep && !ringing) bzPlay(SEQ_TICK); }
  if (pressSnoozed) {                                     // Swallow EV_SHORT/EV_REPEAT from the tap that triggered snooze
    if (e.type == EV_LONG) ringStop();                    // Continuing to hold for 2s upgrades snooze into full stop
    else if (e.type == EV_RELEASE) pressSnoozed = false;
    return;
  }
  if (e.type == EV_RELEASE) return;
  lastKeyMs = now;
  if (ringing) {
    if (e.type == EV_PRESS) ringSnooze();                 // Any key press immediately snoozes ringing alarm
    else if (e.type == EV_LONG) ringStop();
    return;
  }
  if (edit == ED_CLOCK) { editClockEv(e); return; }
  if (edit == ED_ALARM) { editAlarmEv(e); return; }
  if (mode == MODE_TIME) timeEv(e, now); else alarmEv(e, now);
}

// =====================================================================
//  RENDERING PIPELINE
// =====================================================================

// Formats `h24:mi` into the 5-digit segment buffer `b`:
// - 12h mode (`!fmt24`): [A/P][H_tens][H_ones][M_tens][M_ones] (with leading zero on single-digit hours)
// - 24h mode (`fmt24`):  [blank][H_tens][H_ones][M_tens][M_ones]
static void putTime(uint8_t* b, uint8_t h24, uint8_t mi, bool fmt24) {
  if (!fmt24) {
    uint8_t h = h24 % 12; if (!h) h = 12;                 // Convert 0 -> 12 AM, 13..23 -> 1..11 PM
    b[0] = seg(h24 >= 12 ? 'P' : 'A');
    b[1] = seg('0' + h / 10);
    b[2] = seg('0' + h % 10);
  } else {
    b[0] = 0;                                             // Leave Digit 1 blank in 24-hour mode
    b[1] = seg('0' + h24 / 10);
    b[2] = seg('0' + h24 % 10);
  }
  b[3] = seg('0' + mi / 10);
  b[4] = seg('0' + mi % 10);
}

// Formats day `d` and month `mo` into `b` as "dDDMM" (colon separates DD:MM).
static void putDate(uint8_t* b, uint8_t d, uint8_t mo) {
  b[0] = seg('d'); put2(b, 1, d); put2(b, 3, mo);
}

// Computes colon LED brightness (0..8) for phase `ph` (0..999 ms) using a human "lub-dub" cardiac pulse waveform.
static uint8_t heartbeat(uint16_t ph) {
  if (ph < 70)   return (uint8_t)((uint16_t)ph * 8U / 70U);                   // Beat 1 ("lub") quick rise (0 -> 8)
  if (ph < 160)  return (uint8_t)(8U - (uint16_t)(ph - 70U) * 7U / 90U);      // Beat 1 decay to dim baseline (8 -> 1)
  if (ph < 220)  return 1;                                                    // Brief valley between beats
  if (ph < 290)  return (uint8_t)(1U + (uint16_t)(ph - 220U) * 5U / 70U);     // Beat 2 ("dub") softer rise (1 -> 6)
  if (ph < 380)  return (uint8_t)(6U - (uint16_t)(ph - 290U) * 6U / 90U);     // Beat 2 decay to off (6 -> 0)
  return 0;                                                                   // Diastole: resting pause (380..999 ms)
}

// Determines the colon LED brightness (0..8) for normal TIME mode:
// - Snoozing: slow 0.5 Hz full blink
// - USB power/charging: 60 BPM heartbeat (or 120 BPM double-beat when an alarm is armed)
// - Battery power: crisp 50% blink (or crisp double-flash when an alarm is armed) to save power
static uint8_t colonNormal(uint32_t now) {
  bool charging = usbSenseOn && usbPresent && !usbFault;  // Claim USB power only when A7 divider is verified present
  bool alarmSet = cfg.al[0].en || cfg.al[1].en || snoozing;
  if (snoozing) return ((now / 1000) & 1) == 0 ? 8 : 0;
  uint16_t ph = (uint16_t)(since(now, secEdge) % 1000U);  // Milliseconds elapsed within current RTC second
  if (charging) return alarmSet ? heartbeat((ph % 500U) * 2U) : heartbeat(ph); // Double-rate heartbeat = alarm armed
  if (!alarmSet) return ph < 500 ? 8 : 0;
  return (ph < 120 || (ph >= 250 && ph < 370)) ? 8 : 0;   // Crisp double-flash on battery when alarm armed
}

// Renders the active step (0..8) of the clock/settings editor into `b` and `col`, blinking the active field via `bl`.
static void renderEditClock(uint8_t* b, uint8_t& col, bool bl) {
  col = 8;
  switch (ed.step) {
    case 0: col = 0; if (bl) putTxt(b, 1, ed.fmt24 ? "24H" : "12H"); break;
    case 1: case 2: putTime(b, ed.h, ed.mi, ed.fmt24);
      if (!bl) { if (ed.step == 1) b[0] = b[1] = b[2] = 0; else b[3] = b[4] = 0; } break; // Blink hours or minutes
    case 3: case 4: putDate(b, ed.d, ed.mo);
      if (!bl) { if (ed.step == 3) b[1] = b[2] = 0; else b[3] = b[4] = 0; } break;         // Blink day or month
    case 5: col = 0; b[0] = seg('y'); if (bl) { uint16_t y = ed.y; b[1] = seg('0' + y / 1000); b[2] = seg('0' + y / 100 % 10); b[3] = seg('0' + y / 10 % 10); b[4] = seg('0' + y % 10); } break;
    case 6: col = 0; putTxt(b, 0, "bEP"); if (bl) b[4] = seg('0' + ed.beep); break;
    case 7: col = 0; putTxt(b, 0, "Ch"); if (bl) b[4] = seg('0' + ed.chime); break;
    case 8: col = 0; putTxt(b, 0, "tESt"); break;
  }
}

// Renders the active step (0=hour, 1=min, 2=repeat) of the alarm editor into `b` and `col`, blinking via `bl`.
static void renderEditAlarm(uint8_t* b, uint8_t& col, bool bl) {
  if (ea.step < 2) {
    putTime(b, ea.h, ea.mi, cfg.fmt24); col = 8;
    if (!bl) { if (ea.step == 0) b[0] = b[1] = b[2] = 0; else b[3] = b[4] = 0; }
  } else {
    col = 0; if (!bl) return;
    static const char* const names[4] = { "onCE", "1-7", "1-5", "6-7" };
    putTxt(b, 1, names[ea.rep]);
  }
}

// Renders Alarm 1 or Alarm 2 inspection mode: plays timed info banner frames ("AL  1", "on"/"oFF", repeat) or alarm time.
static void renderAlarmMode(uint8_t* b, uint8_t& col, uint32_t now) {
  uint8_t idx = mode - MODE_AL1; const AlarmCfg& a = cfg.al[idx];
  if (since(now, alInfoStart) < alInfoMs) {
    uint8_t f = (uint8_t)(since(now, alInfoStart) / 1000U); col = 0;
    if (f == 0) { putTxt(b, 0, "AL"); b[4] = seg('1' + idx); }
    else if (f == 1) putTxt(b, 1, a.en ? "on" : "oFF");
    else { static const char* const names[4] = { "onCE", "1-7", "1-5", "6-7" }; putTxt(b, 1, names[a.rep]); }
    return;
  }
  putTime(b, a.h, a.m, cfg.fmt24); col = a.en ? 8 : 0;  // Steady colon when enabled, off when disabled
}

// Formats DS3231 temperature `q` (in 0.25 C steps) as "tXX:XC" (or "-XX:XC" below -9.9 C), using the colon as a decimal point.
// Examples: 27.5 C -> t27:5C, 5.25 C -> t05:3C, -5.75 C -> t-5:8C, -12.5 C -> -12:5C.
static void putTemp(uint8_t* b, int16_t q) {
  static const uint8_t tenths[4] = { 0, 3, 5, 8 };                // .00, .25, .50, .75 rounded to 1 decimal digit
  bool neg = q < 0;
  uint16_t a = neg ? (uint16_t)(-q) : (uint16_t)q;                // Magnitude in quarter-degrees
  uint16_t w = a / 4; uint8_t whole = (w > 99) ? 99 : (uint8_t)w;
  if (!neg)             { b[0] = seg('t'); b[1] = seg('0' + whole / 10); b[2] = seg('0' + whole % 10); }
  else if (whole >= 10) { b[0] = seg('-'); b[1] = seg('0' + whole / 10); b[2] = seg('0' + whole % 10); }
  else                  { b[0] = seg('t'); b[1] = seg('-');              b[2] = seg('0' + whole); }
  b[3] = seg('0' + tenths[a & 3]); b[4] = seg('C');
}

// Renders normal TIME mode or its temporary UP-button info sub-views (1=Date, 2=Year, 3=Temp, 4=Power).
static void renderTimeMode(uint8_t* b, uint8_t& col, uint32_t now) {
  if (rtcBad) { b[1] = seg('E'); b[2] = seg('3'); return; }
  if (!haveTime) { putTxt(b, 0, "-----"); return; }
  switch (viewIdx) {
    case 1: putDate(b, nowTm.d, nowTm.mo); col = 8; break;
    case 2: { uint16_t y = nowTm.y; b[0] = seg('y'); b[1] = seg('0' + y / 1000); b[2] = seg('0' + y / 100 % 10); b[3] = seg('0' + y / 10 % 10); b[4] = seg('0' + y % 10); } break;
    case 3: putTemp(b, tempQ); col = 8; break;                    // Colon acts as decimal point
    case 4: if (usbFault) { b[1] = seg('E'); b[2] = seg('8'); } else putTxt(b, 1, usbPresent ? "USb" : "bAt"); break;
    default: putTime(b, nowTm.h, nowTm.mi, cfg.fmt24); col = colonNormal(now);
  }
}

// Top-level frame compositor (50 Hz): resolves display priority (Error -> E1 -> Ringing -> Message -> Edit -> Mode)
// and pushes the resulting 5-digit buffer and colon level to the Timer 1 ISR.
static void renderFrame(uint32_t now) {
  uint8_t b[5] = { 0, 0, 0, 0, 0 }; uint8_t col = 0;
  bool bl = (since(now, lastKeyMs) < 600) || (((now / 350) & 1) == 0); // Hold field solid for 600 ms after keypress, then blink

  if (errShowing(now)) { b[1] = seg('E'); b[2] = seg('0' + errCode); }
  else if (!rtcOk) { b[1] = seg('E'); b[2] = seg('1'); }
  else if (ringing) {                                     // Alternate time and "AL  1"/"AL  2" every second with 4 Hz colon flash
    if (((now / 1000) & 1) == 0 && haveTime) putTime(b, nowTm.h, nowTm.mi, cfg.fmt24);
    else { putTxt(b, 0, "AL"); b[4] = seg('1' + ringIdx); }
    col = ((now / 125) & 1) == 0 ? 8 : 0;
  }
  else if (msgShowing(now)) {
    for (uint8_t i = 0; i < 5; i++) b[i] = seg(msgTxt[i]);
    col = msgColon ? 8 : 0;
  }
  else if (edit == ED_CLOCK) renderEditClock(b, col, bl);
  else if (edit == ED_ALARM) renderEditAlarm(b, col, bl);
  else if (mode == MODE_TIME) renderTimeMode(b, col, now);
  else renderAlarmMode(b, col, now);

  setDisp(b, col);
}

// =====================================================================
//  RTC POLLING & HOURLY CHIME SCHEDULER
// =====================================================================

// Polls the DS3231 every 50 ms (or 2 s when offline), synchronizes `secEdge` on second rollovers for smooth colon timing,
// triggers the hourly chime within [CHIME_FROM_H, CHIME_TO_H), and drives I2C recovery / Error E1/E3 on faults.
static void pollRtc(uint32_t now) {
  uint16_t period = rtcOk ? 50 : 2000;
  if (since(now, lastRtcMs) < period && lastRtcMs != 0) return;
  lastRtcMs = now ? now : 1;                              // Avoid 0 sentinel so first poll triggers immediately

  Tm t;
  uint8_t r = rtcRead(t);
  if (r == 0) {
    if (!rtcOk) { rtcOk = true; needProgram = true; }     // Re-sync DS3231 alarms once I2C communication recovers
    rtcFail = 0; rtcBadCnt = 0; rtcBad = false;
    if (!haveTime || t.s != nowTm.s) secEdge = now;       // Lock colon animation phase to real RTC second ticks
    nowTm = t; haveTime = true;
    if (cfg.chime && t.mi == 0 && t.s < 2 && (int8_t)t.h != lastChimeKey) {
      lastChimeKey = t.h;                                 // Latch hour so chime plays once at HH:00:00..01
      if (t.h >= CHIME_FROM_H && t.h < CHIME_TO_H) bzPlay(SEQ_CHIME);
    }
  } else if (r == 1) {                                    // I2C failure
    if (rtcFail < 255) rtcFail++;
    if (rtcFail >= 3 && rtcOk) { rtcOk = false; bzPlay(SEQ_ERR3); } // Declare E1 after 3 consecutive I2C errors
    if (rtcFail >= 2 && (!haveRecovered || since(now, lastRecoverMs) >= 2000)) {
      i2cRecover(); lastRecoverMs = now; haveRecovered = true;
    }
  } else {                                                // Corrupt/out-of-range BCD data
    if (rtcBadCnt < 250 && ++rtcBadCnt >= 10) rtcBad = true; // Declare E3 after 10 consecutive invalid reads
  }
}

// =====================================================================
//  HARDWARE SELF-TEST & FACTORY DIAGNOSTICS SUITE
// =====================================================================

// Prints a Flash-resident diagnostic string `s` to Serial when SERIAL_LOG is enabled; no-op in production.
static void stLog(const __FlashStringHelper* s) {
#if SERIAL_LOG
  Serial.println(s);
#else
  (void)s;
#endif
}

// Displays a 5-character diagnostic label `s` and colon brightness `colon` immediately during self-test.
static void stShow(const char* s, uint8_t colon) {
  uint8_t b[5] = { 0, 0, 0, 0, 0 }; putTxt(b, 0, s); setDisp(b, colon);
}

// Blocking delay of `ms` milliseconds used inside self-test while keeping WDT fed and buzzer tones advancing.
static void stWait(uint16_t ms) {
  uint32_t t = millis();
  while (since(millis(), t) < ms) { wdt_reset(); bzUpdate(millis()); }
}

// Reverse-maps logical button ID `btn` (B_MODE..B_DOWN) back to its physical switch index (0..3).
static uint8_t swIdxFor(uint8_t btn) {
  for (uint8_t i = 0; i < 4; i++) if (btnForSw(i) == btn) return i;
  return 0;
}

// Waits up to `ms` milliseconds for a debounced switch press (4 matching samples); returns switch index 0..3 or 255 on timeout.
static uint8_t stWaitKey(uint32_t ms) {
  uint32_t t = millis(); uint8_t c0 = 4, n = 0;
  while (since(millis(), t) < ms) {
    wdt_reset(); bzUpdate(millis());
    uint8_t c = classifyKey(readKeyAdc());
    if (c < 4) { if (c == c0) n++; else { c0 = c; n = 1; } if (n >= 4) return c0; }
    else { c0 = 4; n = 0; }
    delay(5);
  }
  return 255;
}

// Waits up to 3 seconds until all keypad buttons are confirmed released (4 consecutive idle readings).
static void stWaitRelease() {
  uint32_t t = millis(); uint8_t n = 0;
  while (since(millis(), t) < 3000) {
    wdt_reset();
    if (classifyKey(readKeyAdc()) == 4) { if (++n >= 4) return; }
    else n = 0;
    delay(5);
  }
}

// Prompts the operator with `txt` (colon lit) and waits for confirmation: UP -> 1 (PASS), DOWN -> 0 (FAIL), MODE/timeout -> 2 (n/a).
static uint8_t stAsk(const char* txt) {
  stShow(txt, 8);
  for (;;) {
    uint8_t c = stWaitKey(25000); if (c == 255) return 2;
    stWaitRelease();
    uint8_t b = btnForSw(c);
    if (b == B_UP) return 1;
    if (b == B_DOWN) return 0;
    if (b == B_MODE) return 2;
  }
}

// Measures MCU VCC rail in millivolts using the internal 1.1 V bandgap reference against AVCC,
// then flushes the ADC MUX on PIN_KEY so subsequent keypad reads are accurate.
static uint16_t readVccMv() {
  adcRaw(_BV(REFS0) | 0x0E); delay(5);                    // Select AVCC ref + 1.1 V bandgap (channel 14) and let cap settle
  adcRaw(_BV(REFS0) | 0x0E);                              // Discard settling conversion
  uint16_t a = adcRaw(_BV(REFS0) | 0x0E);                 // Read bandgap ADC count: Vcc = 1.1 * 1023 * 1000 / ADC
  analogRead(PIN_KEY); delay(2); analogRead(PIN_KEY);     // Flush post-bandgap MUX charge before returning to keypad
  return a ? (uint16_t)(1125300UL / a) : 0;
}

// Test t1: sweeps segments a-g, steps digits 1-5, tests colon, counts 0-9, shows "88888", then asks operator ("dISP").
static uint8_t tDisplay() {
  uint8_t b[5];
  for (uint8_t s = 0; s < 7; s++) { for (uint8_t i = 0; i < 5; i++) b[i] = 1 << s; setDisp(b, 0); stWait(300); }
  for (uint8_t d = 0; d < 5; d++) { for (uint8_t i = 0; i < 5; i++) b[i] = (i == d) ? seg('8') : 0; setDisp(b, 0); stWait(250); }
  for (uint8_t i = 0; i < 5; i++) b[i] = 0;
  setDisp(b, 8); stWait(600);
  for (uint8_t n = 0; n < 10; n++) { for (uint8_t i = 0; i < 5; i++) b[i] = seg('0' + n); setDisp(b, n & 1 ? 8 : 0); stWait(180); }
  for (uint8_t i = 0; i < 5; i++) b[i] = seg('8');
  setDisp(b, 8); stWait(800);
  return stAsk("dISP");
}

// Test t2: plays the 3-pulse diagnostic chime SEQ_ST and asks operator to confirm ("bEEP").
static uint8_t tBuzzer() { stShow("bEEP", 0); bzPlay(SEQ_ST); stWait(1500); return stAsk("bEEP"); }

// Test t3: verifies idle ladder voltage (>950 ADC) and requires pressing SW1..SW4 sequentially ("PrS 1".."PrS 4").
static uint8_t tKeypad() {
  stShow("-----", 0); delay(200);
  uint16_t idle = readKeyAdc();
  if (idle < 950) { stLog(F("keypad idle low")); return 0; }
  for (uint8_t k = 0; k < 4; k++) {
    char t[6] = "PrS  "; t[4] = '1' + k; stShow(t, 0);
    uint8_t c = stWaitKey(8000);
    if (c != k) { stLog(F("keypad wrong/timeout")); return 0; }
    stWaitRelease();
  }
  return 1;
}

// Test t4: verifies DS3231 presence, cleared OSF flag, live seconds advancement within 2.2s, and plausible temp (-20..+70 C).
static uint8_t tRtc() {
  Tm a, b; if (rtcRead(a) != 0) return 0;
  int16_t st = rtcReg(0x0F); if (st < 0 || (st & 0x80)) return 0; // Fail if oscillator stopped (OSF=1)
  uint32_t t0 = millis(); bool moved = false;
  while (since(millis(), t0) < 2200) {
    wdt_reset();
    if (rtcRead(b) == 0 && b.s != a.s) { moved = true; break; }
    delay(50);
  }
  int16_t tq; if (!rtcTempQ(tq) || tq < -80 || tq > 280) return 0;      // -20 .. +70 C in 0.25 C steps
  return moved ? 1 : 0;
}

// Test t5: schedules a temporary 1-second DS3231 Alarm 1 two seconds ahead and verifies SQW pulls LOW and clears cleanly.
static uint8_t tSqw() {
  Tm a; if (rtcRead(a) != 0) return 0;
  int16_t st0 = rtcReg(0x0F);
  if (st0 >= 0) { uint8_t v = st0 & ~0x03; rtcPut(0x0F, &v, 1); }
  delay(5);
  if (sqwLow()) return 0;                                 // Fail if SQW is already stuck LOW before test

  uint8_t s = (a.s + 2) % 60, al[4] = { toBcd(s), 0x80, 0x80, 0x80 }, ctrl = 0x05; // Match seconds only, INTCN|A1IE
  rtcPut(0x07, al, 4); rtcPut(0x0E, &ctrl, 1);
  int16_t st = rtcReg(0x0F); if (st >= 0) { uint8_t v = st & ~0x03; rtcPut(0x0F, &v, 1); }

  uint8_t ok = 0; uint32_t t0 = millis();
  while (since(millis(), t0) < 4500) {                    // Wait up to 4.5s for SQW interrupt assertion
    wdt_reset();
    if (sqwLow()) { ok = 1; break; }
    delay(10);
  }
  st = rtcReg(0x0F); if (st >= 0) { uint8_t v = st & ~0x03; rtcPut(0x0F, &v, 1); } // Clear A1F flag
  delay(5); if (sqwLow()) ok = 0;                         // Confirm SQW released back HIGH
  programAlarms();                                        // Restore user alarms
  return ok;
}

// Test t6: nondestructively tests internal EEPROM last byte + ring validity, then external AT24C32 scratchpad & ring sync.
static uint8_t tEeprom() {
  if (cfgDirty) saveNow();
  uint8_t ok = 1;
  { uint16_t a = EEPROM.length() - 1; uint8_t keep = EEPROM.read(a);
    EEPROM.update(a, 0xA5); if (EEPROM.read(a) != 0xA5) ok = 0;
    EEPROM.update(a, 0x5A); if (EEPROM.read(a) != 0x5A) ok = 0;
    EEPROM.update(a, keep); }                             // Restore original tail byte
  Scan si; scanInt(si);
  if (!ok || !si.valid) { stLog(F("t6: internal EEPROM FAIL")); return 0; }
  if (!extProbe()) { stLog(F("t6: external EEPROM not found")); return 2; } // Optional chip -> "nonE" (2) if absent

  uint8_t pat[REC_LEN], chk[REC_LEN];
  for (uint8_t p = 0; p < 2; p++) {                       // Write/read two complementary test patterns to EXT_SCRATCH
    for (uint8_t i = 0; i < REC_LEN; i++) pat[i] = p ? (uint8_t)(0x5A + i) : (uint8_t)(0xA5 ^ i);
    if (!extPageWrite(EXT_SCRATCH, pat, REC_LEN) || !extReadBytes(EXT_SCRATCH, chk, REC_LEN) || memcmp(pat, chk, REC_LEN) != 0) {
      stLog(F("t6: external write/read-back FAIL (write-protected?)")); return 0;
    }
  }
  Scan se;
  if (!scanExt(se) || !se.valid || se.seq != si.seq) { stLog(F("t6: the two settings copies differ")); return 0; }
  return 1;
}

// Test t7: displays VCC supply rail ("U  XX" in tenths of a volt) and passes if within 4.50 V .. 5.50 V.
static uint8_t tSupply() {
  uint16_t mv = readVccMv(); uint8_t b[5] = { 0, 0, 0, 0, 0 };
  b[0] = seg('U'); put2(b, 3, mv / 100); setDisp(b, 0); stWait(1500);
  return (mv >= 4500 && mv <= 5500) ? 1 : 0;
}

// Test t8: displays raw A7 USB-sense ADC count ("USXXX") and passes if plausible; returns 2 ("nonE") if disabled/absent.
static uint8_t tUsb() {
#if USB_SENSE_MODE == 0
  return 2;
#else
  if (!usbSenseOn) return 2;
  uint16_t v = readUsbAdc(); uint8_t b[5];
  b[0] = seg('U'); b[1] = seg('S'); b[2] = seg('0' + v / 100 % 10); b[3] = seg('0' + v / 10 % 10); b[4] = seg('0' + v % 10);
  setDisp(b, 0); stWait(1800);
  return usbPlausible(v) ? 1 : 0;
#endif
}

// Runs the 8-step hardware self-test suite (t1..t8), reports PASS/FAIL/nonE per test, loops failing test IDs
// until any key is pressed (or 60s timeout), and restores normal alarm/WDT operation on exit.
static void selfTest() {
  wdt_disable(); bzStop(); ringing = false; displayStart();
#if SERIAL_LOG
  power_usart0_enable(); Serial.begin(115200); Serial.println(F("\n=== SELF TEST ==="));
#ifdef WIRE_HAS_TIMEOUT
  Serial.println(F("I2C timeout protection: on"));
#else
  Serial.println(F("I2C timeout protection: NOT in this Arduino core - a stuck I2C bus can hang the clock"));
#endif
#endif
  uint8_t res[8]; uint8_t (*const fn[8])() = { tDisplay, tBuzzer, tKeypad, tRtc, tSqw, tEeprom, tSupply, tUsb };
  for (uint8_t i = 0; i < 8; i++) {
    char t[6] = "t    "; t[1] = '1' + i; stShow(t, 0); stWait(700);
    res[i] = fn[i]();
    stShow(res[i] == 1 ? "PASS" : (res[i] == 0 ? "FAIL" : "nonE"), 0);
    bzPlay(res[i] == 1 ? SEQ_SAVED : SEQ_BAD); stWait(1100);
#if SERIAL_LOG
    Serial.print(F("t")); Serial.print(i + 1); Serial.println(res[i] == 1 ? F(" PASS") : (res[i] == 0 ? F(" FAIL") : F(" n/a")));
#endif
  }
  bool allOk = true; for (uint8_t i = 0; i < 8; i++) if (res[i] == 0) allOk = false;
  kpReset();
  uint32_t sumT = millis();
  while (since(millis(), sumT) < 60000UL) {
    stShow(allOk ? "PASS" : "FAIL", 0); if (allOk) bzPlay(SEQ_SAVED);
    for (uint8_t i = 0; i < 8 && !allOk; i++) {
      if (res[i] == 0) {
        char t[6] = "t    "; t[1] = '1' + i; stShow(t, 0);
        if (stWaitKey(1500) != 255) goto done;
      }
    }
    if (stWaitKey(allOk ? 30000 : 800) != 255) break;
    if (allOk) break;
  }
done:
  stWaitRelease(); kpReset(); programAlarms();
#if SERIAL_LOG
  Serial.flush(); Serial.end(); power_usart0_disable();
#endif
  lastKeyMs = millis(); lastRtcMs = 0; mode = MODE_TIME; viewIdx = 0;
#if ENABLE_WDT_RESET
  wdt_enable(WDTO_2S);
#endif
}

// =====================================================================
//  SETUP & MAIN LOOP
// =====================================================================

// Displays boot-time error `code` without clobbering an already-active higher-priority boot alert, and beeps SEQ_ERR3.
static void bootError(uint8_t code) {
  if (!errShowing(millis())) showError(code, 1600);
  bzPlay(SEQ_ERR3);
}

// Arduino hardware initialization: configures GPIO ports, disables unused peripherals, recovers/starts I2C,
// loads EEPROM settings, runs 900 ms lamp test (checking SET hold for boot self-test), detects USB sense & RTC,
// and prepares the clock for normal operation.
void setup() {
  PORTB |= DIG_B; PORTC |= DIG5;                          // Pre-latch digit PNPs OFF (HIGH) before enabling DDR outputs
  DDRD |= SEG_AF; DDRB |= DIG_B | SEG_G_DP; DDRC |= DIG5;

  pinMode(PIN_BUZ, OUTPUT); BUZ_OFF(); bzLevel = 0;
  pinMode(PIN_KEY, INPUT); pinMode(PIN_SQW, INPUT_PULLUP); pinMode(PIN_USB, INPUT);

  DIDR0 |= _BV(ADC2D);                                    // Disable digital input buffer on analog keypad pin A2

  power_spi_disable(); power_timer2_disable(); power_usart0_disable(); // Gate unused MCU peripherals to save power

  i2cInit();
  if (sdaLow()) i2cRecover();                             // Clear any wedged slave left mid-byte by a reset

  uint8_t cs = loadSettings();
  displayStart();

  uint8_t all[5] = { 0x7F, 0x7F, 0x7F, 0x7F, 0x7F }; setDisp(all, 8); // 900 ms all-segments lamp test ("88888" + colon)
  uint32_t t0 = millis(); bool wantTest = false;
  while (since(millis(), t0) < 900) {
    wdt_reset();
    if (SELFTEST_AT_BOOT && since(millis(), t0) > 500 && classifyKey(readKeyAdc()) == swIdxFor(B_SET)) wantTest = true;
  }
  lastKeyMs = millis();

  bool wdtReset = false;
#if ENABLE_WDT_RESET
  wdtReset = (mcusrCopy & _BV(WDRF)) != 0;
#endif

  usbSenseOn = detectUsbSense();
  updateUsb(millis(), true);

  int16_t st = rtcReg(0x0F);
  if (st < 0) rtcOk = false;
  else {
    if (st & 0x80) rtcLost = true;                        // DS3231 OSF=1 indicates RTC battery died or first power-up
    programAlarms();
  }

  if (wantTest) selfTest();
  if (cs == 2) bootError(5);                              // Settings corruption -> Error E5
  if (wdtReset) bootError(6);                             // Watchdog reset -> Error E6
  if (!rtcOk) { bzPlay(SEQ_ERR3); }

  lastRtcMs = 0; pollRtc(millis());

  if (rtcOk && rtcLost) {
    showError(2, 1600); bzPlay(SEQ_ERR3);                 // RTC lost time -> Error E2 and open clock editor
    startEditClock(true);
  }
  else if (cs == 3) {
    showMsg("rESt", 1500, false); bzPlay(SEQ_SAVED);      // Internal EEPROM restored from AT24C32 backup
  }
  else if (rtcOk && cs != 2 && !wdtReset) {
    bzPlay(SEQ_BOOT);
  }

  lastKeyMs = millis();
#if ENABLE_WDT_RESET
  wdt_enable(WDTO_2S);
#endif
}

// Main non-blocking cooperative scheduler: polls keypad, RTC, SQW alarm pin, and USB sense; updates buzzer and
// menu/view timeouts; flushes deferred EEPROM writes; renders display at 50 Hz; and enters deep sleep on battery.
void loop() {
  uint32_t now = millis();
  wdt_reset();

  pollKeys(now);
  KeyEv e; while (evPop(e)) { onKeyEvent(e, now); now = millis(); }

  pollRtc(now);
  if (needProgram && rtcOk) { programAlarms(); needProgram = false; }

  checkAlarmPin(now);
  updateUsb(now, false);

  if (ringing && since(now, ringStart) >= RING_MAX_MS) ringStop(); // Auto-silence unattended alarm after 5 minutes
  bzUpdate(now);

  if (edit != ED_NONE && since(now, lastKeyMs) > EDIT_TIMEOUT_MS) edit = ED_NONE; // Abort editing after 15s idle
  if (edit == ED_NONE && mode != MODE_TIME && since(now, lastKeyMs) > MODE_TIMEOUT_MS) mode = MODE_TIME; // Return from AL1/AL2 after 30s
  if (viewIdx && (int32_t)(now - viewUntil) > 0) viewIdx = 0; // Return from info sub-view after 3s

  if (cfgDirty && !ringing && since(now, lastKeyMs) >= SAVE_IDLE_MS) saveNow(); // Flush brightness after 3s idle
  else if (extBehind && extPresent && rtcOk && !ringing && edit == ED_NONE &&
           since(now, lastKeyMs) >= 10000UL && since(now, lastExtTry) >= 30000UL) {
    lastExtTry = now; retryExtSave();                     // Retry syncing external EEPROM every 30s when idle
  }

  static uint32_t lastRender = 0;
  if (now - lastRender >= 20) { lastRender = now; renderFrame(now); } // 50 Hz UI frame update

  if (usbSenseOn && !usbPresent && !ringing && edit == ED_NONE && since(now, lastKeyMs) >= AWAKE_MS &&
      !errShowing(now) && !msgShowing(now)) {
    if (cfgDirty) saveNow();                              // Persist pending changes before powering down
    mode = MODE_TIME; viewIdx = 0;
    sleepUntilEvent();                                    // Sleep until keypress, alarm SQW, or USB plug-in
  }
}

// =====================================================================
//  DETAILED USER GUIDE - CASIO-STYLE 4-BUTTON LED CLOCK (v2.3)
// =====================================================================
//
//  1. DISPLAY LAYOUT & COLON LED INDICATORS
//  ----------------------------------------
//  The display has 5 digits plus a center colon LED between Digit 3 and Digit 4:
//    - 12-Hour Mode: [A or P] [H1] [H2] : [M1] [M2]   (e.g., "A02:34", "P11:05")
//    - 24-Hour Mode: [blank ] [H1] [H2] : [M1] [M2]   (e.g., " 14:30", " 00:05")
//
//  What the Colon LED tells you in Time Mode:
//    - On USB / Charging Power:
//        * No alarm armed : Smooth 60 BPM human heartbeat pulse ("lub-dub" once/sec).
//        * Alarm armed    : Faster 120 BPM double-beat heartbeat pulse (twice/sec).
//    - On Battery Power (display stays lit for 4 seconds after a keypress):
//        * No alarm armed : Crisp 1 Hz blink (0.5 s ON / 0.5 s OFF).
//        * Alarm armed    : Crisp double-flash every second.
//    - Snoozing         : Slow steady 0.5 Hz blink (1 s ON / 1 s OFF).
//    - Alarm Ringing    : Rapid 4 Hz flash while display alternates Time & "AL  1"/"AL  2".
//
//  2. BUTTON CONTROLS OVERVIEW
//  ---------------------------
//  The four buttons from SW1 to SW4 are:
//    - MODE (SW1): Switch screens (Time -> Alarm 1 -> Alarm 2 -> Time) or Cancel edits.
//    - SET  (SW2): Tap to advance edit fields / show alarm details; Hold (2 s) to Edit or Save.
//    - UP   (SW3): Tap to cycle info views / toggle alarm / increment value (Hold to auto-repeat).
//    - DOWN (SW4): Tap to change brightness / toggle alarm / decrement value (Hold to auto-repeat).
//
//  Note: Holding UP or DOWN while editing starts slow repeat after 0.45 s and speeds up after 2.5 s.
//
//  3. NORMAL TIME MODE
//  -------------------
//    - Tap UP   : Cycles temporary 3-second info screens (returns automatically to Time):
//                   1) Date        : "dDD:MM"  (e.g., "d05:12" = 5th Dec)
//                   2) Year        : "yYYYY"   (e.g., "y2026")
//                   3) Temperature : "tXX:XC"  (e.g., "t27:5C" = 27.5 C, "-12:5C" = -12.5 C; colon = '.')
//                   4) Power       : " USb " (charging/USB) or " bAt " (battery), if USB sense is active
//                   5) Back to Time
//    - Tap DOWN : Cycles display brightness 1 (dimmest) through 5 (brightest), showing "br  1".."br  5".
//                 Automatically saved to EEPROM after 3 seconds of idle time.
//    - Tap MODE : Opens Alarm 1 screen.
//    - Hold SET (2 s): Enters Clock & System Settings Editor.
//
//  4. SETTING TIME, DATE & SYSTEM OPTIONS
//  --------------------------------------
//  Hold SET for 2 seconds from Time Mode to enter Clock Setup (active field blinks).
//    - Tap SET  : Moves to the next setting (wraps around 0 -> 8):
//                   Step 0 : Time Format   (" 12H " or " 24H ")  - UP/DOWN toggles
//                   Step 1 : Hours         (hours blink)         - UP/DOWN adjusts (always 0..23 internally; displays per format)
//                   Step 2 : Minutes       (minutes blink)       - UP/DOWN adjusts (0..59)
//                   Step 3 : Day           ("dDD:MM", DD blinks) - UP/DOWN adjusts (clamped to month/leap year)
//                   Step 4 : Month         ("dDD:MM", MM blinks) - UP/DOWN adjusts (1..12)
//                   Step 5 : Year          ("yYYYY" blinks)      - UP/DOWN adjusts (2020..2099)
//                   Step 6 : Key Beep      ("bEP 1" or "bEP 0")  - UP/DOWN toggles tactile click
//                   Step 7 : Hourly Chime  ("Ch  1" or "Ch  0")  - UP/DOWN toggles chime (double-beep at :00 from 07:00 to 21:59)
//                   Step 8 : Self-Test     ("tESt ")             - Tap UP to launch hardware diagnostics
//    - Hold SET (2 s) at ANY step : Saves time (seconds reset to :00) & settings, displays "donE".
//    - Tap/Hold MODE              : Cancels and discards all unsaved changes.
//    - Idle Timeout               : Automatically exits and discards changes after 15 seconds with no key press.
//
//  5. ALARM 1 & ALARM 2
//  --------------------
//  Tap MODE from Time Mode to view "AL  1", tap MODE again for "AL  2", tap MODE again for Time
//  (or hold MODE for 2 s from any alarm screen to jump straight back to Time; auto-returns after 30 s idle).
//    - While viewing an alarm:
//        * Steady colon = Alarm is ON; Colon off = Alarm is OFF.
//        * Tap UP or DOWN : Toggles the alarm ON (" on") or OFF (" oFF") and saves immediately.
//                           (Toggling an alarm off also cancels any active snooze for it.)
//        * Tap SET        : Displays a 3-second summary: "AL  1"/"AL  2" -> "on"/"oFF" -> Repeat mode.
//        * Hold SET (2 s) : Opens Alarm Editor for that alarm.
//    - Inside Alarm Editor (Step 0 -> Step 1 -> Step 2):
//        * Step 0 : Alarm Hour   (hours blink)   - UP/DOWN adjusts
//        * Step 1 : Alarm Minute (minutes blink) - UP/DOWN adjusts
//        * Step 2 : Repeat Rule  (label blinks)  - UP/DOWN selects:
//                     " onCE" = Once only (auto-disables after ringing)
//                     " 1-7 " = Every day (Mon-Sun)
//                     " 1-5 " = Weekdays only (Mon-Fri)
//                     " 6-7 " = Weekends only (Sat-Sun)
//        * Hold SET (2 s) : Saves & enables the alarm, then shows time remaining until it rings
//                           ("XXhYY" if under 48 hours, or "dXhYY" if 2+ days away).
//        * Tap/Hold MODE  : Cancels and discards edits.
//
//  6. WHEN AN ALARM RINGS & SNOOZE
//  -------------------------------
//  The buzzer escalates automatically over 60 seconds (gentle pings -> 1s beeps -> double beeps -> rapid alarm),
//  stopping automatically after 5 minutes if unattended.
//    - Tap ANY button        : SNOOZE for 5 minutes (displays "Sn  1" .. "Sn  3", max 3 snoozes per session).
//    - Hold ANY button (2 s) : STOP & silence the alarm completely (also cancels active snooze).
//                              (You can also press and keep holding 2 s in one motion to stop instead of snoozing.)
//
//  7. BATTERY DEEP SLEEP MODE
//  --------------------------
//  When USB power is unplugged (and A7 divider is detected), the display turns off after 4 seconds of inactivity
//  to enter ultra-low-power deep sleep (PWR_DOWN).
//    - Press ANY button to wake the clock and view the time for 4 seconds.
//    - Alarms still wake the clock and ring reliably from deep sleep via the DS3231 SQW interrupt.
//    - Plugging USB back in wakes the clock automatically into always-on mode.
//
//  8. BOOT LAMP TEST & HARDWARE SELF-TEST (t1..t8)
//  -----------------------------------------------
//  At power-up, all segments & colon light ("88888:") for 0.9 s as a visual lamp check.
//    - How to launch Self-Test:
//        1) Hold SET during the 0.9 s power-up lamp test, OR
//        2) Hold SET -> tap SET to Step 8 ("tESt ") -> tap UP.
//           (Blocked with "bUSy " if an alarm/snooze is due within 10 minutes.)
//    - Test Sequence:
//        * t1 Display : Sweeps segments, digits, colon, 0-9, "88888:". Confirm with UP=PASS, DOWN=FAIL, MODE=SKIP.
//        * t2 Buzzer  : Plays 3 tones ("bEEP"). Confirm with UP=PASS, DOWN=FAIL, MODE=SKIP.
//        * t3 Keypad  : Prompts "PrS 1".."PrS 4" — press SW1 (MODE), SW2 (SET), SW3 (UP), SW4 (DOWN) in order.
//        * t4 RTC     : Checks DS3231 communication, oscillator flag, 1s tick movement, and temp (-20..+70 C).
//        * t5 SQW     : Fires a 2-second test interrupt on A3 and confirms release.
//        * t6 EEPROM  : Tests internal ATmega EEPROM and external AT24C32 scratchpad/ring sync ("nonE" if absent).
//        * t7 Supply  : Displays MCU VCC ("U  50" = 5.0 V); passes if 4.50..5.50 V.
//        * t8 USB ADC : Displays raw A7 ADC reading ("USXXX"); "nonE" if divider not fitted.
//    - Press any key to exit the final PASS / FAIL summary screen.
//
//  9. ERROR CODES & STATUS MESSAGES
//  --------------------------------
//  Error Codes:
//    - E1 : DS3231 RTC not responding on I2C (check SDA/SCL wiring & power).
//    - E2 : RTC lost power/oscillator stopped (battery dead/first boot) -> clock editor opens automatically.
//    - E3 : RTC returned invalid/corrupt time data (check I2C bus noise / pull-ups).
//    - E4 : Keypad fault (ADC < 90 short to GND, or button held/stuck > 20 s).
//    - E5 : EEPROM settings corrupted and reset to factory defaults.
//    - E6 : Watchdog timer rebooted the MCU after a hang (only when ENABLE_WDT_RESET = 1).
//    - E7 : DS3231 SQW alarm line stuck LOW (alarms disabled until fault clears/reboot).
//    - E8 : USB sense A7 reading out of plausible range (clock stays awake as failsafe).
//
//  Status Messages:
//    - "donE " : Clock time & settings saved.
//    - "rESt " : Internal EEPROM was blank/damaged and automatically restored from AT24C32 backup.
//    - "bUSy " : Self-test refused because an alarm or snooze is due within 10 minutes.
//    - "br  X" : Brightness level changed (1..5).
//    - "Sn  X" : Alarm snoozed for 5 minutes (snooze count 1..3).
//    - "-----" : Waiting for first valid time read from RTC.
//
//  10. STORAGE ARCHITECTURE
//  ------------------------
//  Settings are dual-written with CRC-8 protection and monotonic sequence numbers into two circular ring buffers:
//    - Internal ATmega328P EEPROM : Bytes 0x000..0x07F (8 x 16-byte wear-leveling slots)
//    - External AT24C32 EEPROM    : Bytes 0x000..0x0FF (16 x 16-byte wear-leveling slots)
//    - AT24C32 Test Scratchpad    : Bytes 0xFF0..0xFFF (used only by self-test t6)
// =====================================================================