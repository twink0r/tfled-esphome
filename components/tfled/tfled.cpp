// ESPHome component for the TF-M3U / TF-M6UR LED sign controller.
//
// The command paths follow the ones that were verified on the panel with the Python tool of this
// repo (tfled/protocol.py, tfled/device.py, tfled/config.py).  In particular:
//   - brightness is written by patching the lightercfg bytes of the device block and sending the
//     whole block back with cmd 0x20, mask 2 (the XML config upload is rejected by this model),
//   - the power schedule is the 24-byte sleepcfg block sent with cmd 0x24,
//   - the date is cmd 0x25 (days since 1970-01-01, the device has no time-of-day command),
//   - a program is uploaded with cmd 0x14 / 0x13 / 0x15 in 128-byte chunks, the data frames carry
//     the device word as address.

#include "tfled.h"

#include "esphome/core/hal.h"
#include "esphome/core/application.h"
#include "esphome/core/log.h"

#include <cstdio>
#include <cstdlib>

namespace esphome {
namespace tfled {

static const char *TAG = "tfled";

static uint16_t sum16(const uint8_t *data, size_t len) {
  uint32_t s = 0;
  for (size_t i = 0; i < len; i++)
    s += data[i];
  return s & 0xFFFF;
}

static void scramble_buf(uint8_t *buf, size_t len, uint8_t bl) {
  for (size_t i = 0; i < len; i++) {
    if (i == 2)
      continue;
    uint8_t key = (i & 1) ? (uint8_t)((i + 1 + bl) & 255) : (uint8_t)(((i + 5) * bl) & 255);
    buf[i] ^= key;
  }
}

static std::vector<std::string> split(const std::string &text, char sep) {
  std::vector<std::string> out;
  if (text.empty())
    return out;
  std::string part;
  for (char c : text) {
    if (c == sep) {
      out.push_back(part);
      part.clear();
    } else {
      part.push_back(c);
    }
  }
  out.push_back(part);
  return out;
}

static bool to_uint(const std::string &text, long &value) {
  if (text.empty())
    return false;
  char *end = nullptr;
  value = strtol(text.c_str(), &end, 10);
  return end != nullptr && *end == '\0';
}

std::vector<TFLedWindow> tfled_parse_windows(const std::string &text) {
  std::vector<TFLedWindow> out;
  for (const auto &entry : split(text, ',')) {
    auto parts = split(entry, ':');
    if (parts.size() < 2)
      continue;
    long start = 0, end = 0, value = 0;
    if (!to_uint(parts[0], start) || !to_uint(parts[1], end))
      continue;
    if (parts.size() > 2 && !to_uint(parts[2], value))
      continue;
    if (parts.size() > 2)
      out.push_back({(uint16_t) start, (uint16_t) end, (uint8_t) value});
    else
      out.push_back({(uint16_t) start, (uint16_t) end, 0});
  }
  return out;
}

std::vector<std::pair<uint16_t, uint16_t>> tfled_parse_pairs(const std::string &text) {
  std::vector<std::pair<uint16_t, uint16_t>> out;
  for (const auto &entry : split(text, ',')) {
    auto parts = split(entry, ':');
    if (parts.size() < 2)
      continue;
    long start = 0, end = 0;
    if (!to_uint(parts[0], start) || !to_uint(parts[1], end))
      continue;
    out.push_back({(uint16_t) start, (uint16_t) end});
  }
  return out;
}

void tfled_parse_color(const std::string &text, uint8_t &red, uint8_t &green, uint8_t &blue) {
  red = 255;
  green = 0;
  blue = 0;
  auto parts = split(text, ',');
  if (parts.size() < 3)
    return;
  long r = 0, g = 0, b = 0;
  if (!to_uint(parts[0], r) || !to_uint(parts[1], g) || !to_uint(parts[2], b))
    return;
  red = (uint8_t) (r < 0 ? 0 : (r > 255 ? 255 : r));
  green = (uint8_t) (g < 0 ? 0 : (g > 255 ? 255 : g));
  blue = (uint8_t) (b < 0 ? 0 : (b > 255 ? 255 : b));
}

int32_t tfled_parse_date(const std::string &text) {
  int y = 0, m = 0, d = 0;
  if (sscanf(text.c_str(), "%d-%d-%d", &y, &m, &d) != 3)
    return -1;
  if (m < 1 || m > 12 || d < 1 || d > 31)
    return -1;
  // days from civil (Howard Hinnant's algorithm)
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned) (y - era * 400);
  const unsigned doy = (153 * (unsigned) (m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned) d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int) doe - 719468;
}

std::string TFLedStatus::to_string() const {
  std::string out = "panel " + std::to_string(this->width) + "x" + std::to_string(this->height) +
                    " word=" + std::to_string(this->word) + " ip=" + this->ip;
  out += " sleep state=" + std::to_string(this->sleep_state) + " mode=" + std::to_string(this->sleep_mode);
  out += " " + std::to_string(this->sleep_start) + ".." + std::to_string(this->sleep_end);
  out += " brightness=" + std::to_string(this->brightness) + " mode=" + std::to_string(this->brightness_mode);
  return out;
}

uint8_t TFLedComponent::next_counter() {
  this->counter_ = (uint8_t)((this->counter_ + 1) & 0xFF);
  if (this->counter_ < 6)
    this->counter_ = 6;
  return this->counter_;
}

std::vector<uint8_t> TFLedComponent::build_frame(uint8_t cmd, uint8_t a1, uint8_t a2, uint16_t addr,
                                                const std::vector<uint8_t> &payload, uint8_t counter,
                                                uint8_t bl) {
  // [len16][bl][cmd][a1][a2][addr16][payload][bl-counter][counter][sum16], then scrambled except byte 2.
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
  const uint16_t s = sum16(b.data(), 10 + n);
  b[10 + n] = (uint8_t) (s & 0xFF);
  b[11 + n] = (uint8_t) ((s >> 8) & 0xFF);
  scramble_buf(b.data(), b.size(), bl);
  return b;
}

bool TFLedComponent::send_and_wait(const std::vector<uint8_t> &packet, std::vector<uint8_t> *reply,
                                   uint32_t timeout_ms) {
  // Drop anything the device left over from an earlier command.
  while (this->available() > 0) {
    uint8_t drop;
    if (!this->read_byte(&drop))
      break;
  }
  this->write_array(packet.data(), packet.size());
  this->flush();

  // Reply: [len16][0x0a|0xfa][0][status][payload..][counter][sum16]
  uint8_t header[2];
  uint32_t deadline = millis() + timeout_ms;
  size_t got = 0;
  while (got < 2 && millis() < deadline) {
    uint8_t c;
    if (this->available() > 0 && this->read_byte(&c))
      header[got++] = c;
    else
      yield();
  }
  if (got < 2) {
    ESP_LOGW(TAG, "timeout reading the reply header");
    return false;
  }
  const uint16_t total = (uint16_t) (header[0] | (header[1] << 8));
  if (total < 12 || total > 1024) {
    ESP_LOGW(TAG, "bad reply length %u", (unsigned) total);
    // Dump what came back so the wire problem can be told apart from a
    // protocol problem: our own frame echoed back looks completely random.
    char hex[80];
    size_t n = 0;
    hex[0] = 0;
    uint8_t c;
    while (n < 24 && this->available() > 0 && this->read_byte(&c)) {
      n += snprintf(hex + n, sizeof(hex) - n, "%02x ", c);
    }
    ESP_LOGW(TAG, "reply bytes: %02x %02x | %s", header[0], header[1], hex);
    return false;
  }

  std::vector<uint8_t> buf(total);
  buf[0] = header[0];
  buf[1] = header[1];
  got = 2;
  while (got < total && millis() < deadline) {
    uint8_t c;
    if (this->available() > 0 && this->read_byte(&c))
      buf[got++] = c;
    else
      yield();
  }
  if (got < total) {
    ESP_LOGW(TAG, "timeout reading the reply body (%u/%u)", (unsigned) got, (unsigned) total);
    return false;
  }
  if (buf[2] != 0x0A && buf[2] != 0xFA) {
    ESP_LOGW(TAG, "bad reply header byte 2 = 0x%02x", (unsigned) buf[2]);
    return false;
  }
  if (buf[3] != 0) {
    ESP_LOGW(TAG, "bad reply header byte 3 = %u", (unsigned) buf[3]);
    return false;
  }
  const uint16_t calc = sum16(buf.data(), total - 2);
  const uint16_t stored = (uint16_t) (buf[total - 2] | (buf[total - 1] << 8));
  if (calc != stored) {
    ESP_LOGW(TAG, "bad reply checksum (calc 0x%04x, stored 0x%04x)", (unsigned) calc, (unsigned) stored);
    return false;
  }
  const uint8_t status = buf[4];
  if (status != 0) {
    ESP_LOGW(TAG, "the device answered with status %u", (unsigned) status);
    return false;
  }
  if (reply != nullptr && total > 12) {
    reply->assign(buf.begin() + 8, buf.begin() + (total - 4));
  }
  return true;
}

bool TFLedComponent::call(uint8_t cmd, const std::vector<uint8_t> &payload, uint8_t a1, uint8_t a2, int addr,
                          std::vector<uint8_t> *reply, uint32_t timeout_ms) {
  const uint16_t target = addr < 0 ? this->device_addr_ : (uint16_t) addr;
  const uint8_t counter = this->next_counter();
  const uint8_t bl = (uint8_t) ((this->rng_() & 7) + 8);
  auto packet = this->build_frame(cmd, a1, a2, target, payload, counter, bl);
  return this->send_and_wait(packet, reply, timeout_ms);
}

bool TFLedComponent::ping() {
  std::vector<uint8_t> reply;
  if (!this->call(0x12, {}, 0, 0, -1, &reply))
    return false;
  if (reply.size() >= 5) {
    this->model_ = (uint16_t) ((reply[0] << 8) | (reply[1] & 0x0F));
    this->firmware_ = std::to_string(reply[2]) + "." + std::to_string(reply[3]) + "." +
                      std::to_string(reply[4]);
  }
  return true;
}

bool TFLedComponent::read_device_block(std::vector<uint8_t> *block) {
  std::vector<uint8_t> reply;
  if (!this->call(0x21, {}, 0, 0, -1, &reply, 1000))
    return false;
  if (reply.size() < 0x70) {
    ESP_LOGW(TAG, "the device block is only %u bytes", (unsigned) reply.size());
    return false;
  }
  if (block != nullptr)
    *block = reply;
  this->device_word_ = (uint16_t) (reply[4] | (reply[5] << 8));
  this->width_ = (uint16_t) (reply[6] | (reply[7] << 8));
  this->height_ = (uint16_t) (reply[8] | (reply[9] << 8));
  return true;
}

bool TFLedComponent::handshake() {
  // cmd 0xC1 has its own 16-byte layout (tfled/protocol.py::handshake).
  const uint8_t dl = (uint8_t) ((this->rng_() % 100) + 50);
  const uint8_t r1 = (uint8_t) (this->rng_() % 256);
  const uint8_t r2 = (uint8_t) (this->rng_() % 256);
  const uint8_t r3 = (uint8_t) (this->rng_() % 256);
  const uint8_t bl = (uint8_t) ((this->rng_() & 15) + 8);
  std::vector<uint8_t> b(16);
  b[0] = 0x10;
  b[2] = bl;
  b[3] = 0xC1;
  b[4] = dl;
  b[5] = (uint8_t) ((0xAA - dl) & 0xFF);
  b[6] = (uint8_t) (this->device_addr_ & 0xFF);
  b[7] = (uint8_t) ((this->device_addr_ >> 8) & 0xFF);
  b[8] = (uint8_t) ((r1 - 1) & 0xFF);
  b[9] = (uint8_t) ((0xA5 - r1 - 1) & 0xFF);
  b[10] = (uint8_t) ((r2 - 1) & 0xFF);
  b[11] = (uint8_t) ((r2 + 0x59) & 0xFF);
  b[12] = (uint8_t) ((bl - r3) & 0xFF);
  b[13] = r3;
  const uint16_t s = sum16(b.data(), 14);
  b[14] = (uint8_t) (s & 0xFF);
  b[15] = (uint8_t) ((s >> 8) & 0xFF);
  scramble_buf(b.data(), b.size(), bl);
  return this->send_and_wait(b, nullptr, 1000);
}

bool TFLedComponent::read_status(TFLedStatus *status) {
  std::vector<uint8_t> blk;
  if (!this->read_device_block(&blk))
    return false;
  const uint8_t *b = blk.data();
  auto u16 = [&](size_t off) { return (uint16_t) (b[off] | (b[off + 1] << 8)); };
  auto ip = [&](size_t off) {
    return std::to_string(b[off]) + "." + std::to_string(b[off + 1]) + "." + std::to_string(b[off + 2]) + "." +
           std::to_string(b[off + 3]);
  };

  status->width = u16(6);
  status->height = u16(8);
  status->word = u16(4);
  status->ip = ip(0x20);
  status->gateway = ip(0x24);
  status->netmask = ip(0x28);

  // sleepcfg: state, mode, start/end minutes, four windows (tfled/device.py::status)
  status->sleep_state = b[0x38];
  status->sleep_mode = b[0x39];
  status->sleep_start = u16(0x3C);
  status->sleep_end = u16(0x3E);
  status->sleep_windows.clear();
  for (size_t off = 0x40; off < 0x50; off += 4)
    status->sleep_windows.push_back({u16(off), u16(off + 2)});

  // lightercfg: level, mode, six windows of (start, end, level)
  status->brightness = b[0x50];
  status->brightness_mode = b[0x51];
  status->brightness_windows.clear();
  for (size_t off = 0x52; off < 0x70; off += 5)
    status->brightness_windows.push_back({u16(off), u16(off + 2), b[off + 4]});

  this->width_ = status->width;
  this->height_ = status->height;
  this->device_word_ = status->word;
  return true;
}

bool TFLedComponent::set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows,
                                    bool clear_windows) {
  if (!this->ping())
    return false;
  std::vector<uint8_t> blk;
  if (!this->read_device_block(&blk))
    return false;
  if (blk.size() != 0x70) {
    ESP_LOGW(TAG, "the device block has %u bytes, expected 112", (unsigned) blk.size());
    return false;
  }
  blk[0x50] = value;
  if (mode >= 0)
    blk[0x51] = (uint8_t) mode;
  for (size_t i = 0; i < windows.size() && i < 6; i++) {
    const TFLedWindow &w = windows[i];
    const size_t off = 0x52 + 5 * i;
    blk[off] = (uint8_t) (w.start & 0xFF);
    blk[off + 1] = (uint8_t) (w.start >> 8);
    blk[off + 2] = (uint8_t) (w.end & 0xFF);
    blk[off + 3] = (uint8_t) (w.end >> 8);
    blk[off + 4] = w.value;
  }
  if (clear_windows) {
    // An unused window is marked with 0x8000 in its start time.
    for (size_t i = 0; i < 6; i++) {
      const size_t off = 0x52 + 5 * i;
      blk[off] = 0x00;
      blk[off + 1] = 0x80;
      blk[off + 2] = 0x00;
      blk[off + 3] = 0x00;
      blk[off + 4] = 0x00;
    }
  }
  // The whole block goes back to the device, the lightercfg bytes are the ones we changed.
  if (!this->call(0x20, blk, 0x02, 0, -1, nullptr, 1000)) {
    ESP_LOGW(TAG, "the brightness write failed");
    return false;
  }
  // The panel needs a moment to apply the new level.
  this->busy_until_ = millis() + 1500;
  this->publish_brightness(value);
  ESP_LOGI(TAG, "brightness set to %u (mode %d)", (unsigned) value, mode);
  return true;
}

