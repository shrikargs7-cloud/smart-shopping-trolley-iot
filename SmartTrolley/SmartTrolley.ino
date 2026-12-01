#define ENABLE_USER_AUTH
#define ENABLE_DATABASE

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <LiquidCrystal_I2C.h>
#include <ArduinoJson.h>
#include <FirebaseClient.h>
#include <HX711.h>

// ==================================================
// WIFI AND FIREBASE CONFIGURATION
// ==================================================

#define WIFI_SSID       "chaaru"
#define WIFI_PASSWORD   "123456789"

#define API_KEY         "AIzaSyBdId6Lqg-zc5o0dTzrArcgS0-6lC5VFD8"
#define USER_EMAIL      "shrikargs7@gmail.com"
#define USER_PASSWORD   "Shri@1234"

#define DATABASE_URL \
  "https://inventory-fa492-default-rtdb.firebaseio.com/"

// ==================================================
// HARDWARE PINS
// ==================================================

#define RFID_SS_PIN     5
#define RFID_RST_PIN    4
#define BUZZER_PIN      13

// LED Indicator Pins
#define LED_GREEN_PIN   2    // Scan Success / Normal (Onboard / Green LED)
#define LED_RED_PIN     14   // Security Alert / Error / Lockout (Red LED)

#define SPI_SCK         18
#define SPI_MISO        19
#define SPI_MOSI        23

#define LCD_SDA         21
#define LCD_SCL         22

// 5kg Load Cell (HX711) Pins (D26 & D27 on 30-pin ESP32, or RX2/TX2)
#define HX711_DT_PIN    26   // Change to 16 if using GPIO 16 (RX2)
#define HX711_SCK_PIN   27   // Change to 17 if using GPIO 17 (TX2)

// ==================================================
// OBJECTS
// ==================================================

MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
LiquidCrystal_I2C lcd27(0x27, 16, 2);
LiquidCrystal_I2C lcd3F(0x3F, 16, 2);
bool isLcd3F = false;
HX711 scale;

using SSL_CLIENT = WiFiClientSecure;
SSL_CLIENT ssl_client;

using AsyncClient = AsyncClientClass;
AsyncClient aClient(ssl_client);

UserAuth user_auth(
  API_KEY,
  USER_EMAIL,
  USER_PASSWORD,
  3000
);

FirebaseApp app;
RealtimeDatabase Database;

// ==================================================
// STATE & ANTI-THEFT TRACKING
// ==================================================

bool firebaseReady = false;
bool lookupPending = false;
bool cardProcessed = false;
byte rfidVersion = 0x00;

String pendingUID = "";
String lastUID = "";

unsigned long lastScanTime = 0;
unsigned long lookupStartTime = 0;
unsigned long lastReconnectAttempt = 0;
unsigned long lastSessionPoll = 0;
unsigned long lastWeightPublish = 0;

const unsigned long SCAN_COOLDOWN_MS = 1800;
const unsigned long LOOKUP_TIMEOUT_MS = 6000;

// Per-User & Session Lockout State
bool isSessionPaid = false;
String currentSessionUser = "USER-101";
float expectedCartWeight = 0.0;
float actualCartWeight = 0.0;
float lastPublishedWeight = -999.0;
long lastRawAdc = 0;
float lastSignedGrams = 0.0;
bool hxEverReady = false;
unsigned long lastRfidRetry = 0;
bool securityAlarmActive = false;

// "One ID scan only once" session tracking
const int MAX_SESSION_TAGS = 50;
String scannedUIDs[MAX_SESSION_TAGS];
int scannedUIDCount = 0;

bool isTagAlreadyScanned(const String &uid) {
  for (int i = 0; i < scannedUIDCount; i++) {
    if (scannedUIDs[i] == uid) return true;
  }
  return false;
}

void registerScannedTag(const String &uid) {
  if (scannedUIDCount < MAX_SESSION_TAGS) {
    scannedUIDs[scannedUIDCount++] = uid;
  }
}

void resetSessionState() {
  scannedUIDCount = 0;
  isSessionPaid = false;
  expectedCartWeight = 0.0;
  securityAlarmActive = false;
  if (scale.is_ready()) {
    scale.tare();
  }
}

// ==================================================
// LCD HELPERS
// ==================================================

