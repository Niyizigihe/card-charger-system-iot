#include <Arduino.h>
#include <LiquidCrystal_I2C.h>

const int coinPin    = 2;
const int BUTTON_PIN = 3;
const int BUZZER_PIN = 8;

// --- Coin detection (polling, rejects glitches) ---
const unsigned long MIN_PULSE_WIDTH = 15;   // ms – real coin signals are >20 ms, noise is <1 ms
const unsigned long COIN_DEBOUNCE   = 300;  // ms – min time between two valid coins
float totalAmount = 0.0;
bool coinInserted  = false;
bool lastDisplayedAmountChanged = false;     // flag to update LCD only when needed

// State machine variables
bool lastCoinState = HIGH;
bool coinPulseLocked = false;
unsigned long coinFallingTime = 0;
unsigned long lastCoinAccepted = 0;          // moved here (was static local)

// --- Post‑send cooldown ---
unsigned long ignoreCoinsUntil = 0;

// --- Button debounce ---
unsigned long lastButtonPress    = 0;
const unsigned long BUTTON_DEBOUNCE = 1000;
bool sending = false;

// --- LCD ---
LiquidCrystal_I2C lcd(0x27, 16, 2);

// Store previous total to detect changes
float previousTotalAmount = -1.0;

// -------------------------------------------------------
void setup() {
  Serial.begin(9600);
  pinMode(coinPin,    INPUT_PULLUP);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);

  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Insert coins:");
  lcd.setCursor(0, 1);
  lcd.print("0 RWF");
  previousTotalAmount = 0.0;
}

// -------------------------------------------------------
void loop() {
  // 1. Fast coin detection (no delays)
  detectCoins();

  // 2. Handle button
  handleButton();

  // 3. Update LCD only when the displayed amount changes
  if (totalAmount != previousTotalAmount) {
    previousTotalAmount = totalAmount;
    updateCoinDisplay();
  }

  // Small delay to keep the loop responsive while allowing other tasks
  delay(1);
}

// -------------------------------------------------------
// Poll the coin pin and validate pulse width & debounce
// -------------------------------------------------------
void detectCoins() {
  if (millis() < ignoreCoinsUntil) return;   // post‑send cooldown

  bool currentState = digitalRead(coinPin);

  // Falling edge (HIGH -> LOW)
  if (lastCoinState == HIGH && currentState == LOW) {
    coinFallingTime = millis();
    coinPulseLocked = false;
  }

  // If we are still LOW and haven't counted this pulse yet
  if (currentState == LOW && !coinPulseLocked) {
    if (millis() - coinFallingTime >= MIN_PULSE_WIDTH) {
      // Valid coin signal (lasts long enough)
      // Enforce debounce from last accepted coin
      if (millis() - lastCoinAccepted >= COIN_DEBOUNCE) {
        totalAmount += 100.0;
        coinInserted = true;
        lastCoinAccepted = millis();
        tone(BUZZER_PIN, 1000, 100);
      }
      // Lock this pulse to prevent multiple counts for the same LOW period
      coinPulseLocked = true;
    }
  }

  // Rising edge (LOW -> HIGH) – prepare for next pulse
  if (lastCoinState == LOW && currentState == HIGH) {
    coinPulseLocked = false;
  }

  lastCoinState = currentState;
}

// -------------------------------------------------------
// Update LCD with current total (called only when amount changes)
// -------------------------------------------------------
void updateCoinDisplay() {
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Deposited:");
  lcd.setCursor(0, 1);
  lcd.print(totalAmount, 0);
  lcd.print(" RWF");
}

// -------------------------------------------------------
// Button press: send total to ESP32, then reset
// -------------------------------------------------------
void handleButton() {
  int reading = digitalRead(BUTTON_PIN);
  if (reading == LOW && (millis() - lastButtonPress > BUTTON_DEBOUNCE)) {
    lastButtonPress = millis();
    sending = true;

    if (coinInserted && totalAmount > 0) {
      Serial.print("Amount=");
      Serial.println((int)totalAmount);

      tone(BUZZER_PIN, 1200, 150);
      delay(200);
      tone(BUZZER_PIN, 1200, 150);

      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Sending...");
      lcd.setCursor(0, 1);
      lcd.print((int)totalAmount);
      lcd.print(" RWF");

      // Reset everything
      totalAmount = 0.0;
      coinInserted = false;
      coinPulseLocked = false;
      previousTotalAmount = 0.0;   // force LCD update after reset

      delay(2000);

      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Insert coins:");
      lcd.setCursor(0, 1);
      lcd.print("0 RWF");

      // Cooldown to ignore glitches after sending
      ignoreCoinsUntil = millis() + 1500;
    }
    sending = false;
  }
}