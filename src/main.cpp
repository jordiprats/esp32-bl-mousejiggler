// Local override – must precede all other includes so config.h sees the overrides
#ifdef __has_include
#if __has_include("config.local.h")
#include "config.local.h"
#endif
#endif

#include <Arduino.h>
#include <BleMouse.h>
#include <esp_system.h>
#include <esp_random.h>
#include <battery.h>
#include <timing.h>

#include <WiFi.h>
#include <NimBLEDevice.h>
#include <stdarg.h>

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

// Helper: add +/-pct% random jitter to a value, clamp to >= 0
static unsigned long jitterDelay(unsigned long value, int pct) {
  if (pct <= 0) return value;
  unsigned long range = value * pct / 100;
  if (range > 0) {
    value += (esp_random() % (2 * range + 1)) - range;
  }
  return value;
}

// Safe print helpers – skip output when no USB host is connected
// (CDC TX buffer fills up and blocks writes indefinitely)
// When ENABLE_LOGGING==0 all macros are no-ops (default).
#if ENABLE_LOGGING
  #if (defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT) || (defined(ARDUINO_USB_MODE) && ARDUINO_USB_MODE)
    #define DBG_PRINT(msg)   do { if (Serial.isConnected()) { Serial.println(msg); } } while(0)
    #define DBG_PRINTF(fmt, ...) do { if (Serial.isConnected()) { Serial.printf(fmt, ##__VA_ARGS__); Serial.println(); } } while(0)
  #else
    #define DBG_PRINT(msg)   Serial.println(msg)
    #define DBG_PRINTF(fmt, ...) do { Serial.printf(fmt, ##__VA_ARGS__); Serial.println(); } while(0)
  #endif
#else
  #define DBG_PRINT(msg)   (void)0
  #define DBG_PRINTF(fmt, ...) (void)0
#endif

void setup() {
  Serial.begin(115200);
  DBG_PRINT("Starting up...");

  // Enable BLE logging at info level (NimBLE uses its own ESP-IDF logging)
#if ENABLE_LOGGING
  esp_log_level_set("*", ESP_LOG_INFO);
#else
  esp_log_level_set("*", ESP_LOG_NONE);
#endif

  // Lower CPU frequency
  setCpuFrequencyMhz(CPU_FREQ_MHZ);
  DBG_PRINTF("CPU freq set to %u MHz", CPU_FREQ_MHZ);

  // ── WiFi radio management ──
#if FAKE_SSID_ENABLED
  // Keep radio on but reduce power & enable sleep to minimise BLE interference
  // Start AP first so the radio is initialized, then tune parameters
  delay(100);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(FAKE_SSID);
  WiFi.setSleep(true);                          // radio sleeps between beacon TX
  WiFi.setTxPower(WIFI_POWER_MINUS_1dBm);       // -1 dBm = lowest TX power
  DBG_PRINTF("Fake AP '%s' started (low power mode)", FAKE_SSID);
#else
  // Explicitly turn WiFi radio OFF so it doesn't interfere with BLE at all
  WiFi.mode(WIFI_OFF);
  DBG_PRINT("WiFi radio OFF");
#endif

  // ── NimBLE coexistence tuning ──
  // Lower BLE TX power slightly to reduce radio contention
  NimBLEDevice::setPower(0);                       // 0 dBm (lowest reliable for HID)
  // Use BLE 1M PHY for best reliability
  NimBLEDevice::setDefaultPhy(0x01, 0x01);         // tx=1M, rx=1M

  // Battery – start with a fresh random level on each power-up
  battery.init(0, false);
  bleMouse.setBatteryLevel(battery.level());
  DBG_PRINTF("Battery level: %u%%", battery.level());

  // Start BLE advertising
  DBG_PRINT("Starting BLE mouse...");
  bleMouse.begin();

  // NimBLE handles security internally; no manual callback registration needed
  DBG_PRINT("NimBLE security active");

  DBG_PRINT("Setup complete - waiting for connection");
}

void loop() {
  unsigned long now = millis();

  if (bleMouse.isConnected()) {
    if (lastConnectedTime == 0 || now - lastConnectedTime > 10000) {
      DBG_PRINT("CONNECTED!");
    }
    lastConnectedTime = now;
    reconnectDelay = INIT_RECONNECT_DELAY_MS;   // reset backoff on connect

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

    DBG_PRINTF("Disconnected - waiting %lu ms, reconnectDelay=%lu",
                  jitterDelay(reconnectDelay, 10), reconnectDelay);

    // Wait with jittered exponential backoff
    unsigned long actualDelay = jitterDelay(reconnectDelay, 10);
    delay(actualDelay);

    // Restart advertising so the PC can discover us again
    DBG_PRINT("Restarting advertising...");
    NimBLEDevice::startAdvertising();

    // Increase backoff by 3%, cap at 3 minutes
    reconnectDelay = (reconnectDelay * 103UL) / 100UL;
    if (reconnectDelay > MAX_RECONNECT_DELAY_MS) reconnectDelay = MAX_RECONNECT_DELAY_MS;
  }
}
