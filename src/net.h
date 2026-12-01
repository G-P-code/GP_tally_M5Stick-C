// ============================================================================
// net.h — WiFi, WiFiManager setup AP / web config, OTA
// ============================================================================
#pragma once

#include <Arduino.h>

namespace net {

void begin(const String &hostname);
void loop();

bool   up();                   // station has an IP
bool   apUp();                 // setup AP is open
String ssid();
String ip();
String apIp();
uint32_t changes();            // bumps when up() / apUp() change

void openSetupAp();            // M5 long press on Settings; closes after SETUP_AP_MANUAL_TIMEOUT_S
void closeSetupAp();           // M5 long press while open / portal "Exit"
bool eraseWifi();              // forget the saved network

// Firmware update over the network (portal "Update" page or espota). The main
// loop is blocked while the image is received, so the hook is called from
// inside the upload: on start, on each percent, at the end.
struct Ota {
  enum class Phase : uint8_t { Idle, Running, Done, Failed };
  Phase    phase = Phase::Idle;
  uint32_t done  = 0;          // bytes received
  uint32_t total = 0;          // bytes expected (0 = unknown)
  String   error;
};
const Ota &ota();
void onOta(void (*hook)());
void otaClear();               // failure shown: back to Idle

}  // namespace net