void showLCD(const String &line1, const String &line2) {
  LiquidCrystal_I2C &curLcd = isLcd3F ? lcd3F : lcd27;
  curLcd.clear();
  curLcd.setCursor(0, 0);
  curLcd.print(line1.substring(0, 16));
  curLcd.setCursor(0, 1);
  curLcd.print(line2.substring(0, 16));
}

String formatPrice(double price) {
  return "Rs." + String(price, 2);
}

// ==================================================
// BUZZER & LED ALARM ALERTS
// ==================================================

void updateStatusLEDs() {
  if (securityAlarmActive) {
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_RED_PIN, HIGH);
  } else {
    // Keep both LEDs OFF while idle; Green flashes on scan/checkout success, Red flashes on error/alarm
    digitalWrite(LED_GREEN_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
  }
}

void beepSuccess() {
  digitalWrite(LED_RED_PIN, LOW);
  digitalWrite(BUZZER_PIN, HIGH);
  digitalWrite(LED_GREEN_PIN, HIGH);
  delay(150);
  digitalWrite(BUZZER_PIN, LOW);
  delay(350); // Keep Green LED clearly visible for 500ms total
  digitalWrite(LED_GREEN_PIN, LOW);
  updateStatusLEDs();
}

void beepWarning() {
  digitalWrite(LED_GREEN_PIN, LOW);
  for (int i = 0; i < 2; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    digitalWrite(LED_RED_PIN, HIGH);
    delay(220);
    digitalWrite(BUZZER_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
    delay(140);
  }
  updateStatusLEDs();
}

void beepError() {
  digitalWrite(LED_GREEN_PIN, LOW);
  for (int i = 0; i < 3; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    digitalWrite(LED_RED_PIN, HIGH);
    delay(160);
    digitalWrite(BUZZER_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
    delay(140);
  }
  updateStatusLEDs();
}

void triggerAlarm(const String &line1, const String &line2) {
  showLCD(line1, line2);
  digitalWrite(LED_GREEN_PIN, LOW);

  for (int i = 0; i < 5; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    digitalWrite(LED_RED_PIN, HIGH);
    delay(180);
    digitalWrite(BUZZER_PIN, LOW);
    digitalWrite(LED_RED_PIN, LOW);
    delay(120);
  }
  // Keep Red LED lit while security alarm remains active
  updateStatusLEDs();
}

// ==================================================
// REPORT SECURITY ALERT TO FIREBASE
// ==================================================

void reportSecurityAlert(const String &title, const String &message) {
  JsonDocument doc;
  doc["alert"] = true;
  doc["title"] = title;
  doc["message"] = message;
  doc["timestamp"] = millis();

  String json;
  serializeJson(doc, json);

  Database.set<object_t>(
    aClient,
    "/active_sessions/TRL-01/security_alert",
    object_t(json),
    nullptr,
    "securityAlertSet"
  );
}

// ==================================================
// FIREBASE PRODUCT LOOKUP CALLBACK
// ==================================================

void productLookupCallback(AsyncResult &result) {
  if (!result.isResult()) {
    return;
  }

  if (result.isEvent()) {
    Serial.printf(
      "Firebase event: %s\n",
      result.eventLog().message().c_str()
    );
  }

  if (result.error().code() != 0) {
    Serial.printf(
      "Firebase error: %s, code: %d\n",
      result.error().message().c_str(),
      result.error().code()
    );

    showLCD("Firebase Error", "Check Serial");
    beepError();
    lookupPending = false;
    return;
  }

  if (!result.available()) {
    return;
  }

  // Ignore responses that do not belong to the current lookup.
  if (String(result.uid().c_str()) != "productLookup") {
    return;
  }

  String response = result.c_str();
  response.trim();

  Serial.println("Firebase response:");
  Serial.println(response);

  lookupPending = false;

  if (response == "null" || response.length() == 0) {
    showLCD("Unknown Product", pendingUID);
    Serial.println("Product UID not found.");
    beepError();
    return;
  }

  JsonDocument doc;
  DeserializationError parseError = deserializeJson(doc, response);

  if (parseError) {
    Serial.print("JSON parsing failed: ");
    Serial.println(parseError.c_str());
    showLCD("Invalid Product", "Check DB JSON");
    beepError();
    return;
  }

  String name = doc["name"] | doc["product_name"] | "Unnamed";
  String category = doc["category"] | "Unassigned";
  double price = doc["price"] | 0.0;
  int stock = doc["stock_quantity"] | doc["stock"] | 0;
  String expiry = doc["expiry_date"] | "Not set";
  float weightGrams = 250.0;
  if (doc.containsKey("weight_grams")) {
    weightGrams = doc["weight_grams"].as<float>();
  } else {
    // Tag tapped has no weight assigned yet: assign default weight to DB!
    Serial.println("No weight_grams in DB. Auto-assigning default 250.0g...");
    Database.set<object_t>(
      aClient,
      "/products/" + pendingUID + "/weight_grams",
      object_t(String("250.0")),
      nullptr,
      "assignWeight"
    );
  }

  Serial.println("Product found.");
  Serial.println("Name: " + name);
  Serial.println("Category: " + category);
  Serial.printf("Price: %.2f\n", price);
  Serial.printf("Stock: %d\n", stock);
  Serial.printf("Weight: %.1fg\n", weightGrams);

  if (stock <= 0) {
    showLCD(name, "OUT OF STOCK!");
    beepError();
    return;
  }

  // Register tag in current session so it cannot be scanned twice
  registerScannedTag(pendingUID);
  expectedCartWeight += weightGrams;

  // Log scan event with user_id tag so individual user carts filter accurately
  JsonDocument history;
  history["uid"] = pendingUID;
  history["name"] = name;
  history["category"] = category;
  history["price"] = price;
  history["stock_quantity"] = stock;
  history["weight_grams"] = weightGrams;
  history["user_id"] = currentSessionUser;
  history["event"] = "SCAN";
  history["timestamp"] = millis();

  String historyJson;
  serializeJson(history, historyJson);

  Database.set<object_t>(
    aClient,
    "/scan_history",
    object_t(historyJson),
    [](AsyncResult &r) {
      if (r.isResult()) {
        Serial.println("Scan history request completed.");
      }
    },
    "historyWrite"
  );

  // Sync updated expected weight and scanned count to active trolley session
  Database.set<object_t>(
    aClient,
    "/active_sessions/TRL-01/items_count",
    object_t(String(scannedUIDCount)),
    nullptr,
    "sessionCountUpdate"
  );
  Database.set<object_t>(
    aClient,
    "/active_sessions/TRL-01/expected_weight_grams",
    object_t(String(expectedCartWeight, 1)),
    nullptr,
    "sessionWeightUpdate"
  );

  // LCD display: product name + price and stock
  showLCD(name, formatPrice(price) + " Qty:" + String(stock));
  beepSuccess();
}

// ==================================================
// FIREBASE SESSION STATUS CALLBACK
// ==================================================

void sessionStatusCallback(AsyncResult &result) {
  if (!result.isResult() || !result.available()) return;
  if (String(result.uid().c_str()) != "sessionStatus") return;

  String response = result.c_str();
  response.trim();
  if (response == "null" || response.length() == 0) return;

  JsonDocument doc;
  if (deserializeJson(doc, response) == DeserializationError::Ok) {
    String status = doc["status"] | "ACTIVE";
    bool paid = doc["paid"] | false;
    String uid = doc["user_id"] | "USER-101";

    // Switch user if login modal updated user_id
    if (uid != currentSessionUser) {
      currentSessionUser = uid;
      resetSessionState();
      Serial.println("User session changed to: " + currentSessionUser);
      showLCD("Shopper Logged In", currentSessionUser);
      beepSuccess();
    }

    // Check for Security Alert triggered by Webpage (e.g., at checkout checking time)
    if (doc.containsKey("security_alert")) {
      bool alert = doc["security_alert"]["alert"] | false;
      if (alert) {
        if (!securityAlarmActive) {
          securityAlarmActive = true;
          String alertTitle = doc["security_alert"]["title"] | "CHECKOUT ALERT";
          String alertMsg = doc["security_alert"]["message"] | "WEIGHT MISMATCH";
          Serial.println("Webpage Checkout Security Alert Received: " + alertTitle);
          triggerAlarm("CHECKOUT ALERT", "WEIGHT MISMATCH");
        }
      } else {
        securityAlarmActive = false;
        updateStatusLEDs();
      }
    }

    if (status == "PAID" || paid) {
      if (!isSessionPaid) {
        isSessionPaid = true;
        Serial.println("Session status: PAID! Checkout lockout enabled.");
        showLCD("PAID: CHECKOUT", "Take Your Receipt");
        beepSuccess();
      }
    } else {
      if (isSessionPaid) {
        // Transitioned from PAID -> ACTIVE (new cart started on webpage)
        resetSessionState();
        Serial.println("New cart started! Session unlocked and scan list cleared.");
        showLCD("New Cart Ready", "Scan Your Card");
      }
      isSessionPaid = false;

      // Keep local scannedUIDs in sync with webpage cart (so clearing cart or removing an item allows re-scanning)
      int webScannedCount = doc.containsKey("scanned_count") ? (int)(doc["scanned_count"] | 0) : (int)(doc["items_count"] | -1);
      if (webScannedCount == 0 && scannedUIDCount > 0) {
        scannedUIDCount = 0;
        expectedCartWeight = 0.0;
        Serial.println("Webpage cart cleared. Local scanned tag list reset.");
      } else if (doc["scanned_uids"].is<JsonArray>()) {
        JsonArray arr = doc["scanned_uids"].as<JsonArray>();
        scannedUIDCount = 0;
        for (JsonVariant v : arr) {
          if (scannedUIDCount < MAX_SESSION_TAGS) {
            String t = v.as<String>();
            t.toUpperCase();
            scannedUIDs[scannedUIDCount++] = t;
          }
        }
      }
    }
  }
}

void pollSessionStatus() {
  if (!app.ready() || lookupPending) return;
  if (millis() - lastSessionPoll > 3000) {
    lastSessionPoll = millis();
    Database.get(
      aClient,
      "/active_sessions/TRL-01",
      sessionStatusCallback,
      false,
      "sessionStatus"
    );
  }
}

// ==================================================
// 5KG LOAD SENSOR (HX711) WEIGHT VERIFICATION
// ==================================================

void updateAndPublishWeight() {
  // 1. Non-blocking single-sample HX711 read whenever hardware has a fresh reading ready (~10Hz / 100ms)
  // Because scale.is_ready() is already true, scale.read() finishes in <0.1ms without blocking RFID or Wi-Fi!
  if (scale.is_ready()) {
    hxEverReady = true;
    lastRawAdc = scale.read();
    float scaleFactor = scale.get_scale();
    if (scaleFactor == 0.0f) scaleFactor = 420.0f;
    lastSignedGrams = (float)(lastRawAdc - scale.get_offset()) / scaleFactor;

    // fabs() works regardless of load cell mounting direction or A+/A- polarity; 3g deadband keeps empty at 0.0g
    float absGrams = fabs(lastSignedGrams);
    float instantWeight = (absGrams < 3.0f) ? 0.0f : absGrams;

    // Snap immediately on large jumps (>20g), smooth tiny fluctuations otherwise
    if (fabs(instantWeight - actualCartWeight) > 20.0f) {
      actualCartWeight = instantWeight;
    } else {
      actualCartWeight = (instantWeight * 0.7f) + (actualCartWeight * 0.3f);
      if (actualCartWeight < 3.0f) actualCartWeight = 0.0f;
    }
  }

  unsigned long now = millis();

  // 2. Re-check RC522 every 2.5s only if not detected yet (allows fixing loose wire live)
  if ((rfidVersion == 0x00 || rfidVersion == 0xFF) && (now - lastRfidRetry > 2500)) {
    lastRfidRetry = now;
    rfid.PCD_Init();
    rfidVersion = rfid.PCD_ReadRegister(MFRC522::VersionReg);
    if (rfidVersion != 0x00 && rfidVersion != 0xFF) {
      rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);
      rfid.PCD_AntennaOn();
      Serial.printf("RFID RC522 connected! Version: 0x%02X\n", rfidVersion);
      showLCD("RFID Connected!", "Scan Your Card");
      beepSuccess();
    }
  }

  // 3. Instant event-driven publish when weight changes by >= 3g (min 300ms throttle),
  //    plus a steady 2.0s heartbeat when idle
  bool weightChanged = fabs(actualCartWeight - lastPublishedWeight) >= 3.0f;
  bool shouldPublish = (weightChanged && (now - lastWeightPublish >= 300)) || (now - lastWeightPublish >= 2000);

  if (shouldPublish) {
    lastWeightPublish = now;
    lastPublishedWeight = actualCartWeight;

    Serial.printf(
      "[LIVE] Weight: %.1fg (signed: %.1fg | HX711: %s | Raw: %ld) | Expected: %.1fg | RFID: %s (0x%02X) | FB: %s\n",
      actualCartWeight,
      lastSignedGrams,
      hxEverReady ? "READY" : "NOT_READY",
      lastRawAdc,
      expectedCartWeight,
      (rfidVersion == 0x00 || rfidVersion == 0xFF) ? "NOT DETECTED" : "OK",
      rfidVersion,
      app.ready() ? "OK" : "WAIT"
    );

    if (app.ready() && !lookupPending) {
      Database.set<object_t>(
        aClient,
        "/active_sessions/TRL-01/actual_weight_grams",
        object_t(String(actualCartWeight, 1)),
        nullptr,
        "weightSet"
      );
    }
  }
}

// ==================================================
// RFID SCANNER
// ==================================================

String readUID() {
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) {
      uid += "0";
    }
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  return uid;
}

