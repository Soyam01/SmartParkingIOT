#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP32Servo.h>
#include <WebServer.h>
#include <LiquidCrystal_I2C.h>
#include <Wire.h>

// ================== WiFi HOTSPOT CONFIG ==================
const char* ap_ssid = "SmartParking_ESP32";
const char* ap_password = "parking2026";   // Must be at least 8 characters

// Your laptop's IP when connected to the ESP32 hotspot
const char* springServer = "http://192.168.4.2:8080";

#define NUM_SPOTS 5

// ================== YOUR EXISTING PIN CONFIG (UNCHANGED) ==================
const int trigPins[NUM_SPOTS] = {5, 26, 2, 15, 13};
const int echoPins[NUM_SPOTS] = {18, 25, 21, 22, 23};

#define SERVO_PIN 12

// MG995 gate positions. Adjust these two values if the horn is mounted on
// a different spline: closed should be parallel to the servo body and open
// should point upward.
const int GATE_CLOSED_ANGLE = 90;
const int GATE_OPEN_ANGLE = 180;
const unsigned long ENTRY_HOLD_MS = 18000UL;
const unsigned long EXIT_HOLD_MS = 20000UL;

// ================== LCD PINS (Safe) ==================
#define LCD_SDA 32
#define LCD_SCL 33
LiquidCrystal_I2C lcd(0x27, 16, 2);   // Try 0x3F if not working

Servo gateServo;
WebServer server(80);

#define OCCUPIED_DISTANCE_CM 10.0

bool parkingFull = false;
int gateSpotNumber = 0;  // Arrival destination, if any.
unsigned long gateHoldStartedAt = 0;
unsigned long gateHoldMs = 0;  // Zero when the gate is closed.

void showParkingMessage() {
  lcd.clear();
  lcd.setCursor(0, 0);
  if (parkingFull) {
    lcd.print("Parking is full");
  } else if (gateSpotNumber != 0) {
    lcd.print("Welcome,");
    lcd.setCursor(0, 1);
    lcd.print("Go to spot ");
    lcd.print(gateSpotNumber);
  } else {
    lcd.print("Welcome to,");
    lcd.setCursor(0, 1);
    lcd.print("Virinchi Parking");
  }
}

// ================== SMOOTH GATE ==================
void moveServoSmooth(int startAngle, int endAngle, int delayMs = 20) {
  if (startAngle < endAngle) {
    for (int pos = startAngle; pos <= endAngle; pos++) {
      gateServo.write(pos);
      delay(delayMs);
    }
  } else {
    for (int pos = startAngle; pos >= endAngle; pos--) {
      gateServo.write(pos);
      delay(delayMs);
    }
  }
}

void openMainGate(int spotNumber, unsigned long holdMs) {
  if (gateHoldMs == 0) {
    gateSpotNumber = spotNumber;
    if (spotNumber != 0) {
      showParkingMessage();
      Serial.printf("Welcome, go to spot %d\n", spotNumber);
    }

    Serial.println("OPENING MAIN GATE SLOWLY...");
    moveServoSmooth(GATE_CLOSED_ANGLE, GATE_OPEN_ANGLE, 18);
  }
  gateHoldStartedAt = millis();
  gateHoldMs = holdMs;
}

// ================== HTTP HANDLER ==================
void handleGateOpen() {
  String spotText = server.arg("spot");
  int spotNumber = spotText.toInt();

  if (!server.hasArg("spot") ||
      spotNumber < 1 ||
      spotNumber > NUM_SPOTS ||
      spotText != String(spotNumber)) {
    server.send(400, "text/plain", "A valid spot from 1 to 5 is required");
    return;
  }
  if (gateHoldMs != 0) {
    server.send(409, "text/plain", "Gate is already open");
    return;
  }

  // Reply before moving the servo.
  server.send(200, "text/plain", "Opening Gate");
  openMainGate(spotNumber, ENTRY_HOLD_MS);
}

