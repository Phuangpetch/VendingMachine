#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ============================================================
// Hardware pins (NodeMCU)
// ============================================================
static const uint8_t COIN_PIN  = D6;   // Coin pulse input (interrupt)
static const uint8_t BTN_PIN   = D4;   // Button (INPUT_PULLUP), pressed = LOW
static const uint8_t SERVO_PIN = D5;   // Servo signal (external 5V recommended)

// ============================================================
// LCD (I2C)
// ============================================================
static const uint8_t LCD_ADDR = 0x27;
static const uint8_t LCD_COLS = 16;
static const uint8_t LCD_ROWS = 2;
LiquidCrystal_I2C lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);

// ============================================================
// Coin finalize + debounce
// ============================================================
static const uint32_t COIN_WINDOW_MS    = 1200;
static const uint32_t COIN_DEBOUNCE_US  = 2500;
static const uint32_t COIN_MIN_TRAIN_MS = 25;
static const uint32_t COIN_MAX_TRAIN_MS = 2500;

// ============================================================
// Price / accounting
// ============================================================
static const int ITEM_PRICE_BAHT = 10;

static volatile uint32_t isrLastPulseUs = 0;
static volatile uint16_t isrPulseCount  = 0;
static volatile bool     isrPulseFlag   = false;

static uint32_t lastPulseMs  = 0;
static uint32_t trainStartMs = 0;

static int totalBaht = 0;
static int count1  = 0;
static int count2  = 0;
static int count5  = 0;
static int count10 = 0;

static bool vending = false;

// ============================================================
// Manual servo (NO Servo library)
// ============================================================

// Servo pulse tuning (microseconds)
static const uint16_t SERVO_MIN_US = 500;
static const uint16_t SERVO_MAX_US = 2600;

// Servo signal period
static const uint32_t SERVO_PERIOD_US = 20000; // 50Hz

// "Slow return" tuning
static const uint8_t  RETURN_STEP_DEG = 5;     // step for slow return 180->0
static const uint8_t  RETURN_HOLD_FRAMES = 3;  // 3 frames = 60ms per step (plus extra delay)
static const uint16_t RETURN_EXTRA_DELAY_MS = 10;

// Fast move + hold
static const uint16_t FAST_HOLD_0_MS   = 150;  // stabilize at 0 before jump
static const uint16_t FAST_HOLD_180_MS = 500;  // requested: hold at 180 for 0.5s

static uint16_t degToPulseUs(int deg) {
  if (deg < 0) deg = 0;
  if (deg > 180) deg = 180;
  uint32_t span = (uint32_t)(SERVO_MAX_US - SERVO_MIN_US);
  uint32_t us = (uint32_t)SERVO_MIN_US + (span * (uint32_t)deg) / 180UL;
  return (uint16_t)us;
}

static void servoPulseFrame(uint16_t pulseUs) {
  digitalWrite(SERVO_PIN, HIGH);
  delayMicroseconds(pulseUs);
  digitalWrite(SERVO_PIN, LOW);

  uint32_t rest = 0;
  if (pulseUs < SERVO_PERIOD_US) rest = SERVO_PERIOD_US - pulseUs;
  delayMicroseconds(rest);
}

static void holdAngleMs(int deg, uint32_t holdMs) {
  uint16_t pulseUs = degToPulseUs(deg);
  uint32_t frames = holdMs / 20;
  if (frames < 1) frames = 1;
  for (uint32_t i = 0; i < frames; i++) {
    servoPulseFrame(pulseUs);
  }
}

static void holdAngleFrames(int deg, uint8_t frames) {
  uint16_t pulseUs = degToPulseUs(deg);
  for (uint8_t i = 0; i < frames; i++) {
    servoPulseFrame(pulseUs);
  }
}

// Fast "jump" to target: just keep generating frames at that target for some ms
static void jumpToAngleHold(int deg, uint32_t holdMs) {
  holdAngleMs(deg, holdMs);
}