bool TFLedComponent::set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                                 const std::vector<std::pair<uint16_t, uint16_t>> &windows) {
  std::vector<uint8_t> payload(24, 0);
  payload[0] = state;
  payload[1] = mode;
  payload[4] = (uint8_t) (start_min & 0xFF);
  payload[5] = (uint8_t) (start_min >> 8);
  payload[6] = (uint8_t) (end_min & 0xFF);
  payload[7] = (uint8_t) (end_min >> 8);
  for (size_t i = 0; i < windows.size() && i < 4; i++) {
    const size_t off = 8 + 4 * i;
    payload[off] = (uint8_t) (windows[i].first & 0xFF);
    payload[off + 1] = (uint8_t) (windows[i].first >> 8);
    payload[off + 2] = (uint8_t) (windows[i].second & 0xFF);
    payload[off + 3] = (uint8_t) (windows[i].second >> 8);
  }
  if (!this->call(0x24, payload, 0, 0, -1, nullptr, 1000)) {
    ESP_LOGW(TAG, "the schedule write failed");
    return false;
  }
  ESP_LOGI(TAG, "schedule written: state=%u mode=%u %u..%u", (unsigned) state, (unsigned) mode,
             (unsigned) start_min, (unsigned) end_min);
  return true;
}

bool TFLedComponent::set_date(uint32_t days_since_epoch) {
  std::vector<uint8_t> payload(8, 0);
  payload[0] = (uint8_t) (days_since_epoch & 0xFF);
  payload[1] = (uint8_t) ((days_since_epoch >> 8) & 0xFF);
  payload[2] = (uint8_t) ((days_since_epoch >> 16) & 0xFF);
  payload[3] = (uint8_t) ((days_since_epoch >> 24) & 0xFF);
  if (!this->call(0x25, payload, 0, 0, -1, nullptr, 1000)) {
    ESP_LOGW(TAG, "the date write failed");
    return false;
  }
  ESP_LOGI(TAG, "date set to %lu days since 1970-01-01", (unsigned long) days_since_epoch);
  return true;
}

