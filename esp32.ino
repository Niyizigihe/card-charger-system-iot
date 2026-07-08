#include <SPI.h>
#include <MFRC522.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <SPIFFS.h>

// ---------- RFID / SPI ----------
#define RST_PIN   22
#define SS_PIN    15
#define BALANCE_BLOCK  1

// ---------- I2C LCD ----------
#define I2C_SDA   21
#define I2C_SCL   19

// ---------- Serial2 to Arduino ----------
#define ARDUINO_RX  16
#define ARDUINO_TX  17

// ---------- Wi‑Fi & server ----------
const char* ssid     = "Samsung Galaxy A03";
const char* password = "password809";
const String serverUrl = "http://cardcharger.cu.ma/card/api/get_data.php";
const String kiosk_id = "KIOSK-01";

// ---------- Queue file ----------
const String queueFile = "/pending.txt";

MFRC522 rfid(SS_PIN, RST_PIN);
LiquidCrystal_I2C lcd(0x27, 16, 2);   // 0x27 or 0x3F

bool lcdAvailable = true;

// ---------- System state ----------
enum DisplayState {
  STATE_IDLE,
  STATE_SHOW_LOADED,          // deposit received, waiting for card
  STATE_SHOW_BALANCE,        // card tapped, no pending deposit
  STATE_SHOW_DEPOSIT_RESULT, // deposit applied, showing new balance & status
  STATE_SHOW_ERROR           // error messages (3-second timeout)
};

DisplayState currentState = STATE_IDLE;
unsigned long stateTimer = 0;          // used for timed states (balance, deposit result, error)
int pendingDeposit = 0;

bool cardInProgress = false;

// ---------- Wi‑Fi reconnect ----------
unsigned long lastReconnectAttempt = 0;
const unsigned long reconnectInterval = 30000;

// ---------- Queue processing cooldown ----------
unsigned long lastQueueProcess = 0;
const unsigned long queueInterval = 10000;

// ---------- Startup ----------
bool startupPhase = true;
unsigned long startupStartTime = 0;
unsigned long wifiOkShowTime = 0;
enum StartupState { SHOW_CONNECTING, SHOW_WIFI_OK };
StartupState startupState = SHOW_CONNECTING;

// ---- Serial2 line buffer (non‑blocking) ----
String serial2Buffer = "";

// ============================================================
void setup() {
  Serial.begin(115200);
  while (!Serial);

  // ---- SPI ----
  SPI.begin(14, 12, 13, 15);
  SPI.setFrequency(1000000);
  SPI.setDataMode(SPI_MODE0);

  pinMode(RST_PIN, OUTPUT);
  digitalWrite(RST_PIN, LOW);
  delay(50);
  digitalWrite(RST_PIN, HIGH);
  delay(150);

  rfid.PCD_Init();
  delay(20);

  // Advanced tuning (proven for your clone module)
  rfid.PCD_WriteRegister(MFRC522::RxThresholdReg, 0x44);
  rfid.PCD_WriteRegister(MFRC522::ModeReg, 0x3D);
  rfid.PCD_SetAntennaGain(rfid.RxGain_43dB);
  rfid.PCD_AntennaOn();
  delay(10);

  // ---- I2C LCD ----
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);
  Wire.setTimeOut(1000);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Connecting...");
  lcdAvailable = true;

  // ---- Wi‑Fi ----
  WiFi.begin(ssid, password);
  startupStartTime = millis();

  // ---- SPIFFS ----
  if (!SPIFFS.begin(true)) {
    Serial.println(F("SPIFFS mount failed!"));
    lcd.clear();
    lcd.print("SPIFFS Error");
    while (1) delay(1000);
  }

  Serial2.begin(9600, SERIAL_8N1, ARDUINO_RX, ARDUINO_TX);
  serial2Buffer.reserve(32);

  Serial.println(F("\n===== Full System Ready ====="));
  rfid.PCD_DumpVersionToSerial();
  Serial.println(F("Setup complete, entering loop."));
}

