#pragma once

// Program-image builder for the TF-M3U / TF-M6UR controller (model word 0x9006).
//
// Ported from tfled/image.py (Python) and tfled/program.py, both verified on real hardware:
// a program image is
//
//     [128-byte obfuscated file header][u32 program offset][0x1BC program header][text item]
//
// Every frame holds three bit planes (R, G, B) stored plane-major, rows padded to 32 px,
// pixel x = bit (x % 32) of a little-endian u32.  The threshold for "lit" is 0x32.
//
// The pixels of a message are kept as one bit per pixel: the colour of a message is the same
// for every pixel, so the colour lives next to the bitmap and the frames are packed straight
// from it.  That keeps the memory a message needs small (128 characters at scale 4 need 16 kB
// instead of 400 kB) and the output is byte for byte the same as the Python renderer.
//
// This file has no ESPHome dependency on purpose: it can be compiled and unit-tested natively.

#include <cstdint>
#include <string>
#include <vector>

namespace esphome {
namespace tfled {

// Effect ids of the item header (see tfled/image.py::EFFECTS).
enum TFLedEffect : uint8_t {
  TFLED_EFFECT_STAY = 2,
  TFLED_EFFECT_SCROLL_LEFT = 3,
  TFLED_EFFECT_LEFT = 4,
  TFLED_EFFECT_SCROLL_RIGHT = 5,
  TFLED_EFFECT_RIGHT = 6,
  TFLED_EFFECT_UP = 7,
  TFLED_EFFECT_DOWN = 8,
};

enum TFLedAlign : uint8_t {
  TFLED_ALIGN_LEFT = 0,
  TFLED_ALIGN_CENTER = 1,
  TFLED_ALIGN_RIGHT = 2,
};

// The longest message the component accepts.  The panel shows about 16 characters at scale 1,
// a longer message only costs memory and time.
constexpr size_t TFLED_MAX_TEXT = 128;

// A rendered bitmap: one bit per pixel, the colour is the same for all of them.
struct TFLedInk {
  uint16_t width = 0;
  uint16_t height = 0;
  uint8_t red = 0;
  uint8_t green = 0;
  uint8_t blue = 0;
  std::vector<uint8_t> bits;  // width * height bits, row major, bit 0 of a byte is the leftmost

  bool lit(uint16_t x, uint16_t y) const {
    const size_t idx = (size_t) y * this->width + x;
    return (this->bits[idx >> 3] >> (idx & 7)) & 1;
  }
  void set(uint16_t x, uint16_t y) {
    const size_t idx = (size_t) y * this->width + x;
    this->bits[idx >> 3] |= (uint8_t) (1u << (idx & 7));
  }
};

// Bytes one frame of a w x h panel occupies on the wire.
uint16_t tfled_frame_bytes(uint16_t w, uint16_t h);

// Render text with the built-in 8x8 font, scaled by `scale` (1 = 8 px tall).  The text is
// cut to TFLED_MAX_TEXT characters, everything that is not printable ASCII becomes one '?'.
TFLedInk tfled_render_text(const std::string &text, uint8_t scale, uint8_t r, uint8_t g, uint8_t b);

// Largest scale at which the text still fits into panel_w x panel_h.  The size of the text is
// worked out from the font, the text is not rendered for every scale.
uint8_t tfled_auto_scale(const std::string &text, uint16_t panel_w, uint16_t panel_h);

// The 128-byte file header.  The random bytes are a device-specific obfuscation, they do not
// carry meaning; `seed` makes the output reproducible for tests.
std::vector<uint8_t> tfled_build_file_header(uint8_t nprograms, uint32_t seed);

// Complete upload image for one text program on a w x h panel.
std::vector<uint8_t> tfled_build_text_image(const TFLedInk &ink, uint16_t w, uint16_t h, uint8_t effect,
                                            uint8_t align, uint8_t speed, uint16_t stay = 100,
                                            uint16_t duration = 60, uint32_t seed = 0x5eed1234);

}  // namespace tfled
}  // namespace esphome
