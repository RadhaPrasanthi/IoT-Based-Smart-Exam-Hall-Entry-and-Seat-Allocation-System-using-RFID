
#define MQTT_MAX_PACKET_SIZE 512

/******* ZOHO + WIFI *******/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include "secrets.h"

/******* CORE LIBRARIES *******/
#include <SPI.h>
#include <MFRC522.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>
#include <RTClib.h>

/******* PIN DEFINITIONS *******/
#define SS_PIN        5
#define RST_PIN       15
#define SERVO_PIN     16
#define BUZZER_PIN    17
#define EMERGENCY_PIN 4

/******* OBJECTS *******/
LiquidCrystal_I2C lcd(0x27, 16, 2);
MFRC522 mfrc522(SS_PIN, RST_PIN);
Servo doorServo;
RTC_DS3231 rtc;

WiFiClientSecure net;
PubSubClient client(net);

/******* FLAGS *******/
bool cardHandled     = false;
bool emergencyActive = false;
bool absentMarked    = false;
bool wasExamRunning  = false;   // FIX #1: track exam state to reset absentMarked

/* LCD LOCK */
bool lcdLocked = false;
unsigned long lcdLockTime = 0;
const unsigned long LCD_HOLD_TIME = 3000;   // FIX #2: was defined but never consumed

/******* STUDENT DATA *******/
const int NUM_CARDS = 4;
const int UID_SIZE  = 4;

byte uidList[NUM_CARDS][UID_SIZE] = {
  {0xA3, 0x43, 0xE2, 0x2C},
  {0x13, 0xB6, 0xAC, 0x14},
  {0x15, 0xF5, 0xC9, 0x06},
  {0xC6, 0xF0, 0x4B, 0x06}
};

const char* nameList[NUM_CARDS] = {
  "Student_1",
  "Student_2",
  "Student_3",
  "Student_4"
};

bool studentAssigned[NUM_CARDS] = {false};
bool seatTaken[NUM_CARDS]       = {false};
int  seatNumber[NUM_CARDS]      = {0};

/******* SEAT LEDs *******/
int greenLED[NUM_CARDS] = {14, 13, 26, 33};
int redLED[NUM_CARDS]   = {25, 12, 27, 32};

unsigned long lastClockUpdate = 0;

/* ─────────────────────────────────────────────────────────
   WIFI  –  FIX #3: attempt limit + disconnect before reconnect
   ───────────────────────────────────────────────────────── */
void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  Serial.println("Connecting to WiFi...");
  WiFi.disconnect(true);
  delay(200);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi OK: " + WiFi.localIP().toString());
  } else {
    Serial.println("\nWiFi FAILED – will retry later");
  }
}

/* ─────────────────────────────────────────────────────────
   ZOHO MQTT  –  FIX #4: 5-second backoff, WiFi checked first
                 FIX #5: setInsecure/setServer moved to setup()
   ───────────────────────────────────────────────────────── */
void connectZoho() {
  if (client.connected()) return;

  static unsigned long lastAttempt = 0;
  if (millis() - lastAttempt < 5000) return;
  lastAttempt = millis();

  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    return;
  }

  Serial.println("Connecting to Zoho MQTT...");
  bool ok = client.connect(ZOHO_CLIENT_ID, ZOHO_USERNAME, ZOHO_AUTH_TOKEN);
  if (ok) {
    Serial.println("MQTT connected");
  } else {
    Serial.print("MQTT failed, rc=");
    Serial.println(client.state());
  }
}

/******* TIME STRING *******/
String getTimeString() {
  DateTime now = rtc.now();
  char buf[9];
  sprintf(buf, "%02d:%02d:%02d", now.hour(), now.minute(), now.second());
  return String(buf);
}

/******* PUBLISH PRESENT *******/
void publishPresent(const char* name, int seat) {
  if (!client.connected()) return;
  StaticJsonDocument<256> doc;
  doc["student"]    = name;
  doc["seat"]       = seat;
  doc["event"]      = "PRESENT";
  doc["time_stamp"] = getTimeString();
  char buffer[256];
  serializeJson(doc, buffer);
  client.publish(ZOHO_PUB_TOPIC, buffer);
  Serial.println(buffer);
}