// ============================================================
void loop() {
  // ---------- Startup sequence ----------
  if (startupPhase) {
    if (WiFi.status() == WL_CONNECTED) {
      if (startupState == SHOW_CONNECTING) {
        if (lcdAvailable) { lcd.clear(); lcd.setCursor(0, 0); lcd.print("WiFi OK"); }
        Serial.println(F("WiFi OK"));
        wifiOkShowTime = millis();
        startupState = SHOW_WIFI_OK;
      } else if (millis() - wifiOkShowTime > 2000) {
        goToIdle();
        startupPhase = false;
        Serial.println(F("Startup finished – entering main loop."));
      }
    } else if (millis() - startupStartTime > 10000) {
      Serial.println(F("WiFi not connected after 10s – continuing offline."));
      goToIdle();
      startupPhase = false;
      Serial.println(F("Startup finished (offline)."));
    }
    delay(10);
    return;
  }

  // ---------- Wi‑Fi reconnect / status logging ----------
  static bool lastWiFiState = false;
  bool currentWiFi = (WiFi.status() == WL_CONNECTED);
  if (currentWiFi != lastWiFiState) {
    lastWiFiState = currentWiFi;
    if (currentWiFi) {
      Serial.println(F("WiFi reconnected."));
    } else {
      Serial.println(F("WiFi disconnected."));
    }
  }
  if (!currentWiFi && millis() - lastReconnectAttempt > reconnectInterval) {
    lastReconnectAttempt = millis();
    Serial.println(F("Attempting Wi‑Fi reconnect…"));
    WiFi.reconnect();
  }

  // ---------- Serial deposit (non‑blocking) ----------
  checkSerialDeposit();

  // ---------- Temporary display states ----------
  handleDisplayState();

  // ---------- Card detection ----------
  handleCardDetection();

  // ---------- Offline queue (with cooldown) ----------
  if (WiFi.status() == WL_CONNECTED && millis() - lastQueueProcess > queueInterval) {
    lastQueueProcess = millis();
    processQueue();
  }

  // ---------- Periodic scanning heartbeat ----------
  static unsigned long lastScanPrint = 0;
  if (millis() - lastScanPrint > 2000) {
    lastScanPrint = millis();
    byte comIrq = rfid.PCD_ReadRegister(MFRC522::ComIrqReg);
    byte errorReg = rfid.PCD_ReadRegister(MFRC522::ErrorReg);
    Serial.print(F("Scanning... ComIrq=0x")); Serial.print(comIrq, HEX);
    Serial.print(F(" ErrorReg=0x")); Serial.println(errorReg, HEX);
  }

  delay(1);
}

// ============================================================
// Helper function to quickly set an error message on LCD
// ============================================================
void showError(const String& msg) {
  if (lcdAvailable) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print(msg);
  }
  currentState = STATE_SHOW_ERROR;
  stateTimer = millis() + 3000;   // 3 seconds
}

// ============================================================
// Non‑blocking serial read
// ============================================================
void checkSerialDeposit() {
  while (Serial2.available() > 0) {
    char c = Serial2.read();
    if (c == '\n') {
      serial2Buffer.trim();
      if (serial2Buffer.startsWith("Amount=")) {
        int amount = serial2Buffer.substring(7).toInt();
        if (amount > 0 && pendingDeposit == 0) {
          pendingDeposit = amount;
          currentState = STATE_SHOW_LOADED;   // stay indefinitely, no timer
          if (lcdAvailable) {
            lcd.clear();
            lcd.setCursor(0, 0);
            lcd.print("Loaded: ");
            lcd.print(amount);
            lcd.print(" RWF");
            lcd.setCursor(0, 1);
            lcd.print("Tap card to recharge");
          }
          Serial.print(F("Serial deposit received: "));
          Serial.println(amount);
        }
      }
      serial2Buffer = "";
    } else if (c >= 32 && c <= 126) {
      serial2Buffer += c;
    }
  }
}

