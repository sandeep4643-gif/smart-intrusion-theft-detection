#include <SPI.h>
#include <MFRC522.h>

// ---------------- Pin Definitions ----------------
#define PIR_PIN       2
#define BT_STATE_PIN  5   // HIGH when HC-05 is connected
#define TRIG_PIN      6
#define ECHO_PIN      7
#define BUZZER_PIN    8
#define RST_PIN       9
#define SS_PIN        10

// ---------------- Thresholds & Timing ----------------
const float TRIGGER_DISTANCE_CM       = 10.0;     // Trigger threshold (< 10 cm)
const float STOP_DISTANCE_CM          = 20.0;     // Stop sounding if person moves > 20 cm backward
const unsigned long WAIT_BEFORE_BUZZ_MS = 5000UL; // 5-second wait when disconnected before sounding
const unsigned long BUZZ_INTERVAL_MS    = 250UL;
const unsigned long SCAN_INTERVAL_MS    = 200UL;
const unsigned long AUTH_WINDOW_MS      = 8000UL;
const unsigned long BT_TIMEOUT_MS       = 8000UL;

// ---------------- Authorized RFID Tag UID (RC522) ----------------
// Replace with your tag's hex UID bytes (e.g., {0x53, 0x9A, 0x21, 0x0B})
const byte AUTH_UID[] = {0x4A, 0x91, 0xAE, 0x02};
const byte AUTH_UID_LEN = sizeof(AUTH_UID);

MFRC522 rfid(SS_PIN, RST_PIN);

// ---------------- System State ----------------
bool systemEnabled = true;
bool buzzerActive = false;
bool buzzerState = false;
bool manualBuzzerLock = false;
bool btConnected = false;
bool prevBtConnected = false;
bool authorizedActive = false;
bool unauthEntryReported = false;
bool reachedCloseZone = false;

bool waitTimerRunning = false;
unsigned long closeStartMs = 0;
unsigned long authExpireMs = 0;
unsigned long lastScanMs = 0;
unsigned long lastBuzzToggleMs = 0;
unsigned long lastBtActivityMs = 0;
unsigned long lastUnauthAlertMs = 0;

String serialBuffer = "";

// ---------------- Function Prototypes ----------------
float readSingleDistanceCm();
float readFilteredDistanceCm();
void printScannedUid();
bool checkAuthorizedTag();
void resetWaitTimer();
void startBuzzer(const String& reason, bool fromManual = false);
void stopBuzzer(const String& reason, bool fromManual = false);
void updateBuzzer();
void updateBluetoothConnection();
void handleBluetoothInput();
void processCommand(String cmd);
void sendMobileMsg(const String& msg);

void setup() {
  Serial.begin(9600);

  pinMode(PIR_PIN, INPUT);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(BT_STATE_PIN, INPUT);

  digitalWrite(TRIG_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);

  SPI.begin();
  rfid.PCD_Init();
  delay(4);

  sendMobileMsg(F("THEFT SYSTEM READY: RC522 + <10 cm check active."));
}