bool TFLedComponent::send_image(const std::vector<uint8_t> &image, uint32_t max_frame_bytes, uint32_t chunk) {
  if (image.empty())
    return false;
  if (!this->ping())
    return false;
  if (!this->read_device_block(nullptr))
    return false;
  if (!this->handshake())
    return false;

  std::vector<uint8_t> begin(8, 0);
  // max_frame_bytes == 0 means "ask the panel": the first field of the 0x14 payload
  // is the size of one frame (width * height * 3 bits), not the size of the program.
  const uint32_t max_bytes = max_frame_bytes != 0 ? max_frame_bytes : tfled_frame_bytes(this->width_, this->height_);
  for (int i = 0; i < 4; i++) {
    begin[i] = (uint8_t) ((max_bytes >> (8 * i)) & 0xFF);
    begin[4 + i] = (uint8_t) ((image.size() >> (8 * i)) & 0xFF);
  }
  if (!this->call(0x14, begin, 0, 0, -1, nullptr, 1000)) {
    ESP_LOGW(TAG, "the upload did not start (cmd 0x14 failed)");
    return false;
  }

  bool ok = true;
  for (size_t off = 0; off < image.size() && ok; off += chunk) {
    const size_t n = std::min((size_t) chunk, image.size() - off);
    std::vector<uint8_t> payload(4 + n);
    for (int i = 0; i < 4; i++)
      payload[i] = (uint8_t) ((off >> (8 * i)) & 0xFF);
    memcpy(&payload[4], &image[off], n);
    // The data frames carry the device word as address.
    if (!this->call(0x13, payload, 0, 0, this->device_word_, nullptr, 1000)) {
      ESP_LOGW(TAG, "the data block at offset %u failed", (unsigned) off);
      ok = false;
      break;
    }
    delay(30);
    // A long upload must not trip the task watchdog: the panel needs about 30 ms
    // per 128-byte chunk, so a 10 kB program takes seconds.
    App.feed_wdt();
  }

  std::vector<uint8_t> end(8, 0);
  uint32_t sum = 0;
  for (uint8_t byte : image)
    sum += byte;
  const uint32_t checksum = ~sum;
  for (int i = 0; i < 4; i++) {
    end[i] = (uint8_t) ((checksum >> (8 * i)) & 0xFF);
    end[4 + i] = (uint8_t) ((image.size() >> (8 * i)) & 0xFF);
  }
  if (!this->call(0x15, end, ok ? 5 : 0, 0, -1, nullptr, 1000)) {
    ESP_LOGW(TAG, "the upload did not finish (cmd 0x15 failed)");
    return false;
  }
  ESP_LOGI(TAG, "uploaded %lu bytes in %lu byte chunks", (unsigned long) image.size(), (unsigned long) chunk);
  return ok;
}