// ============================================================
void handleDisplayState() {
  // STATE_SHOW_LOADED never expires – it stays until card is tapped
  if (currentState == STATE_SHOW_LOADED) return;
  if (currentState == STATE_IDLE) return;

  // For timed states (balance, deposit result, error)
  if (currentState == STATE_SHOW_BALANCE || currentState == STATE_SHOW_DEPOSIT_RESULT || currentState == STATE_SHOW_ERROR) {
    if (millis() > stateTimer) {
      goToIdle();
    }
  }
}

// ============================================================
void goToIdle() {
  // If a deposit is pending, we never show the idle screen
  if (pendingDeposit > 0) {
    if (lcdAvailable) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Loaded: ");
      lcd.print(pendingDeposit);
      lcd.print(" RWF");
      lcd.setCursor(0, 1);
      lcd.print("Tap card to recharge");
    }
    currentState = STATE_SHOW_LOADED;   // keep it in loaded state
    return;
  }

  currentState = STATE_IDLE;
  if (lcdAvailable) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("Tap your card");
    updateWiFiStatusLine();
  }
}

void updateWiFiStatusLine() {
  if (!lcdAvailable) return;
  lcd.setCursor(0, 1);
  if (WiFi.status() == WL_CONNECTED) {
    lcd.print("WiFi:Connected ");
  } else {
    lcd.print("WiFi: No Conn ");
  }
}

