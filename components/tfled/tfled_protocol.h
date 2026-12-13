#pragma once

// Wire protocol of the TF-M3U / TF-M6UR controller (model word 0x9006).
//
// These are the frames the Python tool of this repo sends (tfled/protocol.py).  The header has
// no ESPHome dependency on purpose, so it can be compiled and unit-tested natively:
//
//   request frame:  [len16][bl][cmd][a1][a2][addr16][payload][bl-counter][counter][sum16]
//                   the bytes are XOR-scrambled, byte 2 (the bl) stays as it is
//   reply frame:    [len16][0x0a|0xfa][0][status][payload][counter][sum16]  (not scrambled)

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace esphome {
namespace tfled {

// The sum of all bytes, 16 bit.
inline uint16_t tfled_sum16(const uint8_t *data, size_t len) {
  uint32_t s = 0;
  for (size_t i = 0; i < len; i++)
    s += data[i];
  return s & 0xFFFF;
}

// XOR scramble of a frame.  Byte 2 (the bl) is left alone.
inline void tfled_scramble(uint8_t *buf, size_t len, uint8_t bl) {
  for (size_t i = 0; i < len; i++) {
    if (i == 2)
      continue;
    uint8_t key = (i & 1) ? (uint8_t) ((i + 1 + bl) & 255) : (uint8_t) (((i + 5) * bl) & 255);
    buf[i] ^= key;
  }
}

// [len16][bl][cmd][a1][a2][addr16][payload][bl-counter][counter][sum16], scrambled.
inline std::vector<uint8_t> tfled_build_frame(uint8_t cmd, uint8_t a1, uint8_t a2, uint16_t addr,
                                               const std::vector<uint8_t> &payload, uint8_t counter, uint8_t bl) {
  const size_t n = payload.size();
  std::vector<uint8_t> b(n + 12);
  b[0] = (uint8_t) ((n + 12) & 0xFF);
  b[1] = (uint8_t) (((n + 12) >> 8) & 0xFF);
  b[2] = bl;
  b[3] = cmd;
  b[4] = a1;
  b[5] = a2;
  b[6] = (uint8_t) (addr & 0xFF);
  b[7] = (uint8_t) ((addr >> 8) & 0xFF);
  if (n > 0)
    memcpy(&b[8], payload.data(), n);
  b[8 + n] = (uint8_t) ((bl - counter) & 0xFF);
  b[9 + n] = counter;
  const uint16_t s = tfled_sum16(b.data(), 10 + n);
  b[10 + n] = (uint8_t) (s & 0xFF);
  b[11 + n] = (uint8_t) ((s >> 8) & 0xFF);
  tfled_scramble(b.data(), b.size(), bl);
  return b;
}

// The 16 byte handshake frame (cmd 0xC1 has its own layout).
inline std::vector<uint8_t> tfled_build_handshake(uint16_t addr, uint8_t bl, uint8_t dl, uint8_t r1, uint8_t r2,
                                                   uint8_t r3) {
  std::vector<uint8_t> b(16, 0);
  b[0] = 0x10;
  b[2] = bl;
  b[3] = 0xC1;
  b[4] = dl;
  b[5] = (uint8_t) ((0xAA - dl) & 0xFF);
  b[6] = (uint8_t) (addr & 0xFF);
  b[7] = (uint8_t) ((addr >> 8) & 0xFF);
  b[8] = (uint8_t) ((r1 - 1) & 0xFF);
  b[9] = (uint8_t) ((0xA5 - r1 - 1) & 0xFF);
  b[10] = (uint8_t) ((r2 - 1) & 0xFF);
  b[11] = (uint8_t) ((r2 + 0x59) & 0xFF);
  b[12] = (uint8_t) ((bl - r3) & 0xFF);
  b[13] = r3;
  const uint16_t s = tfled_sum16(b.data(), 14);
  b[14] = (uint8_t) (s & 0xFF);
  b[15] = (uint8_t) ((s >> 8) & 0xFF);
  tfled_scramble(b.data(), b.size(), bl);
  return b;
}

// The result of tfled_parse_reply().
enum TfledReply {
  TFLED_REPLY_NEED_MORE = 0,  // the frame is not complete yet
  TFLED_REPLY_OK = 1,         // a valid reply was found
};

// Look for a reply in the received bytes.  `scan_from` is the index the search continues at, so
// a broken frame in the stream does not keep the following frames from being found.  A header
// that looks right but is not complete yet does not hide a complete frame behind it: the search
// goes on and only stops at the incomplete frame when nothing else is there.
inline int tfled_parse_reply(const std::vector<uint8_t> &buf, size_t *scan_from, std::vector<uint8_t> *payload,
                              uint8_t *status) {
  size_t i = *scan_from;
  size_t incomplete = 0;
  bool have_incomplete = false;
  while (i + 12 <= buf.size()) {
    const uint16_t total = (uint16_t) (buf[i] | (buf[i + 1] << 8));
    if (total < 12 || total > 1024) {
      i++;
      continue;
    }
    if (buf[i + 2] != 0x0A && buf[i + 2] != 0xFA) {
      i++;
      continue;
    }
    if (buf[i + 3] != 0) {
      i++;
      continue;
    }
    if (i + total > buf.size()) {
      // the frame is not complete yet: remember it and keep looking for a complete one
      if (!have_incomplete) {
        incomplete = i;
        have_incomplete = true;
      }
      i++;
      continue;
    }
    const uint16_t calc = tfled_sum16(&buf[i], total - 2);
    const uint16_t stored = (uint16_t) (buf[i + total - 2] | (buf[i + total - 1] << 8));
    if (calc != stored) {
      i++;
      continue;
    }
    if (status != nullptr)
      *status = buf[i + 4];
    if (payload != nullptr) {
      payload->clear();
      if (total > 12)
        payload->assign(buf.begin() + i + 8, buf.begin() + i + total - 4);
    }
    *scan_from = i + total;
    return TFLED_REPLY_OK;
  }
  *scan_from = have_incomplete ? incomplete : i;
  return TFLED_REPLY_NEED_MORE;
}

}  // namespace tfled
}  // namespace esphome