void loop() {
  unsigned long now = millis();

  updateBluetoothConnection();
  handleBluetoothInput();

  // Send initial working statement once when Bluetooth connects
  if (btConnected && !prevBtConnected) {
    prevBtConnected = true;
    unauthEntryReported = false;
    sendMobileMsg(F("system is working"));
  } else if (!btConnected && prevBtConnected) {
    prevBtConnected = false;
    unauthEntryReported = false;
  }

  if (authorizedActive && ((long)(now - authExpireMs) >= 0)) {
    authorizedActive = false;
  }

  if (!systemEnabled) {
    resetWaitTimer();
    reachedCloseZone = false;
    unauthEntryReported = false;
    if (buzzerActive) {
      stopBuzzer(F("BUZZER STOPPED (System disabled)"), false);
    }
    updateBuzzer();
    return;
  }

  if (now - lastScanMs >= SCAN_INTERVAL_MS) {
    lastScanMs = now;

    // 1. RFID Tag Check (Authorized entry + special case: stops sounding buzzer)
    if (checkAuthorizedTag()) {
      authorizedActive = true;
      authExpireMs = now + AUTH_WINDOW_MS;
      manualBuzzerLock = false;
      reachedCloseZone = false;
      unauthEntryReported = false;
      resetWaitTimer();

      if (buzzerActive) {
        stopBuzzer(F("BUZZER STOPPED (Authorised RFID tag scanned)"), false);
      } else {
        sendMobileMsg(F("AUTHORISED PERSON"));
      }
    }

    float distanceCm = readFilteredDistanceCm();
    bool pirDetected = (digitalRead(PIR_PIN) == HIGH);

    // 2. Going backward past 20 cm stops sounding buzzer
    if (distanceCm > STOP_DISTANCE_CM) {
      reachedCloseZone = false;
      unauthEntryReported = false;
      resetWaitTimer();
      if (!manualBuzzerLock && buzzerActive) {
        stopBuzzer(F("BUZZER STOPPED (Moved > 20 cm away)"), false);
      }
      manualBuzzerLock = false;
    }

    // 3. Unauthorized presence & < 10 cm handling
    if (!authorizedActive) {
      bool underTenCm = (distanceCm > 0.0 && distanceCm < TRIGGER_DISTANCE_CM);
      bool unauthorizedApproaching = pirDetected || underTenCm;

      if (unauthorizedApproaching && btConnected && !unauthEntryReported) {
        unauthEntryReported = true;
        sendMobileMsg(F("ALERT: Unauthorised person entered / approaching"));
      }

      if (underTenCm) {
        if (!reachedCloseZone) {
          reachedCloseZone = true;
          manualBuzzerLock = false;
        }

        if (!btConnected) {
          // Bluetooth DISCONNECTED: wait 5 seconds at < 10 cm before sounding buzzer
          if (!buzzerActive && !manualBuzzerLock) {
            if (!waitTimerRunning) {
              waitTimerRunning = true;
              closeStartMs = now;
            } else if ((now - closeStartMs) >= WAIT_BEFORE_BUZZ_MS) {
              resetWaitTimer();
              startBuzzer(F("BUZZER SOUNDING (< 10 cm for 5s)"), false);
            }
          }
        } else {
          // Bluetooth CONNECTED: real-time alert and sounding status
          resetWaitTimer();
          if (!buzzerActive && !manualBuzzerLock) {
            startBuzzer(F("BUZZER SOUNDING (Unauthorised person < 10 cm)"), false);
          }
          if ((now - lastUnauthAlertMs) >= 3000UL) {
            lastUnauthAlertMs = now;
            sendMobileMsg(F("ALERT: Unauthorised person within 10 cm"));
          }
        }
      } else {
        resetWaitTimer();
      }
    } else {
      resetWaitTimer();
      if (buzzerActive && !manualBuzzerLock) {
        stopBuzzer(F("BUZZER STOPPED (Authorised person)"), false);
      }
    }
  }

  updateBuzzer();
}

float readSingleDistanceCm() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  long duration = pulseIn(ECHO_PIN, HIGH, 25000UL);
  if (duration == 0) {
    return -1.0;
  }
  return (duration * 0.0343f) / 2.0f;
}

float readFilteredDistanceCm() {
  float samples[3];
  int validCount = 0;

  for (int i = 0; i < 3; i++) {
    float d = readSingleDistanceCm();
    if (d > 0.0 && d < 400.0) {
      samples[validCount++] = d;
    }
    if (i < 2) {
      delayMicroseconds(400);
    }
  }

  if (validCount == 0) return -1.0;
  if (validCount == 1) return samples[0];
  if (validCount == 2) return (samples[0] + samples[1]) * 0.5f;

  for (int i = 0; i < 2; i++) {
    for (int j = i + 1; j < 3; j++) {
      if (samples[j] < samples[i]) {
        float tmp = samples[i];
        samples[i] = samples[j];
        samples[j] = tmp;
      }
    }
  }
  return samples[1];
}

