#include "tfled_image.h"
#include "tfled_font.h"

namespace esphome {
namespace tfled {

namespace {

constexpr uint8_t PLANES = 3;
constexpr uint16_t PROGRAM_HDR = 0x1BC;
constexpr uint16_t FILE_HDR = 0x80;
constexpr uint8_t LIT = 0x32;
constexpr uint16_t PROG_OFF = 0x84;

// The same generator the Python side uses for the file header, so that both produce the same
// bytes for the same seed (the tests compare the two implementations byte by byte).
class Rng {
 public:
  explicit Rng(uint32_t seed) : state_(seed == 0 ? 1 : seed) {}
  uint32_t next() {
    state_ = state_ * 1664525u + 1013904223u;
    return state_;
  }
  uint32_t below(uint32_t n) { return next() % n; }

 private:
  uint32_t state_;
};

uint16_t round32(uint16_t w) { return (w + 31) / 32 * 32; }

int floor_div(int a, int b) {
  int q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0)))
    q--;
  return q;
}

void put_u16(std::vector<uint8_t> &v, size_t off, uint16_t x) {
  v[off] = (uint8_t)(x & 0xFF);
  v[off + 1] = (uint8_t)(x >> 8);
}

void put_u32(std::vector<uint8_t> &v, size_t off, uint32_t x) {
  v[off] = (uint8_t)(x & 0xFF);
  v[off + 1] = (uint8_t)((x >> 8) & 0xFF);
  v[off + 2] = (uint8_t)((x >> 16) & 0xFF);
  v[off + 3] = (uint8_t)((x >> 24) & 0xFF);
}

// One frame: u16 delay, u8 0, u8 0, then the three bit planes (plane-major).
std::vector<uint8_t> pack_frame(const std::vector<std::vector<uint8_t>> &rows, uint16_t w) {
  const uint16_t w32 = round32(w);
  std::vector<uint8_t> out;
  out.reserve((size_t)(w32 / 8) * rows.size() * PLANES);
  // The planes are stored plane-major: all R rows, then all G rows, then all B rows.
  for (uint8_t c = 0; c < PLANES; c++) {
    for (const auto &row : rows) {
      for (uint16_t x0 = 0; x0 < w32; x0 += 32) {
        uint32_t v = 0;
        for (uint8_t i = 0; i < 32; i++) {
          uint16_t x = x0 + i;
          if (x < w && row[x * 3 + c] > LIT)
            v |= (1u << i);
        }
        out.push_back((uint8_t)(v & 0xFF));
        out.push_back((uint8_t)((v >> 8) & 0xFF));
        out.push_back((uint8_t)((v >> 16) & 0xFF));
        out.push_back((uint8_t)((v >> 24) & 0xFF));
      }
    }
  }
  return out;
}

// Cut the ink into w x h frames.  Scrolling effects slice the strip into w-wide pages.
std::vector<std::vector<std::vector<uint8_t>>> build_pages(const TFLedInk &ink, uint16_t w, uint16_t h,
                                                            bool scrolling, uint8_t align) {
  const int ih = ink.height;
  const int tw = ink.width;
  const int off_y = floor_div((int)h - ih, 2);
  int n = 1;
  int off_x = 0;
  if (scrolling) {
    n = tw > 0 ? (tw + (int)w - 1) / (int)w : 1;
    if (n < 1)
      n = 1;
    off_x = 0;
  } else {
    switch (align) {
      case TFLED_ALIGN_LEFT:
        off_x = 0;
        break;
      case TFLED_ALIGN_RIGHT:
        off_x = (int)w - tw;
        break;
      default:
        off_x = floor_div((int)w - tw, 2);
        break;
    }
  }

  std::vector<std::vector<std::vector<uint8_t>>> frames;
  for (int k = 0; k < n; k++) {
    std::vector<std::vector<uint8_t>> frame(h, std::vector<uint8_t>((size_t)w * 3, 0));
    for (int y = 0; y < ih; y++) {
      int yy = y + off_y;
      if (yy < 0 || yy >= (int)h)
        continue;
      for (int x = 0; x < (int)w; x++) {
        int sx = x + k * (int)w - off_x;
        if (sx < 0 || sx >= tw)
          continue;
        const uint8_t *src = ink.pixel((uint16_t)sx, (uint16_t)y);
        uint8_t *dst = &frame[yy][(size_t)x * 3];
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
      }
    }
    frames.push_back(std::move(frame));
  }
  return frames;
}

