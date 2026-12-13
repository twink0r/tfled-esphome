// Native test harness for the pure C++ protocol helpers of the tfled component.
//
// The helpers (esphome/components/tfled/tfled_protocol.h) have no ESPHome dependency, so they
// can be compiled natively and compared with the Python reference (tfled/protocol.py).
//
// Usage:
//   tfled_protocol_test frame <cmd> <a1> <a2> <addr> <counter> <bl> <payload-hex>
//   tfled_protocol_test reply <hex>
//
// The frame is printed as a hex string, the reply as "ok <status> <payload-hex>" or "invalid".

#include "tfled_protocol.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace esphome::tfled;

static std::vector<uint8_t> from_hex(const std::string &text) {
  std::vector<uint8_t> out;
  int hi = -1;
  for (char c : text) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
      continue;
    int v;
    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      v = c - 'A' + 10;
    else
      continue;
    if (hi < 0) {
      hi = v;
    } else {
      out.push_back((uint8_t) ((hi << 4) | v));
      hi = -1;
    }
  }
  return out;
}

static std::string to_hex(const std::vector<uint8_t> &data) {
  std::string out;
  char buf[4];
  for (uint8_t byte : data) {
    snprintf(buf, sizeof(buf), "%02x", byte);
    out += buf;
  }
  return out;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: %s frame <cmd> <a1> <a2> <addr> <counter> <bl> <hex> | reply <hex>\n", argv[0]);
    return 2;
  }
  const std::string what = argv[1];
  if (what == "frame" && argc == 9) {
    const uint8_t cmd = (uint8_t) atoi(argv[2]);
    const uint8_t a1 = (uint8_t) atoi(argv[3]);
    const uint8_t a2 = (uint8_t) atoi(argv[4]);
    const uint16_t addr = (uint16_t) atoi(argv[5]);
    const uint8_t counter = (uint8_t) atoi(argv[6]);
    const uint8_t bl = (uint8_t) atoi(argv[7]);
    const auto payload = from_hex(argv[8]);
    printf("%s\n", to_hex(tfled_build_frame(cmd, a1, a2, addr, payload, counter, bl)).c_str());
    return 0;
  }
  if (what == "reply" && argc == 3) {
    const auto buf = from_hex(argv[2]);
    size_t scan = 0;
    uint8_t status = 0;
    std::vector<uint8_t> payload;
    if (tfled_parse_reply(buf, &scan, &payload, &status) != TFLED_REPLY_OK) {
      printf("invalid\n");
      return 0;
    }
    printf("ok %u %s\n", (unsigned) status, to_hex(payload).c_str());
    return 0;
  }
  fprintf(stderr, "usage: %s frame <cmd> <a1> <a2> <addr> <counter> <bl> <hex> | reply <hex>\n", argv[0]);
  return 2;
}