bool TFLedComponent::send_text(const std::string &text, uint8_t effect, uint8_t red, uint8_t green, uint8_t blue,
                                uint8_t align, uint8_t speed, uint8_t scale) {
  if (this->width_ == 0 || this->height_ == 0) {
    TFLedStatus status;
    if (!this->read_status(&status)) {
      ESP_LOGW(TAG, "the panel size is unknown, cannot render the text");
      return false;
    }
  }
  uint8_t used_scale = scale;
  if (used_scale == 0)
    used_scale = tfled_auto_scale(text, this->width_, this->height_);
  TFLedInk ink = tfled_render_text(text, used_scale, red, green, blue);
  auto image = tfled_build_text_image(ink, this->width_, this->height_, effect, align, speed, 100, 60,
                                      (uint32_t) millis() ^ (uint32_t) this->counter_);
  return this->send_image(image, tfled_frame_bytes(this->width_, this->height_));
}

void TFLedComponent::enqueue(std::function<void()> job) { this->jobs_.push_back(std::move(job)); }

void TFLedComponent::process_jobs() {
  if (this->jobs_.empty())
    return;
  if (millis() < this->busy_until_)
    return;
  auto job = this->jobs_.front();
  this->jobs_.erase(this->jobs_.begin());
  job();
}

void TFLedComponent::publish_brightness(uint8_t level) {
  if (this->number_ != nullptr)
    this->number_->publish_state((float) level);
  if (this->select_ != nullptr && level < this->select_->size())
    this->select_->publish_state((size_t) level);
}

