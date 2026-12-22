#ifndef wifirejoin_h
#define wifirejoin_h
#include <stdint.h>

// What ESPNetwork::loop() does with its background AP scan (#60).
namespace WifiRejoin {
// WiFi.scanComplete(): a count, or one of these.
constexpr int16_t SCAN_RUNNING = -1;
constexpr int16_t SCAN_FAILED = -2;

// A scan that failed or timed out has ended too.  Nothing reports it again, so
// waiting for a count would stop every later scan, and the board would never
// find its access point.
constexpr bool scanEnded(int16_t result) { return result != SCAN_RUNNING; }

enum class Action : uint8_t { none, join, roam };

// The scan found our network.  connected: we have a working link, with an
// address.  sameAp: the driver is associated with the AP the scan picked.
// Being associated isn't enough to stay: without an address the link is
// useless, and only a new join asks for one from scratch.
constexpr Action onApFound(bool connected, bool sameAp) {
  return !connected ? Action::join : sameAp ? Action::none : Action::roam;
}
}
#endif