// The 0x14-byte item header plus its frames.
std::vector<uint8_t> build_item(const std::vector<std::vector<std::vector<uint8_t>>> &frames, uint16_t w,
                                uint16_t h, uint8_t effect, uint16_t stay, uint8_t speed) {
  const uint16_t n = (uint16_t) frames.size();
  uint16_t delay;
  if (effect == TFLED_EFFECT_SCROLL_LEFT || effect == TFLED_EFFECT_SCROLL_RIGHT)
    delay = 0;
  else if (effect == TFLED_EFFECT_STAY)
    delay = 0xFFFF;
  else
    delay = stay;
  const uint8_t eff_byte = effect > 5 ? (uint8_t)(effect - 1) : effect;

  std::vector<uint8_t> item(0x14, 0);
  put_u32(item, 0, 0);                     // offset of the next item in the area (0 = last)
  put_u16(item, 4, delay);
  item[6] = (uint8_t)(n > 255 ? 255 : n);  // frame count
  item[7] = 1;                             // item type: text
  item[8] = 0;
  item[9] = eff_byte;
  item[10] = speed;
  item[11] = 0;
  put_u16(item, 12, 0);
  put_u16(item, 14, w);
  // 4 padding bytes at 16..19 stay zero

  std::vector<uint8_t> body;
  for (size_t i = 0; i < frames.size(); i++) {
    // scroll-right plays the pages in reverse order
    size_t idx = (effect == TFLED_EFFECT_SCROLL_RIGHT) ? frames.size() - 1 - i : i;
    body.push_back(0);
    body.push_back(0);
    put_u16(body, body.size() - 2, delay);
    body.push_back(0);
    body.push_back(0);
    auto frame = pack_frame(frames[idx], w);
    body.insert(body.end(), frame.begin(), frame.end());
  }
  item.insert(item.end(), body.begin(), body.end());
  return item;
}

}  // namespace

uint16_t tfled_frame_bytes(uint16_t w, uint16_t h) { return (uint16_t)(round32(w) / 8 * h * PLANES); }

TFLedInk tfled_render_text(const std::string &text, uint8_t scale, uint8_t r, uint8_t g, uint8_t b) {
  TFLedInk ink;
  if (scale == 0)
    scale = 1;
  const uint16_t cell = (uint16_t)(8 * scale);

  // Render into a raw buffer, then crop to the ink bounding box (like tfled/image.py).
  uint16_t w = (uint16_t)(text.size() * cell);
  uint16_t h = cell;
  std::vector<uint8_t> px((size_t)w * h * 3, 0);

  for (size_t i = 0; i < text.size(); i++) {
    char c = text[i];
    if (c < 0x20 || c > 0x7E)
      c = '?';
    const uint8_t *glyph = TFLED_FONT_8X8[(uint8_t)c - 0x20];
    for (uint8_t gy = 0; gy < 8; gy++) {
      for (uint8_t gx = 0; gx < 8; gx++) {
        if (!((glyph[gy] >> gx) & 1))
          continue;
        for (uint8_t sy = 0; sy < scale; sy++) {
          for (uint8_t sx = 0; sx < scale; sx++) {
            uint16_t x = (uint16_t)(i * cell + gx * scale + sx);
            uint16_t y = (uint16_t)(gy * scale + sy);
            size_t off = ((size_t)y * w + x) * 3;
            px[off] = r;
            px[off + 1] = g;
            px[off + 2] = b;
          }
        }
      }
    }
  }

  // Crop to the bounding box of the lit pixels.
  int min_x = w, max_x = -1, min_y = h, max_y = -1;
  for (uint16_t y = 0; y < h; y++) {
    for (uint16_t x = 0; x < w; x++) {
      const uint8_t *p = &px[((size_t)y * w + x) * 3];
      if (p[0] > LIT || p[1] > LIT || p[2] > LIT) {
        if ((int)x < min_x)
          min_x = x;
        if ((int)x > max_x)
          max_x = x;
        if ((int)y < min_y)
          min_y = y;
        if ((int)y > max_y)
          max_y = y;
      }
    }
  }
  if (max_x < 0) {
    // empty text: a single black pixel, like the Python renderer
    ink.width = 1;
    ink.height = 1;
    ink.px.assign(3, 0);
    return ink;
  }
  ink.width = (uint16_t)(max_x - min_x + 1);
  ink.height = (uint16_t)(max_y - min_y + 1);
  ink.px.resize((size_t)ink.width * ink.height * 3);
  for (uint16_t y = 0; y < ink.height; y++) {
    for (uint16_t x = 0; x < ink.width; x++) {
      const uint8_t *src = &px[((size_t)(y + min_y) * w + (x + min_x)) * 3];
      uint8_t *dst = &ink.px[((size_t)y * ink.width + x) * 3];
      dst[0] = src[0];
      dst[1] = src[1];
      dst[2] = src[2];
    }
  }
  return ink;
}