// ============================================================
void handleCardDetection() {
  if (cardInProgress) return;

  if (!rfid.PICC_IsNewCardPresent()) return;

  Serial.println(F("\n-> Tag Radio Signal detected!"));

  if (!rfid.PICC_ReadCardSerial()) {
    Serial.println(F("❌ UID parsing failed – skipping"));
    showError("UID Read Error");   // <-- LCD now shows error
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
    return;
  }

  cardInProgress = true;

  // Print UID
  Serial.print(F("✅ UID: "));
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) Serial.print("0");
    Serial.print(rfid.uid.uidByte[i], HEX);
    Serial.print(" ");
  }
  Serial.println();

  // ---------- Authentication ----------
  MFRC522::MIFARE_Key keys[3];
  for (byte i = 0; i < 6; i++) keys[0].keyByte[i] = 0xFF;
  keys[1].keyByte[0] = 0xA0; keys[1].keyByte[1] = 0xA1; keys[1].keyByte[2] = 0xA2;
  keys[1].keyByte[3] = 0xA3; keys[1].keyByte[4] = 0xA4; keys[1].keyByte[5] = 0xA5;
  keys[2].keyByte[0] = 0xD3; keys[2].keyByte[1] = 0xF7; keys[2].keyByte[2] = 0xD3;
  keys[2].keyByte[3] = 0xF7; keys[2].keyByte[4] = 0xD3; keys[2].keyByte[5] = 0xF7;

  MFRC522::StatusCode status;
  bool authenticated = false;

  delay(10);
  Serial.println(F("Authenticating..."));
  for (byte k = 0; k < 3; k++) {
    status = rfid.PCD_Authenticate(
               MFRC522::PICC_CMD_MF_AUTH_KEY_A,
               BALANCE_BLOCK,
               &keys[k],
               &(rfid.uid));
    if (status == MFRC522::STATUS_OK) {
      authenticated = true;
      Serial.println(F("Authentication OK"));
      break;
    }
    Serial.print(F("Key ")); Serial.print(k); Serial.print(F(" failed: "));
    Serial.print(rfid.GetStatusCodeName(status));
    Serial.print(F(" (code ")); Serial.print(status); Serial.println(F(")"));
    rfid.PCD_StopCrypto1();
  }

  if (!authenticated) {
    Serial.println(F("❌ Authentication Failed"));
    if (lcdAvailable) { lcd.clear(); lcd.print("Auth Failed"); }
    // Use timed error state (3 seconds)
    currentState = STATE_SHOW_ERROR;
    stateTimer = millis() + 3000;
    finishCardTransaction();
    return;
  }

  // ---------- Read balance ----------
  byte readBuffer[18];
  byte size = sizeof(readBuffer);
  Serial.println(F("Reading balance block..."));
  status = rfid.MIFARE_Read(BALANCE_BLOCK, readBuffer, &size);
  if (status == MFRC522::STATUS_CRC_WRONG) {
    Serial.println(F("❌ CRC Error – hold card still"));
    showError("CRC Error");
    finishCardTransaction();
    return;
  }
  if (status != MFRC522::STATUS_OK) {
    Serial.print(F("❌ Read Failed: "));
    Serial.println(rfid.GetStatusCodeName(status));
    showError("Read Error");
    finishCardTransaction();
    return;
  }

  int currentBalance = (readBuffer[0] << 8) | readBuffer[1];
  Serial.print(F("Current Balance: "));
  Serial.print(currentBalance);
  Serial.println(F(" RWF"));

  // ---------- New card initialisation ----------
  if (currentBalance == 0) {
    Serial.println(F("🔄 New card – initializing with 1000 RWF..."));
    byte initBuf[16] = {0};
    initBuf[0] = (1000 >> 8) & 0xFF;
    initBuf[1] = 1000 & 0xFF;
    status = rfid.MIFARE_Write(BALANCE_BLOCK, initBuf, 16);
    if (status == MFRC522::STATUS_OK) {
      currentBalance = 1000;
      if (lcdAvailable) { lcd.clear(); lcd.setCursor(0,0); lcd.print("New card"); lcd.setCursor(0,1); lcd.print("Init 1000 RWF"); }
      Serial.println(F("✅ Initialized to 1000 RWF"));
      // Show for 3 seconds then go to idle (or deposit prompt)
      currentState = STATE_SHOW_ERROR;   // temporary, but we want timed
      stateTimer = millis() + 3000;
      // Actually STATE_SHOW_ERROR will cause goToIdle after timeout – that's fine.
    } else {
      Serial.print(F("❌ Write Failed: "));
      Serial.println(rfid.GetStatusCodeName(status));
      showError("Init Error");   // 3 seconds
    }
    finishCardTransaction();
    return;
  }

  // ---------- Apply deposit or show balance ----------
  if (pendingDeposit > 0) {
    Serial.print(F("Applying deposit of "));
    Serial.print(pendingDeposit);
    Serial.println(F(" RWF..."));
    int newBalance = currentBalance + pendingDeposit;
    byte writeBuf[16] = {0};
    writeBuf[0] = (newBalance >> 8) & 0xFF;
    writeBuf[1] = newBalance & 0xFF;
    status = rfid.MIFARE_Write(BALANCE_BLOCK, writeBuf, 16);
    if (status != MFRC522::STATUS_OK) {
      Serial.println(F("❌ Write Failed!"));
      showError("Write Error");   // 3 seconds
      finishCardTransaction();
      return;
    }

    String cardUID = "";
    for (byte i = 0; i < rfid.uid.size; i++) {
      if (rfid.uid.uidByte[i] < 0x10) cardUID += "0";
      cardUID += String(rfid.uid.uidByte[i], HEX);
    }
    cardUID.toUpperCase();

    bool sent = attemptSend(cardUID, pendingDeposit, newBalance);
    Serial.print(F("New balance: "));
    Serial.print(newBalance);
    Serial.println(F(" RWF"));
    Serial.println(sent ? F("Sent to server") : F("Queued (offline)"));

    if (lcdAvailable) {
      lcd.clear();
      lcd.setCursor(0,0);
      lcd.print("New Bal: "); lcd.print(newBalance); lcd.print(" RWF");
      lcd.setCursor(0,1);
      lcd.print(sent ? "Sent" : "Queued");
    }
    currentState = STATE_SHOW_DEPOSIT_RESULT;
    stateTimer = millis() + 3000;
    pendingDeposit = 0;
  } else {
    if (lcdAvailable) {
      lcd.clear();
      lcd.setCursor(0,0);
      lcd.print("Balance: "); lcd.print(currentBalance); lcd.print("RWF");
      updateWiFiStatusLine();
    }
    currentState = STATE_SHOW_BALANCE;
    stateTimer = millis() + 3000;
  }

  finishCardTransaction();
}

// ============================================================
void finishCardTransaction() {
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  cardInProgress = false;
  Serial.println(F("Card transaction finished.\n"));
}