void printScannedUid() {
  String uidStr = F("TAG UID:");
  for (byte i = 0; i < rfid.uid.size; i++) {
    uidStr += F(" 0x");
    if (rfid.uid.uidByte[i] < 0x10) {
      uidStr += '0';
    }
    uidStr += String(rfid.uid.uidByte[i], HEX);
  }
  uidStr.toUpperCase();
  Serial.println();
  sendMobileMsg(uidStr);
}

bool checkAuthorizedTag() {
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) {
    return false;
  }

  printScannedUid();

  bool isMatch = (rfid.uid.size == AUTH_UID_LEN);
  if (isMatch) {
    for (byte i = 0; i < AUTH_UID_LEN; i++) {
      if (rfid.uid.uidByte[i] != AUTH_UID[i]) {
        isMatch = false;
        break;
      }
    }
  }

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return isMatch;
}

void resetWaitTimer() {
  waitTimerRunning = false;
  closeStartMs = 0;
}

void startBuzzer(const String& reason, bool fromManual) {
  buzzerActive = true;
  buzzerState = true;
  lastBuzzToggleMs = millis();
  digitalWrite(BUZZER_PIN, HIGH);
  if (fromManual) {
    manualBuzzerLock = true;
  }
  if (btConnected || reason.length() > 0) {
    sendMobileMsg(reason);
  }
}

void stopBuzzer(const String& reason, bool fromManual) {
  buzzerActive = false;
  buzzerState = false;
  digitalWrite(BUZZER_PIN, LOW);
  if (fromManual) {
    manualBuzzerLock = true;
  }
  if (btConnected || reason.length() > 0) {
    sendMobileMsg(reason);
  }
}

void updateBuzzer() {
  if (!buzzerActive) {
    digitalWrite(BUZZER_PIN, LOW);
    return;
  }

  unsigned long now = millis();
  if (now - lastBuzzToggleMs >= BUZZ_INTERVAL_MS) {
    lastBuzzToggleMs = now;
    buzzerState = !buzzerState;
    digitalWrite(BUZZER_PIN, buzzerState ? HIGH : LOW);
  }
}

void updateBluetoothConnection() {
  bool statePinHigh = (digitalRead(BT_STATE_PIN) == HIGH);
  bool recentSerial = ((millis() - lastBtActivityMs) < BT_TIMEOUT_MS) && (lastBtActivityMs > 0);
  btConnected = statePinHigh || recentSerial;
}

void handleBluetoothInput() {
  while (Serial.available() > 0) {
    char ch = (char)Serial.read();
    lastBtActivityMs = millis();
    btConnected = true;

    if (ch == '\n' || ch == '\r') {
      serialBuffer.trim();
      if (serialBuffer.length() > 0) {
        processCommand(serialBuffer);
        serialBuffer = "";
      }
    } else if (serialBuffer.length() < 32) {
      serialBuffer += ch;
    }
  }
}

void processCommand(String cmd) {
  cmd.toUpperCase();

  if (cmd == "STOP" || cmd == "BUZ_OFF") {
    stopBuzzer(F("MOBILE ACTION: Buzzer stopped by mobile | BUZZER STOPPED"), true);
  } else if (cmd == "BUZ_ON") {
    startBuzzer(F("MOBILE ACTION: Buzzer turned ON by mobile | BUZZER SOUNDING"), true);
  } else if (cmd == "SYS_ON") {
    systemEnabled = true;
    manualBuzzerLock = false;
    sendMobileMsg(F("MOBILE ACTION: System enabled by mobile"));
  } else if (cmd == "SYS_OFF") {
    systemEnabled = false;
    manualBuzzerLock = false;
    resetWaitTimer();
    stopBuzzer(F("MOBILE ACTION: System disabled by mobile | BUZZER STOPPED"), false);
  } else if (cmd == "STATUS") {
    String info = F("BT:");
    info += btConnected ? F("CONN") : F("DISC");
    info += F(", BUZ:");
    info += buzzerActive ? F("SOUNDING") : F("STOPPED");
    info += F(", AUTH:");
    info += authorizedActive ? F("YES") : F("NO");
    sendMobileMsg(info);
  }
}

void sendMobileMsg(const String& msg) {
  Serial.println(msg);
}