/******* PUBLISH ABSENT *******/
void publishAbsent(const char* name) {
  if (!client.connected()) return;
  StaticJsonDocument<256> doc;
  doc["student"]    = name;
  doc["seat"]       = -1;
  doc["event"]      = "ABSENT";
  doc["time_stamp"] = getTimeString();
  char buffer[256];
  serializeJson(doc, buffer);
  client.publish(ZOHO_PUB_TOPIC, buffer);
  Serial.print("ABSENT -> ");
  Serial.println(name);
}

/******* UID MATCH *******/
bool matchUID(byte* uid, int& index) {
  for (int i = 0; i < NUM_CARDS; i++) {
    bool match = true;
    for (int j = 0; j < UID_SIZE; j++) {
      if (uid[j] != uidList[i][j]) { match = false; break; }
    }
    if (match) { index = i; return true; }
  }
  return false;
}

/******* HELPERS *******/
void beepOnce() {
  digitalWrite(BUZZER_PIN, HIGH);
  delay(150);
  digitalWrite(BUZZER_PIN, LOW);
}

void openDoor()  { doorServo.write(90); }
void closeDoor() { doorServo.write(0);  }

/******* EXAM TIME *******/
bool examRunning(DateTime now) {
  int startSec = (18 * 3600) + (02 * 60);   // 18:02 – update for production
  int endSec   = (18 * 3600) + (05 * 60);   // 18:05
  int nowSec   = now.hour() * 3600 + now.minute() * 60 + now.second();
  return (nowSec >= startSec && nowSec <= endSec);
}

/******* LCD CLOCK *******/
void showLiveClock(DateTime now) {
  lcd.setCursor(0, 0);
  lcd.print("Allocron Vault ");
  lcd.setCursor(0, 1);
  lcd.print("Time: ");
  if (now.hour()   < 10) lcd.print("0");
  lcd.print(now.hour());   lcd.print(":");
  if (now.minute() < 10) lcd.print("0");
  lcd.print(now.minute()); lcd.print(":");
  if (now.second() < 10) lcd.print("0");
  lcd.print(now.second());
}

/* ═══════════════════════════════════════════════════════
   SETUP
   ═══════════════════════════════════════════════════════ */
void setup() {
  Serial.begin(115200);

  pinMode(BUZZER_PIN,    OUTPUT);
  pinMode(EMERGENCY_PIN, INPUT_PULLUP);

  for (int i = 0; i < NUM_CARDS; i++) {
    pinMode(greenLED[i], OUTPUT);
    pinMode(redLED[i],   OUTPUT);
    digitalWrite(greenLED[i], HIGH);
    digitalWrite(redLED[i],   LOW);
  }

  doorServo.attach(SERVO_PIN);
  closeDoor();

  Wire.begin(21, 22);
  rtc.begin();

  // FIX #6: only reset RTC if battery died – preserves correct time on reboot
  if (rtc.lostPower()) {
    Serial.println("RTC lost power – setting compile time");
    rtc.adjust(DateTime(F(_DATE), F(TIME_)));
  }

  lcd.init();
  lcd.backlight();
  lcd.print("Allocron Vault");
  delay(1500);
  lcd.clear();

  SPI.begin();
  mfrc522.PCD_Init();

  // FIX #5: configure TLS and broker ONCE here, not on every reconnect
  net.setInsecure();
  client.setServer(ZOHO_MQTT_BROKER, 8883);

  connectWiFi();
  connectZoho();

  Serial.println("System Ready");
}

/* ═══════════════════════════════════════════════════════
   LOOP
   ═══════════════════════════════════════════════════════ */