void scanRFID() {
  if (lookupPending) {
    // Self-recover if a Firebase lookup ever times out so RFID scanning never deadlocks
    if (millis() - lookupStartTime > LOOKUP_TIMEOUT_MS) {
      Serial.println("Lookup timed out. Resetting lookupPending flag.");
      lookupPending = false;
    } else {
      return;
    }
  }

  // Robust card wake-up
  byte bufferATQA[2];
  byte bufferSize = sizeof(bufferATQA);
  MFRC522::StatusCode status = rfid.PICC_WakeupA(bufferATQA, &bufferSize);

  if (status != MFRC522::STATUS_OK && !rfid.PICC_IsNewCardPresent()) {
    cardProcessed = false;
    return;
  }

  if (!rfid.PICC_ReadCardSerial()) {
    return;
  }

  String uid = readUID();

  // Avoid duplicate lookups while a card remains physically resting on the reader
  if (cardProcessed &&
      uid == lastUID &&
      millis() - lastScanTime < SCAN_COOLDOWN_MS) {
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
    return;
  }

  cardProcessed = true;
  lastUID = uid;
  lastScanTime = millis();

  Serial.println("-------------------------");
  Serial.println("Card UID: " + uid);

  // 1. Post-Payment Checkout Lockout Check
  if (isSessionPaid) {
    Serial.println("ALERT: Scan attempted after payment completed!");
    triggerAlarm("CART IS PAID!", "Scan Locked");
    reportSecurityAlert("Scan Blocked: Cart Paid",
      "User attempted to scan tag " + uid + " after checkout was completed!");
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
    return;
  }

  // 2. "One ID scan only once" Verification
  if (isTagAlreadyScanned(uid)) {
    Serial.println("ALERT: Duplicate scan! Tag already registered in this cart: " + uid);
    showLCD("ALREADY SCANNED!", "1 Tag = 1 Item");
    beepWarning();
    rfid.PICC_HaltA();
    rfid.PCD_StopCrypto1();
    return;
  }

  pendingUID = uid;

  if (!app.ready()) {
    Serial.println("Firebase is not ready.");
    showLCD("Firebase Not", "Ready Yet");
    beepError();
  } else {
    lookupPending = true;
    lookupStartTime = millis();

    // Give immediate feedback while fetching product data
    beepSuccess();
    showLCD("Looking up...", uid);

    String path = "/products/" + uid;
    Serial.print("Firebase GET path: ");
    Serial.println(path);

    Database.get(
      aClient,
      path,
      productLookupCallback,
      false,
      "productLookup"
    );
  }

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// ==================================================
// SETUP
// ==================================================

void setup() {
  Serial.begin(115200);

  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_RED_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  digitalWrite(LED_GREEN_PIN, LOW);
  digitalWrite(LED_RED_PIN, LOW);

  // Startup LED self-test so wiring & polarity can be verified immediately on boot
  Serial.println("LED Self-Test: GREEN (D2) ON...");
  digitalWrite(LED_GREEN_PIN, HIGH);
  delay(600);
  digitalWrite(LED_GREEN_PIN, LOW);

  Serial.println("LED Self-Test: RED (D14) ON...");
  digitalWrite(LED_RED_PIN, HIGH);
  delay(600);
  digitalWrite(LED_RED_PIN, LOW);
  Serial.println("LED Self-Test complete.");

  // LCD initialization & I2C Address Auto-Detection (0x27 or 0x3F)
  Wire.begin(LCD_SDA, LCD_SCL);
  Wire.beginTransmission(0x27);
  if (Wire.endTransmission() != 0) {
    Wire.beginTransmission(0x3F);
    if (Wire.endTransmission() == 0) {
      isLcd3F = true;
      Serial.println("I2C LCD automatically detected at address 0x3F");
    } else {
      Serial.println("Warning: LCD not responding at 0x27 or 0x3F. Check SDA(21)/SCL(22) wiring and 5V power.");
    }
  } else {
    Serial.println("I2C LCD automatically detected at address 0x27");
  }

  if (isLcd3F) {
    lcd3F.init();
    lcd3F.backlight();
  } else {
    lcd27.init();
    lcd27.backlight();
  }

  showLCD("Smart Trolley", "Starting...");

  // 5kg Load Cell (HX711) initialization
  scale.begin(HX711_DT_PIN, HX711_SCK_PIN);
  scale.set_scale(420.0); // Calibration factor for 5kg load cell in grams
  delay(300);
  for (int i = 0; i < 10 && !scale.is_ready(); i++) {
    delay(100);
  }
  if (scale.is_ready()) {
    scale.tare(10); // Take 10 samples to ensure zeroed tare on boot
    Serial.println("HX711 5kg Load Sensor initialized and tared to 0g.");
  } else {
    Serial.println("HX711 Load Cell waiting for connection...");
  }

  // RFID hardware reset pulse
  pinMode(RFID_RST_PIN, OUTPUT);
  digitalWrite(RFID_RST_PIN, LOW);
  delay(50);
  digitalWrite(RFID_RST_PIN, HIGH);
  delay(50);

  // RFID initialization
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, RFID_SS_PIN);
  rfid.PCD_Init();
  delay(100);

  rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);
  rfid.PCD_AntennaOn();

  byte txControl = rfid.PCD_ReadRegister(MFRC522::TxControlReg);
  if ((txControl & 0x03) != 0x03) {
    rfid.PCD_WriteRegister(MFRC522::TxControlReg, 0x83);
  }

  rfidVersion = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  if (rfidVersion == 0x00 || rfidVersion == 0xFF) {
    showLCD("RFID Warning", "Check Wiring");
    Serial.printf("RC522 communication warning: Version 0x%02X. Check 3.3V, GND, D5(SS), D18(SCK), D19(MISO), D23(MOSI), D4(RST).\n", rfidVersion);
    beepError();
    delay(1500);
  } else {
    Serial.printf("RFID RC522 OK! Version: 0x%02X\n", rfidVersion);
  }

  // Wi-Fi Connection
  showLCD("Connecting WiFi", "");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long wifiStart = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - wifiStart < 20000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("Wi-Fi connected.");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("Wi-Fi connection failed.");
    showLCD("WiFi Failed", "Check Network");
    beepError();
    return;
  }

  // FirebaseClient TLS configuration
  ssl_client.setInsecure();
  Serial.println("Initializing Firebase...");

  initializeApp(aClient, app, getAuth(user_auth));
  app.getApp<RealtimeDatabase>(Database);
  Database.url(DATABASE_URL);

  showLCD("Firebase Login", "In Progress");
  beepSuccess();

  Serial.println("Setup complete.");
}

// ==================================================
// MAIN LOOP
// ==================================================

void loop() {
  app.loop();

  if (WiFi.status() != WL_CONNECTED && millis() - lastReconnectAttempt > 10000) {
    lastReconnectAttempt = millis();
    WiFi.reconnect();
  }

  if (app.ready() && !firebaseReady) {
    firebaseReady = true;
    Serial.println("Firebase authenticated.");
    showLCD("System Ready", "Scan Your Card");
    updateStatusLEDs();
  }

  scanRFID();
  pollSessionStatus();
  updateAndPublishWeight();

  delay(5);
}