// Slow return: 180 -> 0 with step
static void slowReturn180to0() {
  for (int d = 180; d >= 0; d -= RETURN_STEP_DEG) {
    holdAngleFrames(d, RETURN_HOLD_FRAMES);
    if (RETURN_EXTRA_DELAY_MS) delay(RETURN_EXTRA_DELAY_MS);
  }
  // ensure exact 0
  holdAngleMs(0, 120);
}

// ============================================================
// ISR
// ============================================================
void ICACHE_RAM_ATTR coinISR() {
  if (vending) return;

  uint32_t nowUs = micros();
  if (nowUs - isrLastPulseUs < COIN_DEBOUNCE_US) return;

  isrLastPulseUs = nowUs;
  isrPulseCount++;
  isrPulseFlag = true;
}

// ============================================================
// LCD helpers (center + write only when changed)
// ============================================================
static String lastLine0 = "";
static String lastLine1 = "";

static String fit16(const String& s) {
  String out = s;
  if (out.length() > LCD_COLS) out = out.substring(0, LCD_COLS);
  while (out.length() < LCD_COLS) out += ' ';
  return out;
}

static String center16(const String& s) {
  String t = s;
  if (t.length() > LCD_COLS) t = t.substring(0, LCD_COLS);
  int pad = (int)(LCD_COLS - t.length()) / 2;
  String out = "";
  for (int i = 0; i < pad; i++) out += ' ';
  out += t;
  while (out.length() < LCD_COLS) out += ' ';
  return out;
}

static void lcdSetLine(uint8_t row, const String& text) {
  String t = fit16(text);
  if (row == 0) {
    if (t == lastLine0) return;
    lastLine0 = t;
  } else {
    if (t == lastLine1) return;
    lastLine1 = t;
  }
  lcd.setCursor(0, row);
  lcd.print(t);
}

static String coinLine(int baht) {
  return fit16("Coin: " + String(baht) + " Baht");
}

static void showInsert() {
  lcdSetLine(0, center16("Insert your coin"));
  lcdSetLine(1, coinLine(totalBaht));
}

static void showPressForItem() {
  lcdSetLine(0, center16("Press for item"));
  lcdSetLine(1, coinLine(totalBaht));
}

// ============================================================
// Coin mapping
// ============================================================
static int pulsesToBaht(int pulses) {
  if (pulses == 1)  return 1;
  if (pulses == 2)  return 2;
  if (pulses == 5)  return 5;
  if (pulses == 10) return 10;
  return 0;
}

static void addCoinValue(int v, int pulses) {
  totalBaht += v;
  if (totalBaht < 0) totalBaht = 0;
  if (totalBaht > 9999) totalBaht = 9999;

  if (v == 1)  count1++;
  if (v == 2)  count2++;
  if (v == 5)  count5++;
  if (v == 10) count10++;

  Serial.print("Coin finalized: pulses=");
  Serial.print(pulses);
  Serial.print(" => value=");
  Serial.print(v);
  Serial.println(" Baht");

  Serial.print("TOTAL: "); Serial.print(totalBaht); Serial.println(" Baht");
  Serial.println();
}

// ============================================================
// Button debounce
// ============================================================
static bool readButtonPressedEdge() {
  static uint8_t lastStable = HIGH;
  static uint8_t lastRead   = HIGH;
  static uint32_t lastChangeMs = 0;

  uint8_t r = digitalRead(BTN_PIN);
  if (r != lastRead) {
    lastRead = r;
    lastChangeMs = millis();
  }

  if (millis() - lastChangeMs >= 40) {
    if (lastStable != lastRead) {
      lastStable = lastRead;
      if (lastStable == LOW) return true;
    }
  }
  return false;
}