void TFLedComponent::publish_status(const TFLedStatus &status) {
  this->publish_brightness(status.brightness);
  if (this->status_sensor_ == nullptr)
    return;
  this->status_sensor_->publish_state(status.to_string());
}

void TFLedComponent::setup() {
  ESP_LOGI(TAG, "starting, address %u", (unsigned) this->device_addr_);
  if (this->ping()) {
    this->connected_ = true;
    ESP_LOGI(TAG, "model 0x%04x, firmware %s", (unsigned) this->model_, this->firmware_.c_str());
  }
  TFLedStatus status;
  if (this->read_status(&status)) {
    ESP_LOGI(TAG, "panel %ux%u, word %u, ip %s", (unsigned) status.width, (unsigned) status.height,
             (unsigned) status.word, status.ip.c_str());
    this->publish_status(status);
  }
}

void TFLedComponent::update() {
  this->process_jobs();
  if (millis() < this->busy_until_)
    return;
  if (!this->ping())
    this->connected_ = false;
}

void TFLedComponent::loop() { this->process_jobs(); }

void TFLedComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "TF-M3U / TF-M6UR:");
  ESP_LOGCONFIG(TAG, "  address: %u", (unsigned) this->device_addr_);
  ESP_LOGCONFIG(TAG, "  panel: %ux%u", (unsigned) this->width_, (unsigned) this->height_);
  ESP_LOGCONFIG(TAG, "  model: 0x%04x", (unsigned) this->model_);
  ESP_LOGCONFIG(TAG, "  firmware: %s", this->firmware_.c_str());
}

