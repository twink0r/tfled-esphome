#include "tfled_image.h"
#include "tfled_font.h"

#include <cstring>

namespace esphome {
namespace tfled {

namespace {

constexpr uint8_t PLANES = 3;
constexpr uint16_t PROGRAM_HDR = 0x1BC;
constexpr uint16_t FILE_HDR = 0x80;
constexpr uint8_t LIT = 0x32;
constexpr uint16_t PROG_OFF = 0x84;
constexpr uint8_t GLYPH = 8;        // the built-in font is 8x8
constexpr uint8_t MAX_PAGES = 255;  // the frame count of an item is one byte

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

// Decode the text into glyph indices: printable ASCII as it is, everything else as one '?'.
// A UTF-8 character is one glyph, not one glyph per byte.
void decode_glyphs(const std::string &text, std::vector<uint8_t> &out) {
  out.clear();
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    const uint8_t b = (uint8_t) text[i];
    if (b < 0x80) {
      out.push_back((b >= 0x20 && b <= 0x7E) ? b : (uint8_t) '?');
      i++;
      continue;
    }
    size_t len = 0;
    if ((b & 0xE0) == 0xC0)
      len = 2;
    else if ((b & 0xF0) == 0xE0)
      len = 3;
    else if ((b & 0xF8) == 0xF0)
      len = 4;
    bool valid = len > 0 && i + len <= text.size();
    for (size_t k = 1; valid && k < len; k++) {
      if (((uint8_t) text[i + k] & 0xC0) != 0x80)
        valid = false;
    }
    out.push_back((uint8_t) '?');
    i += valid ? len : 1;
  }
}

// The lit pixels of one glyph: the leftmost and rightmost column, the topmost and bottommost
// row (in font cells).
struct GlyphBox {
  uint8_t left = GLYPH;
  uint8_t right = 0;
  uint8_t top = GLYPH;
  uint8_t bottom = 0;
  bool empty = true;
};

GlyphBox glyph_box(uint8_t c) {
  GlyphBox box;
  const uint8_t *glyph = TFLED_FONT_8X8[c - 0x20];
  for (uint8_t gy = 0; gy < GLYPH; gy++) {
    for (uint8_t gx = 0; gx < GLYPH; gx++) {
      if (!((glyph[gy] >> gx) & 1))
        continue;
      if (gx < box.left)
        box.left = gx;
      if (gx > box.right)
        box.right = gx;
      if (gy < box.top)
        box.top = gy;
      if (gy > box.bottom)
        box.bottom = gy;
      box.empty = false;
    }
  }
  return box;
}

// The size of the ink of the text, the same crop the renderer does.  The width of a character
// is fixed, so this is arithmetic and no rendering is needed.
void measure_glyphs(const std::vector<uint8_t> &glyphs, uint8_t scale, uint16_t &width, uint16_t &height) {
  const int cell = GLYPH * scale;
  bool any = false;
  size_t first = 0, last = 0;
  uint8_t top = GLYPH, bottom = 0;
  for (size_t i = 0; i < glyphs.size(); i++) {
    const GlyphBox box = glyph_box(glyphs[i]);
    if (box.empty)
      continue;
    if (!any) {
      first = i;
      any = true;
    }
    last = i;
    if (box.top < top)
      top = box.top;
    if (box.bottom > bottom)
      bottom = box.bottom;
  }
  if (!any) {
    // empty text: a single black pixel, like the Python renderer
    width = 1;
    height = 1;
    return;
  }
  const GlyphBox first_box = glyph_box(glyphs[first]);
  const GlyphBox last_box = glyph_box(glyphs[last]);
  const int x0 = (int) first * cell + (int) first_box.left * scale;
  const int x1 = (int) last * cell + (int) last_box.right * scale + scale - 1;
  width = (uint16_t) (x1 - x0 + 1);
  height = (uint16_t) ((bottom - top + 1) * scale);
}

// The bit planes of one frame, packed straight from the ink.  The planes are stored
// plane-major: all R rows, then all G rows, then all B rows.
void pack_page(const TFLedInk &ink, uint16_t w, uint16_t h, uint32_t page, bool scrolling, uint8_t align,
               std::vector<uint8_t> &out) {
  const int tw = ink.width;
  const int ih = ink.height;
  const int off_y = floor_div((int) h - ih, 2);
  int off_x = 0;
  if (!scrolling) {
    switch (align) {
      case TFLED_ALIGN_LEFT:
        off_x = 0;
        break;
      case TFLED_ALIGN_RIGHT:
        off_x = (int) w - tw;
        break;
      default:
        off_x = floor_div((int) w - tw, 2);
        break;
    }
  }
  const uint16_t w32 = round32(w);
  const uint8_t channel[PLANES] = {ink.red, ink.green, ink.blue};
  for (uint8_t c = 0; c < PLANES; c++) {
    if (channel[c] <= LIT) {
      // this channel is dark: the plane is empty but it still takes its place
      out.insert(out.end(), (size_t) (w32 / 8) * h, 0);
      continue;
    }
    for (uint16_t y = 0; y < h; y++) {
      const int sy = (int) y - off_y;
      const bool row_ok = sy >= 0 && sy < ih;
      for (uint16_t x0 = 0; x0 < w32; x0 += 32) {
        uint32_t v = 0;
        for (uint8_t i = 0; i < 32; i++) {
          const uint16_t x = x0 + i;
          if (x >= w || !row_ok)
            continue;
          const int sx = (int) x + (int) page * (int) w - off_x;
          if (sx < 0 || sx >= tw)
            continue;
          if (!ink.lit((uint16_t) sx, (uint16_t) sy))
            continue;
          v |= (1u << i);
        }
        out.push_back((uint8_t) (v & 0xFF));
        out.push_back((uint8_t) ((v >> 8) & 0xFF));
        out.push_back((uint8_t) ((v >> 16) & 0xFF));
        out.push_back((uint8_t) ((v >> 24) & 0xFF));
      }
    }
  }
}

// The 0x14-byte item header plus its frames.
std::vector<uint8_t> build_item(const TFLedInk &ink, uint16_t w, uint16_t h, uint8_t effect, uint8_t align,
                                uint16_t stay, uint8_t speed) {
  const bool scrolling = effect == TFLED_EFFECT_SCROLL_LEFT || effect == TFLED_EFFECT_SCROLL_RIGHT;
  uint32_t n = 1;
  if (scrolling && ink.width > 0)
    n = ((uint32_t) ink.width + (uint32_t) w - 1) / (uint32_t) w;
  if (n < 1)
    n = 1;
  if (n > MAX_PAGES)
    n = MAX_PAGES;

  uint16_t delay;
  if (effect == TFLED_EFFECT_SCROLL_LEFT || effect == TFLED_EFFECT_SCROLL_RIGHT)
    delay = 0;
  else if (effect == TFLED_EFFECT_STAY)
    delay = 0xFFFF;
  else
    delay = stay;
  const uint8_t eff_byte = effect > 5 ? (uint8_t) (effect - 1) : effect;

  std::vector<uint8_t> item(0x14, 0);
  put_u32(item, 0, 0);                     // offset of the next item in the area (0 = last)
  put_u16(item, 4, delay);
  item[6] = (uint8_t) (n > 255 ? 255 : n);  // frame count
  item[7] = 1;                             // item type: text
  item[8] = 0;
  item[9] = eff_byte;
  item[10] = speed;
  item[11] = 0;
  put_u16(item, 12, 0);
  put_u16(item, 14, w);
  // 4 padding bytes at 16..19 stay zero

  std::vector<uint8_t> body;
  for (uint32_t i = 0; i < n; i++) {
    // scroll-right plays the pages in reverse order
    const uint32_t idx = (effect == TFLED_EFFECT_SCROLL_RIGHT) ? n - 1 - i : i;
    const size_t at = body.size();
    body.resize(at + 4, 0);
    put_u16(body, at, delay);
    pack_page(ink, w, h, idx, scrolling, align, body);
  }
  item.insert(item.end(), body.begin(), body.end());
  return item;
}

}  // namespace

uint16_t tfled_frame_bytes(uint16_t w, uint16_t h) { return (uint16_t)(round32(w) / 8 * h * PLANES); }

TFLedInk tfled_render_text(const std::string &text, uint8_t scale, uint8_t r, uint8_t g, uint8_t b) {
  TFLedInk ink;
  ink.red = r;
  ink.green = g;
  ink.blue = b;
  if (scale == 0)
    scale = 1;
  std::vector<uint8_t> glyphs;
  decode_glyphs(text, glyphs);
  if (glyphs.size() > TFLED_MAX_TEXT)
    glyphs.resize(TFLED_MAX_TEXT);

  const int cell = GLYPH * scale;
  const size_t cols = glyphs.size() * (size_t) cell;
  const size_t rows = cell;
  if (cols == 0) {
    // empty text: a single black pixel, like the Python renderer
    ink.width = 1;
    ink.height = 1;
    ink.bits.assign(1, 0);
    return ink;
  }

  // Render into a one bit per pixel buffer, then crop to the ink bounding box
  // (like tfled/image.py).
  std::vector<uint8_t> bits((cols * rows + 7) / 8, 0);
  int min_x = -1, max_x = -1, min_y = -1, max_y = -1;
  for (size_t i = 0; i < glyphs.size(); i++) {
    const uint8_t *glyph = TFLED_FONT_8X8[glyphs[i] - 0x20];
    for (uint8_t gy = 0; gy < GLYPH; gy++) {
      for (uint8_t gx = 0; gx < GLYPH; gx++) {
        if (!((glyph[gy] >> gx) & 1))
          continue;
        for (uint8_t sy = 0; sy < scale; sy++) {
          const size_t y = (size_t) (gy * scale + sy);
          for (uint8_t sx = 0; sx < scale; sx++) {
            const size_t x = i * (size_t) cell + gx * (size_t) scale + sx;
            const size_t idx = y * cols + x;
            bits[idx >> 3] |= (uint8_t) (1u << (idx & 7));
            if (min_x < 0 || (int) x < min_x)
              min_x = (int) x;
            if (max_x < 0 || (int) x > max_x)
              max_x = (int) x;
            if (min_y < 0 || (int) y < min_y)
              min_y = (int) y;
            if (max_y < 0 || (int) y > max_y)
              max_y = (int) y;
          }
        }
      }
    }
  }

  if (max_x < 0) {
    // empty text: a single black pixel, like the Python renderer
    ink.width = 1;
    ink.height = 1;
    ink.bits.assign(1, 0);
    return ink;
  }
  ink.width = (uint16_t) (max_x - min_x + 1);
  ink.height = (uint16_t) (max_y - min_y + 1);
  ink.bits.assign(((size_t) ink.width * ink.height + 7) / 8, 0);
  for (uint16_t y = 0; y < ink.height; y++) {
    for (uint16_t x = 0; x < ink.width; x++) {
      const size_t src = (size_t) (y + min_y) * cols + (x + min_x);
      if (!((bits[src >> 3] >> (src & 7)) & 1))
        continue;
      const size_t dst = (size_t) y * ink.width + x;
      ink.bits[dst >> 3] |= (uint8_t) (1u << (dst & 7));
    }
  }
  return ink;
}

uint8_t tfled_auto_scale(const std::string &text, uint16_t panel_w, uint16_t panel_h) {
  // the tallest scale is the one that fills the panel height
  uint8_t max_scale = (uint8_t) (panel_h / GLYPH);
  if (max_scale < 1)
    max_scale = 1;
  std::vector<uint8_t> glyphs;
  decode_glyphs(text, glyphs);
  if (glyphs.size() > TFLED_MAX_TEXT)
    glyphs.resize(TFLED_MAX_TEXT);
  for (uint8_t scale = max_scale; scale >= 1; scale--) {
    uint16_t width = 0, height = 0;
    measure_glyphs(glyphs, scale, width, height);
    if (width + 4 <= panel_w && height <= panel_h)
      return scale;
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
  auto item = build_item(ink, w, h, effect, align, stay, speed);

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