void loop() {

  connectZoho();   // safe: has 5-second backoff + connected() guard
  client.loop();

  DateTime now = rtc.now();

  // FIX #2: unlock LCD after hold time expires
  if (lcdLocked && millis() - lcdLockTime >= LCD_HOLD_TIME) {
    lcdLocked = false;
    lcd.clear();
  }

  /* ── 🚨 EMERGENCY – HIGHEST PRIORITY ── */
  if (digitalRead(EMERGENCY_PIN) == LOW) {
    if (!emergencyActive) {
      emergencyActive = true;
      lcdLocked = false;          // FIX #7: clear stale LCD message on emergency
      openDoor();
      digitalWrite(BUZZER_PIN, HIGH);
      lcd.clear();
      lcd.setCursor(0, 0); lcd.print("EMERGENCY MODE");
      lcd.setCursor(0, 1); lcd.print("DOOR OPEN");
    }
    return;
  }

  if (emergencyActive) {
    emergencyActive = false;
    digitalWrite(BUZZER_PIN, LOW);
    closeDoor();
    lcd.clear();
  }

  /* ── 🔒 EXAM TIME – AUTO ABSENT ── */
  bool examNow = examRunning(now);

  // FIX #1: reset absentMarked when exam ends so next session works correctly
  if (!examNow && wasExamRunning) {
    absentMarked   = false;
    wasExamRunning = false;
    Serial.println("Exam ended – flags reset for next session");
  }

  if (examNow) {
    wasExamRunning = true;

    if (!absentMarked) {
      absentMarked = true;
      Serial.println("Marking ABSENT students...");
      for (int i = 0; i < NUM_CARDS; i++) {
        if (!studentAssigned[i]) publishAbsent(nameList[i]);
      }
    }

    closeDoor();
    if (!lcdLocked) {
      lcd.clear();
      lcd.setCursor(0, 0); lcd.print("EXAM RUNNING");
      lcd.setCursor(0, 1); lcd.print("ENTRY CLOSED");
    }
    return;
  }

  /* ── LIVE CLOCK ── */
  if (!lcdLocked && millis() - lastClockUpdate >= 1000) {
    showLiveClock(now);
    lastClockUpdate = millis();
  }

  /* ── RFID ── */
  if (mfrc522.PICC_IsNewCardPresent() && mfrc522.PICC_ReadCardSerial()) {

    if (!cardHandled) {
      beepOnce();
      int index = -1;

      if (matchUID(mfrc522.uid.uidByte, index)) {

        if (!studentAssigned[index]) {

          // FIX #8: safe seat picker – bounded loop prevents infinite hang
          int seat = -1;
          for (int attempt = 0; attempt < 100; attempt++) {
            int candidate = random(1, NUM_CARDS + 1);
            if (!seatTaken[candidate - 1]) { seat = candidate; break; }
          }

          if (seat == -1) {
            lcd.clear();
            lcd.print("No Seats Left!");
            lcdLocked   = true;
            lcdLockTime = millis();
          } else {
            studentAssigned[index] = true;
            seatTaken[seat - 1]    = true;
            seatNumber[index]      = seat;

            digitalWrite(greenLED[seat - 1], LOW);
            digitalWrite(redLED[seat - 1],   HIGH);

            publishPresent(nameList[index], seat);

            lcd.clear();
            lcd.print(nameList[index]);
            lcd.setCursor(0, 1);
            lcd.print("Seat:"); lcd.print(seat);
            lcd.print(" ");    lcd.print(getTimeString());

            lcdLocked   = true;
            lcdLockTime = millis();

            openDoor();
            delay(3000);
            closeDoor();
          }

        } else {
          lcd.clear();
          lcd.print("Already Alloc.");
          lcd.setCursor(0, 1);
          lcd.print("Seat:"); lcd.print(seatNumber[index]);
          lcdLocked   = true;
          lcdLockTime = millis();
        }

      } else {
        lcd.clear();
        lcd.print("Access Denied");
        lcd.setCursor(0, 1);
        lcd.print("Invalid Card");
        lcdLocked   = true;
        lcdLockTime = millis();
      }

      mfrc522.PICC_HaltA();
      mfrc522.PCD_StopCrypto1();
      cardHandled = true;
    }

  } else {
    cardHandled = false;
  }
}