// ============================================================
// Vend action (NEW behavior)
// 0 -> 180 fast, hold 0.5s, then slow return to 0
// ============================================================
static void vendOneItem() {
  vending = true;

  Serial.println("VEND: FAST 0->180, hold 0.5s, slow back to 0");

  lcdSetLine(0, center16("Dispensing..."));
  lcdSetLine(1, center16("Please wait"));

  // Stabilize at 0 briefly
  jumpToAngleHold(0, FAST_HOLD_0_MS);

  // FAST jump to 180 (hold frames to actually reach)
  jumpToAngleHold(180, 180); // quick "drive" to 180
  // Hold at 180 for 0.5s (requested)
  jumpToAngleHold(180, FAST_HOLD_180_MS);

  // Slow return
  slowReturn180to0();

  // Deduct price
  totalBaht -= ITEM_PRICE_BAHT;
  if (totalBaht < 0) totalBaht = 0;

  Serial.print("VEND: done, remaining=");
  Serial.print(totalBaht);
  Serial.println(" Baht");
  Serial.println();

  vending = false;
}

// ============================================================
// Setup / Loop
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(200);

  pinMode(COIN_PIN, INPUT);
  pinMode(BTN_PIN, INPUT_PULLUP);

  pinMode(SERVO_PIN, OUTPUT);
  digitalWrite(SERVO_PIN, LOW);

  lcd.begin();
  lcd.backlight();
  lcd.clear();

  showInsert();

  attachInterrupt(digitalPinToInterrupt(COIN_PIN), coinISR, FALLING);

  Serial.println();
  Serial.println("=== Coin + LCD + Vend(10B) + Servo FAST(0->180) + slow return ===");
  Serial.println("Ready.");
  Serial.println();
}

void loop() {
  const uint32_t nowMs = millis();

  if (isrPulseFlag) {
    noInterrupts();
    isrPulseFlag = false;
    uint16_t pc = isrPulseCount;
    interrupts();

    if (pc == 1) trainStartMs = nowMs;
    lastPulseMs = nowMs;
  }

  if (!vending && isrPulseCount > 0) {
    const uint32_t silenceMs = nowMs - lastPulseMs;
    const uint32_t trainMs   = nowMs - trainStartMs;

    if (silenceMs >= COIN_WINDOW_MS) {
      noInterrupts();
      uint16_t pulses = isrPulseCount;
      isrPulseCount = 0;
      interrupts();

      if (trainMs >= COIN_MIN_TRAIN_MS && trainMs <= COIN_MAX_TRAIN_MS) {
        int v = pulsesToBaht((int)pulses);
        if (v > 0) addCoinValue(v, (int)pulses);
        else {
          Serial.print("Unknown pulses: ");
          Serial.println(pulses);
          Serial.println();
        }
      } else {
        Serial.print("Ignored train (ms): ");
        Serial.print(trainMs);
        Serial.print(" pulses=");
        Serial.println(pulses);
        Serial.println();
      }

      if (totalBaht >= ITEM_PRICE_BAHT) showPressForItem();
      else showInsert();
    }
  }

  if (!vending) {
    if (totalBaht >= ITEM_PRICE_BAHT) {
      showPressForItem();
      if (readButtonPressedEdge()) {
        if (totalBaht >= ITEM_PRICE_BAHT) vendOneItem();
        if (totalBaht >= ITEM_PRICE_BAHT) showPressForItem();
        else showInsert();
      }
    } else {
      showInsert();
    }
  }

  delay(5);
}

/*
  ===================== Simulated Run / Output =====================

  Case: total reaches 10+
    LCD:
      Press for item
      Coin: 10 Baht

  Press button:
    Serial:
      VEND: FAST 0->180, hold 0.5s, slow back to 0
      VEND: done, remaining=0 Baht

    Servo behavior:
      - drive to 0 for ~150ms
      - jump to 180 quickly (hold ~180ms)
      - hold at 180 for 500ms
      - return 180->0 step by step (RETURN_STEP_DEG=5)

  Tuning:
    - Faster return: increase RETURN_STEP_DEG (e.g., 10) or reduce RETURN_HOLD_FRAMES/RETURN_EXTRA_DELAY_MS
    - More reliable fast jump: increase the first jumpToAngleHold(180, 180) to 250-400ms
*/