uint8_t tfled_auto_scale(const std::string &text, uint16_t panel_w, uint16_t panel_h) {
  uint8_t max_scale = (uint8_t)(panel_h / 7);
  if (max_scale < 1)
    max_scale = 1;
  for (int scale = max_scale; scale >= 1; scale--) {
    TFLedInk ink = tfled_render_text(text, (uint8_t)scale, 255, 0, 0);
    if (ink.width + 4 <= panel_w && ink.height <= panel_h)
      return (uint8_t)scale;
  }
  return 1;
}

std::vector<uint8_t> tfled_build_file_header(uint8_t nprograms, uint32_t seed) {
  Rng rng(seed);
  std::vector<uint8_t> h(FILE_HDR);
  for (size_t i = 0; i < FILE_HDR; i++)
    h[i] = (uint8_t)(0x80 | rng.below(128));
  for (size_t i = 0x46; i < 0x4C; i++)
    h[i] = 0;
  uint32_t r1 = rng.below(256);
  uint32_t r2 = rng.below(256);
  put_u16(h, 0x78, nprograms);
  h[0x7A] = 0x50;
  h[0x7B] = (uint8_t)(55 + rng.below(50));
  h[0x7C] = (uint8_t)r1;
  h[0x7D] = (uint8_t)(0x55 - r1 - nprograms);
  h[0x7E] = (uint8_t)r2;
  h[0x7F] = (uint8_t)(nprograms - r2);
  return h;
}

std::vector<uint8_t> tfled_build_text_image(const TFLedInk &ink, uint16_t w, uint16_t h, uint8_t effect,
                                            uint8_t align, uint8_t speed, uint16_t stay, uint16_t duration,
                                            uint32_t seed) {
  const bool scrolling = effect == TFLED_EFFECT_SCROLL_LEFT || effect == TFLED_EFFECT_SCROLL_RIGHT;
  auto pages = build_pages(ink, w, h, scrolling, align);
  auto item = build_item(pages, w, h, effect, stay, speed);

  std::vector<uint8_t> prog(PROGRAM_HDR, 0);
  uint16_t dur = duration < 3 ? 3 : duration;
  put_u16(prog, 0, dur);
  prog[2] = 0;
  prog[3] = 0xFF;
  put_u32(prog, 4, 0);
  put_u32(prog, 8, 0xFFFFFFFF);
  put_u32(prog, 12, 0);
  put_u32(prog, 16, 0xFFFFFFFF);
  put_u32(prog, 0x198, 0x00015A01);
  put_u32(prog, 0xD8, (uint32_t)(PROG_OFF + PROGRAM_HDR));
  put_u16(prog, 0xDC, 0);
  put_u16(prog, 0xDE, 0);
  put_u16(prog, 0xE0, w);
  put_u16(prog, 0xE2, h);

  std::vector<uint8_t> out = tfled_build_file_header(1, seed);
  out.resize(out.size() + 4);
  put_u32(out, out.size() - 4, PROG_OFF);
  out.insert(out.end(), prog.begin(), prog.end());
  out.insert(out.end(), item.begin(), item.end());
  return out;
}

}  // namespace tfled
}  // namespace esphome