// ============================================================
bool attemptSend(String cardUID, int amount, int newBalance) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("📴 No WiFi — queuing transaction"));
    queueTransaction(cardUID, amount, newBalance);
    return false;
  }

  HTTPClient http;
  http.setTimeout(3000);
  String url = serverUrl + "?kiosk_id=" + kiosk_id + "&card=" + cardUID +
               "&amount=" + String(amount) + "&balance=" + String(newBalance);

  Serial.println(F("🌐 Sending to server..."));
  Serial.print(F("   URL: "));
  Serial.println(url);

  http.begin(url);
  int httpCode = http.GET();

  if (httpCode > 0) {
    String response = http.getString();
    Serial.print(F("   HTTP Status: "));
    Serial.println(httpCode);
    Serial.print(F("   Response: "));
    Serial.println(response);

    http.end();

    if (httpCode == 200 && response.startsWith("OK")) {
      Serial.println(F("✅ Server confirmed save"));
      return true;
    } else {
      Serial.println(F("⚠ Server responded but did not confirm success — queuing anyway"));
      queueTransaction(cardUID, amount, newBalance);
      return false;
    }
  } else {
    // Negative httpCode means the request itself failed (DNS, timeout, connection refused, etc.)
    Serial.print(F("❌ Request failed: "));
    Serial.println(http.errorToString(httpCode));
    http.end();
    Serial.println(F("📦 Queuing transaction"));
    queueTransaction(cardUID, amount, newBalance);
    return false;
  }
}

// ============================================================
void queueTransaction(String cardUID, int amount, int newBalance) {
  File f = SPIFFS.open(queueFile, FILE_APPEND);
  if (f) {
    f.printf("%s,%d,%d\n", cardUID.c_str(), amount, newBalance);
    f.close();
    Serial.println(F("Transaction queued."));
  } else {
    Serial.println(F("Failed to open queue file!"));
  }
}

// ============================================================
void processQueue() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!SPIFFS.exists(queueFile)) return;

  File f = SPIFFS.open(queueFile, FILE_READ);
  if (!f) return;

  Serial.println(F("🔁 Processing offline queue..."));

  String unsent = "";
  int count = 0;
  while (f.available() && count < 3) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    int comma1 = line.indexOf(',');
    int comma2 = line.lastIndexOf(',');
    if (comma1 == -1 || comma2 == -1 || comma1 == comma2) continue;
    String uid  = line.substring(0, comma1);
    int amount  = line.substring(comma1 + 1, comma2).toInt();
    int balance = line.substring(comma2 + 1).toInt();

    HTTPClient http;
    http.setTimeout(3000);
    String url = serverUrl + "?kiosk_id=" + kiosk_id + "&card=" + uid +
                 "&amount=" + String(amount) + "&balance=" + String(balance);

    Serial.print(F("   Retrying queued tx for "));
    Serial.println(uid);
    Serial.print(F("   URL: "));
    Serial.println(url);

    http.begin(url);
    int code = http.GET();

    if (code > 0) {
      String response = http.getString();
      Serial.print(F("   HTTP Status: "));
      Serial.println(code);
      Serial.print(F("   Response: "));
      Serial.println(response);
      http.end();

      if (code == 200 && response.startsWith("OK")) {
        Serial.print(F("✅ Queued transaction sent: "));
        Serial.println(uid);
        count++;
      } else {
        Serial.println(F("⚠ Server did not confirm — keeping in queue"));
        unsent += line + "\n";
        break;
      }
    } else {
      Serial.print(F("❌ Still offline/unreachable: "));
      Serial.println(http.errorToString(code));
      http.end();
      unsent += line + "\n";
      break;
    }
    yield();
  }

  // Append remaining lines that weren't attempted this round
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) unsent += line + "\n";
  }
  f.close();

  if (unsent.length() == 0) {
    SPIFFS.remove(queueFile);
    Serial.println(F("All queued transactions sent – queue cleared."));
  } else {
    f = SPIFFS.open(queueFile, FILE_WRITE);
    if (f) {
      f.print(unsent);
      f.close();
    }
  }
}