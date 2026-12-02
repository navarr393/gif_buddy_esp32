// Wi-Fi provisioning over Bluetooth LE.
//
// Wi-Fi credentials live in flash (NVS), not in the source. The board always
// advertises a "GIF Buddy XXXX" BLE service, which the phone app uses to:
//   - read the status (Wi-Fi state, network name, IP address)
//   - ask the board to scan for Wi-Fi networks and read the list
//   - send a network name + password to join
// Every characteristic needs an authenticated, encrypted link: the first time
// a phone connects, the board shows a 6-digit code on screen that is typed on
// the phone (BLE passkey pairing). After that the phone stays bonded.
//
// New credentials are only saved once the board has actually joined that
// network, so a typo never loses the working setup.
#pragma once
#include <Arduino.h>

enum ProvState : uint8_t {
  PROV_UNCONFIGURED,   // no saved network
  PROV_CONNECTING,     // joining a network (saved or just sent)
  PROV_CONNECTED,      // on Wi-Fi, has an IP
  PROV_FAILED,         // couldn't join (see error)
};

struct ProvStatus {
  ProvState state;
  char      ssid[33];
  char      ip[16];
  char      error[40];
  bool      fromPhone;      // this connect attempt came from the app (vs. saved)
  uint32_t  passkey;        // non-zero while a pairing code should be shown
  bool      phoneLinked;    // a phone is connected over BLE right now
  uint32_t  changedMs;      // millis() of the last state change
};

void              provBegin(const char *hostname);
void              provLoop();          // call often from loop()
const ProvStatus &provStatus();
const char       *provDeviceName();    // "GIF Buddy 3F2A"