// ================== IMPROVED SEND STATUS ==================
bool sendSpotStatus(int spotIndex, const String& status) {
  HTTPClient http;
  http.setConnectTimeout(1000);
  http.setTimeout(1000);
  String url = String(springServer) + "/api/spot/update?spot=" + String(spotIndex + 1);
  
  Serial.printf("Sending -> Spot %d | %s | URL: %s\n", spotIndex + 1, status.c_str(), url.c_str());

  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  String payload = "{\"status\":\"" + status + "\"}";

  int httpCode = http.POST(payload);
  bool sent = httpCode >= 200 && httpCode < 300;

  if (httpCode > 0) {
    Serial.printf("Spot %d | %s | %s | HTTP %d\n",
                  spotIndex + 1, status.c_str(), sent ? "SUCCESS" : "FAILED", httpCode);
  } else {
    Serial.printf("Spot %d → %s | FAILED | Error: %s\n", 
                  spotIndex + 1, status.c_str(), http.errorToString(httpCode).c_str());
  }
  
  http.end();
  return sent;
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("=== Smart Parking - 5 Spots + LCD ===");

  // Initialize LCD
  Wire.begin(LCD_SDA, LCD_SCL);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  lcd.print(" Smart Parking");
  lcd.setCursor(0,1);
  lcd.print(" Initializing...");
  delay(2000);

  // Initialize Sensors
  for (int i = 0; i < NUM_SPOTS; i++) {
    pinMode(trigPins[i], OUTPUT);
    pinMode(echoPins[i], INPUT);
    Serial.printf("Spot %d → Trig:%d | Echo:%d\n", i+1, trigPins[i], echoPins[i]);
  }

  // Servo
  gateServo.attach(SERVO_PIN);
  gateServo.write(GATE_CLOSED_ANGLE);
  Serial.println("Servo initialized on pin 12");

  // Start WiFi Hotspot (Access Point)
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ap_ssid, ap_password);
  Serial.println("\nHotspot Started! ESP32 IP: " + WiFi.softAPIP().toString());

  lcd.clear();
  lcd.print("Hotspot Ready!");
  lcd.setCursor(0,1);
  lcd.print(WiFi.softAPIP());
  delay(1500);

  server.on("/gate/open", HTTP_GET, handleGateOpen);
  server.begin();
  Serial.println("System Ready");

  showParkingMessage();
}

bool gateHoldElapsed() {
  return gateHoldMs != 0 && millis() - gateHoldStartedAt >= gateHoldMs;
}

void scanParkingSpots() {
  static unsigned long lastSpotScan = 0;
  unsigned long now = millis();
  if (now - lastSpotScan < 1000UL) return;
  lastSpotScan = now;

  static bool lastReading[NUM_SPOTS] = {};
  static bool confirmedOccupied[NUM_SPOTS] = {};
  bool occupied[NUM_SPOTS];
  bool allOccupied = true;
  bool departureDetected = false;
  for (int i = 0; i < NUM_SPOTS; i++) {
    digitalWrite(trigPins[i], LOW);
    delayMicroseconds(3);
    digitalWrite(trigPins[i], HIGH);
    delayMicroseconds(10);
    digitalWrite(trigPins[i], LOW);

    long duration = pulseIn(echoPins[i], HIGH, 8000);
    float distance = (duration == 0) ? 999.0 : duration * 0.0343 / 2.0;

    occupied[i] = distance <= OCCUPIED_DISTANCE_CM && distance >= 2.0;
    // Confirm each occupancy change twice before letting it move the gate.
    if (occupied[i] == lastReading[i]) {
      if (confirmedOccupied[i] && !occupied[i]) departureDetected = true;
      confirmedOccupied[i] = occupied[i];
    }
    lastReading[i] = occupied[i];
    allOccupied = allOccupied && occupied[i];
    Serial.printf("Spot %d: %.1f cm | %s\n", i + 1, distance, occupied[i] ? "occupied" : "free");
  }

  if (allOccupied != parkingFull) {
    parkingFull = allOccupied;
    showParkingMessage();
  }

  if (departureDetected) {
    Serial.println("Departure detected; holding the gate open for 20 seconds");
    openMainGate(0, EXIT_HOLD_MS);
  }

  if (WiFi.softAPgetStationNum() == 0) return;

  // Retry undelivered statuses on later scans without blocking on all five spots.
  static String lastSentStatus[NUM_SPOTS];
  static int nextSpot = 0;
  for (int count = 0; count < NUM_SPOTS && !gateHoldElapsed(); count++) {
    int i = nextSpot;
    nextSpot = (nextSpot + 1) % NUM_SPOTS;
    String status = occupied[i] ? "occupied" : "free";
    if (status == lastSentStatus[i]) continue;
    if (!sendSpotStatus(i, status)) {
      lastSentStatus[i] = "";
      break;
    }
    lastSentStatus[i] = status;
  }
}

void loop() {
  scanParkingSpots();
  if (gateHoldElapsed()) {
    Serial.println("CLOSING MAIN GATE SLOWLY...");
    moveServoSmooth(GATE_OPEN_ANGLE, GATE_CLOSED_ANGLE, 22);
    Serial.println("MAIN GATE CLOSED");
    gateHoldMs = 0;
    gateSpotNumber = 0;
    showParkingMessage();
  }
  server.handleClient();
  delay(1);
}
