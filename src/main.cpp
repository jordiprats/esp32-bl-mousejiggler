// Local override – must precede all other includes so config.h sees the overrides
#ifdef __has_include
#if __has_include("config.local.h")
#include "config.local.h"
#endif
#endif

#include <Arduino.h>
#include <BleMouse.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLESecurity.h>
#include <BLEAdvertising.h>
#include <esp_system.h>
#include <battery.h>
#include <timing.h>

#include <WiFi.h>

#include <config.h>

#ifndef BLE_DEVICE_NAME
#define BLE_DEVICE_NAME  "ESP32 Mouse"
#endif
#ifndef BLE_MANUFACTURER
#define BLE_MANUFACTURER "Espressif"
#endif

// Backoff state (persists across loop iterations, reset on connect)
unsigned long reconnectDelay = INIT_RECONNECT_DELAY_MS;



// Globals
BleMouse         bleMouse(BLE_DEVICE_NAME, BLE_MANUFACTURER, 100);
BatterySimulator battery;
TimingGenerator  timing;

unsigned long lastConnectedTime = 0;

// Helper: add +/-pct% random jitter to a signed value, clamp to >= 0
static int64_t jitterSigned(int64_t value, int pct) {
  int64_t jitter = value * pct / 100;
  if (jitter > 0) {
    value += ((int64_t)(esp_random() % (2 * (uint32_t)jitter + 1)) - jitter);
  }
  return value < 0 ? 0 : value;
}

void setup() {
  Serial.begin(115200);
  Serial.println("Starting up...");

  // Enable BLE logging at info/warning/error level
  esp_log_level_set("*", ESP_LOG_INFO);

  // Lower CPU frequency
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  Serial.printf("CPU freq set to %u MHz\n", CPU_FREQ_MHZ);

  // Battery – start with a fresh random level on each power-up
  battery.init(0, false);
  bleMouse.batteryLevel = battery.level();
  Serial.printf("Battery level: %u%%\n", battery.level());

  // Start BLE advertising
  Serial.println("Starting BLE mouse...");
  bleMouse.begin();

  // Register security callbacks so the device can respond to pairing requests
  BLEDevice::setSecurityCallbacks(new BLESecurityCallbacks());
  Serial.println("Security callbacks registered");

#if FAKE_SSID_ENABLED
  // Beacon a single fake SSID – pure AP, no web UI
  delay(100);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(FAKE_SSID);
  Serial.printf("Fake AP '%s' started\n", FAKE_SSID);
#endif
  Serial.println("Setup complete - waiting for connection");
}

void loop() {
  unsigned long now = millis();

  if (bleMouse.isConnected()) {
    if (lastConnectedTime == 0 || now - lastConnectedTime > 10000) {
      Serial.println("CONNECTED!");
    }
    lastConnectedTime = now;
    reconnectDelay = INIT_RECONNECT_DELAY_MS;

    // Update battery (drain + fluctuations) – temp influences drain rate
    battery.update(now, temperatureRead());
    bleMouse.setBatteryLevel(battery.level());

    // Move
    Move m = timing.nextMove();
    bleMouse.move(m.dx, m.dy);
    delay(timing.moveDelay());

    // Idle pause (random, after any move) — send keepalive no-ops + battery every 2s
    if (timing.maybeIdlePause()) {
      unsigned long pauseEnd = now + timing.idlePauseDuration();
      while (millis() < pauseEnd) {
        bleMouse.move(0, 0);   // no-op resets HID idle timer
        bleMouse.setBatteryLevel(battery.level());  // battery notification keeps link alive
        delay(2000);
      }
      lastConnectedTime = millis();
    }

  } else {
    // Disconnected – keep battery draining even when not connected
    battery.update(now, temperatureRead());
    bleMouse.setBatteryLevel(battery.level());

    if (lastConnectedTime == 0) {
      lastConnectedTime = now;
    }

    Serial.printf("Disconnected - waiting %lu ms, reconnectDelay=%lu\n",
                  (unsigned long)jitterSigned((int64_t)reconnectDelay, 10), reconnectDelay);

    // Wait with jittered exponential backoff
    unsigned long actualDelay = (unsigned long)jitterSigned((int64_t)reconnectDelay, 10);
    delay(actualDelay);

    // Restart advertising using the server's advertising object (which has the HID service configured)
    Serial.println("Restarting advertising...");
    BLEServer *pServer = BLEDevice::getServer();
    if (pServer != nullptr) {
      BLEAdvertising *pAdvertising = pServer->getAdvertising();
      if (pAdvertising != nullptr) {
        pAdvertising->start();
        Serial.println("Advertising started");
      } else {
        Serial.println("ERROR: pAdvertising is null");
      }
    } else {
      Serial.println("ERROR: pServer is null");
    }

    // Increase backoff by 3%, cap at 3 minutes
    reconnectDelay = (reconnectDelay * 103UL) / 100UL;
    if (reconnectDelay > MAX_RECONNECT_DELAY_MS) reconnectDelay = MAX_RECONNECT_DELAY_MS;
  }
}