// ---------- light platform ----------

light::LightTraits TFLedLight::get_traits() {
  auto traits = light::LightTraits();
  traits.set_supported_color_modes({light::ColorMode::BRIGHTNESS});
  return traits;
}

void TFLedLight::write_state(light::LightState *state) {
  auto parent = this->parent_;
  if (parent == nullptr || state == nullptr)
    return;
  // The sign carries the brightness in the device block; 0 turns the panel off.
  const float brightness = state->current_values.get_brightness();
  const bool on = state->current_values.is_on();
  // The panel's brightness scale is 0..15, not 0..255.
  const uint8_t level = on ? (uint8_t) (brightness * 15.0f + 0.5f) : 0;
  if (level == 0) {
    // "off" would blank the sign; the brightness is a panel setting, so leave it alone.
    return;
  }
  if (this->first_write_) {
    // boot-time restore, not a user command
    this->first_write_ = false;
    return;
  }
  if ((int) level == this->last_level_)
    return;
  this->last_level_ = level;
  parent->enqueue([parent, level]() { parent->set_brightness(level, -1, {}); });
}

void TFLedStatusSensor::dump_config() { ESP_LOGCONFIG(TAG, "TF-Led status:"); }

// ---------- the API entities ----------

void TFLedMessageText::control(const std::string &value) {
  auto parent = this->parent_;
  if (parent == nullptr)
    return;
  const uint8_t effect = this->effect_;
  const uint8_t align = this->align_;
  const uint8_t speed = this->speed_;
  const uint8_t red = this->red_;
  const uint8_t green = this->green_;
  const uint8_t blue = this->blue_;
  parent->enqueue([parent, value, effect, red, green, blue, align, speed]() {
    parent->send_text(value, effect, red, green, blue, align, speed, 0);
  });
  this->publish_state(value);
}

void TFLedBrightnessSelect::control(const std::string &value) {
  auto parent = this->parent_;
  if (parent == nullptr)
    return;
  auto index = this->index_of(value);
  if (!index.has_value()) {
    ESP_LOGW(TAG, "'%s' is not a brightness option", value.c_str());
    return;
  }
  // The option list is read as "level by position".
  const uint8_t level = (uint8_t) index.value();
  parent->enqueue([parent, level]() { parent->set_brightness(level, -1, {}); });
}

void TFLedBrightnessNumber::control(float value) {
  auto parent = this->parent_;
  if (parent == nullptr)
    return;
  if (value < 0.0f)
    value = 0.0f;
  if (value > 15.0f)
    value = 15.0f;
  const uint8_t level = (uint8_t) (value + 0.5f);
  parent->enqueue([parent, level]() { parent->set_brightness(level, -1, {}); });
  this->publish_state(value);
}

}  // namespace tfled
}  // namespace esphome
