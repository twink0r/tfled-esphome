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
//
// Everything runs as a state machine in loop(): one frame per loop, so a program upload (which
// takes seconds) does not block the rest of ESPHome.

#include "tfled.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#ifdef USE_ESP32
#include "esp_heap_caps.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace esphome {
namespace tfled {

static const char *TAG = "tfled";

// The panel needs a moment after a brightness write before it answers again.
static const uint32_t BRIGHTNESS_BUSY_MS = 1500;
// Two uploads are at least this far apart: the panel stores a program in its flash.
static const uint32_t UPLOAD_RATE_LIMIT_MS = 10000;
// A program image is at most this big.  The API limits a string to 64 kB and a byte needs two
// hex digits, so 32 kB of program is the most that can travel through a service call.
static const size_t MAX_PROGRAM_BYTES = 32768;
// How many requests are queued at the same time.
static const size_t MAX_JOBS = 4;
// The model word of the panels this component was tested with.
static const uint16_t SUPPORTED_MODEL = 0x9006;
// The chunk size of the program upload.
static const uint32_t UPLOAD_CHUNK = 128;
// How long a frame waits for its answer.  The reference tool waits 3 s for every answer.
static const uint32_t REPLY_TIMEOUT_MS = 3000;
// The gap between two data frames of an upload.
static const uint32_t UPLOAD_GAP_MS = 30;
// The gap before the frame that ends an upload.  The reference tool waits 30 ms after the last
// data block and 20 ms more before it ends the upload.
static const uint32_t UPLOAD_END_GAP_MS = 50;
// The longest message.
static const size_t MAX_TEXT = TFLED_MAX_TEXT;

// ---------- helpers ----------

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

// The brightness windows of the device block: minutes since midnight and a level.
std::vector<TFLedWindow> tfled_parse_windows(const std::string &text) {
  std::vector<TFLedWindow> out;
  for (const auto &entry : split(text, ',')) {
    auto parts = split(entry, ':');
    if (parts.size() < 2)
      continue;
    long start = 0, end = 0, value = 0;
    if (!to_uint(parts[0], start) || !to_uint(parts[1], end)) {
      ESP_LOGW(TAG, "'%s' is not a window, it was ignored", entry.c_str());
      continue;
    }
    if (parts.size() > 2 && !to_uint(parts[2], value)) {
      ESP_LOGW(TAG, "'%s' is not a window, it was ignored", entry.c_str());
      continue;
    }
    // the panel counts the minutes of a day and the level is 0..15
    if (start < 0 || start >= 1440 || end < 0 || end > 1440 || value < 0 || value > 15) {
      ESP_LOGW(TAG, "the window %s is out of range, it was ignored", entry.c_str());
      continue;
    }
    if (parts.size() > 2)
      out.push_back({(uint16_t) start, (uint16_t) end, (uint8_t) value});
    else
      out.push_back({(uint16_t) start, (uint16_t) end, 0});
  }
  if (out.size() > 6) {
    ESP_LOGW(TAG, "only 6 windows fit into the panel, the rest was ignored");
    out.resize(6);
  }
  return out;
}

// The windows of the power schedule: minutes since midnight.
std::vector<std::pair<uint16_t, uint16_t>> tfled_parse_pairs(const std::string &text) {
  std::vector<std::pair<uint16_t, uint16_t>> out;
  for (const auto &entry : split(text, ',')) {
    auto parts = split(entry, ':');
    if (parts.size() < 2)
      continue;
    long start = 0, end = 0;
    if (!to_uint(parts[0], start) || !to_uint(parts[1], end)) {
      ESP_LOGW(TAG, "'%s' is not a window, it was ignored", entry.c_str());
      continue;
    }
    if (start < 0 || start >= 1440 || end < 0 || end > 1440) {
      ESP_LOGW(TAG, "the window %s is out of range, it was ignored", entry.c_str());
      continue;
    }
    out.push_back({(uint16_t) start, (uint16_t) end});
  }
  if (out.size() > 4) {
    ESP_LOGW(TAG, "only 4 windows fit into the panel, the rest was ignored");
    out.resize(4);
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

// The days since 1970-01-01 of a date (Howard Hinnant's algorithm).
int32_t tfled_days_from_civil(int year, int month, int day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = (unsigned) (year - era * 400);
  const unsigned doy = (153 * (unsigned) (month + (month > 2 ? -3 : 9)) + 2) / 5 + (unsigned) day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int) doe - 719468;
}

int32_t tfled_parse_date(const std::string &text) {
  int y = 0, m = 0, d = 0, n = 0;
  if (sscanf(text.c_str(), "%d-%d-%d%n", &y, &m, &d, &n) != 3)
    return -1;
  // nothing but spaces may follow the date
  for (size_t i = (size_t) n; i < text.size(); i++) {
    if (text[i] != ' ' && text[i] != '\t' && text[i] != '\r' && text[i] != '\n')
      return -1;
  }
  if (y < 1970 || y > 2999 || m < 1 || m > 12 || d < 1)
    return -1;
  // the day has to exist in that month
  static const int days_in_month[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int max_day = days_in_month[m - 1];
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
    max_day = 29;
  if (d > max_day)
    return -1;
  return tfled_days_from_civil(y, m, d);
}

// Decode the 0x70-byte device block.
static void decode_status(const std::vector<uint8_t> &blk, TFLedStatus *status) {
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
}

std::string TFLedStatus::to_string() const {
  std::string out = "panel " + std::to_string(this->width) + "x" + std::to_string(this->height) +
                    " word=" + std::to_string(this->word) + " ip=" + this->ip;
  out += " sleep state=" + std::to_string(this->sleep_state) + " mode=" + std::to_string(this->sleep_mode);
  out += " " + std::to_string(this->sleep_start) + ".." + std::to_string(this->sleep_end);
  out += " brightness=" + std::to_string(this->brightness) + " mode=" + std::to_string(this->brightness_mode);
  return out;
}

// ---------- the component ----------

uint8_t TFLedComponent::next_counter() {
  this->counter_ = (uint8_t) ((this->counter_ + 1) & 0xFF);
  if (this->counter_ < 6)
    this->counter_ = 6;
  return this->counter_;
}

// The bl of a frame: 8..15 for the normal frames, 8..23 for the handshake.
uint8_t TFLedComponent::random_bl(uint8_t mask) { return (uint8_t) ((random_uint32() & mask) + 8); }

// Read the bytes that are in the buffer and throw them away.  With drain_ms > 0 the buffer is
// emptied for that long, so a late answer of the panel cannot be mistaken for the answer of
// the next command.
void TFLedComponent::drain_rx(uint32_t drain_ms) {
  uint8_t c;
  while (this->available() > 0 && this->read_byte(&c)) {
  }
  const uint32_t start = millis();
  while (millis() - start < drain_ms) {
    while (this->available() > 0 && this->read_byte(&c)) {
    }
    delay(1);
  }
  this->rx_buf_.clear();
  this->rx_scan_ = 0;
}

// Look for a complete reply in the bytes that came in.
bool TFLedComponent::poll_reply(uint8_t *status, std::vector<uint8_t> *payload) {
  uint8_t c;
  while (this->available() > 0 && this->read_byte(&c))
    this->rx_buf_.push_back(c);
  if (this->rx_buf_.size() > 2048) {
    // the panel sends something that is not a reply: throw it away
    this->rx_buf_.clear();
    this->rx_scan_ = 0;
    return false;
  }
  if (this->rx_buf_.empty())
    return false;
  if (tfled_parse_reply(this->rx_buf_, &this->rx_scan_, payload, status) != TFLED_REPLY_OK)
    return false;
  // the reply is used, the buffer starts again with the next one
  this->rx_buf_.clear();
  this->rx_scan_ = 0;
  return true;
}

// Send a frame and wait for the reply.  Only used where a short answer is needed (the setup),
// every command of an operation goes through the state machine.
bool TFLedComponent::send_and_wait(const std::vector<uint8_t> &packet, std::vector<uint8_t> *reply,
                                   uint32_t timeout_ms) {
  for (uint8_t attempt = 0; attempt < 3; attempt++) {
    this->drain_rx(0);
    this->write_array(packet.data(), packet.size());
    this->flush();
    this->rx_buf_.clear();
    this->rx_scan_ = 0;
    const uint32_t start = millis();
    while (true) {
      uint8_t status = 0;
      std::vector<uint8_t> payload;
      if (this->poll_reply(&status, &payload)) {
        if (status != 0) {
          ESP_LOGW(TAG, "the panel answered with status %u", (unsigned) status);
          return false;
        }
        if (reply != nullptr)
          *reply = payload;
        return true;
      }
      if (millis() - start > timeout_ms)
        break;
      yield();
    }
    ESP_LOGW(TAG, "the panel did not answer (attempt %u)", (unsigned) (attempt + 1));
    this->drain_rx(50);
  }
  return false;
}

// The ping of the setup: the panel needs a moment to answer after a reset (measured on the
// panel: it answers about a second after the board boots), so the setup waits a bit longer.
bool TFLedComponent::ping_sync() {
  const auto packet = tfled_build_frame(0x12, 0, 0, this->device_addr_, {}, this->next_counter(), this->random_bl(7));
  std::vector<uint8_t> reply;
  if (!this->send_and_wait(packet, &reply, 700))
    return false;
  if (reply.size() >= 5) {
    this->model_ = (uint16_t) ((reply[0] << 8) | (reply[1] & 0x0F));
    this->firmware_ = std::to_string(reply[2]) + "." + std::to_string(reply[3]) + "." + std::to_string(reply[4]);
  }
  return true;
}

// ---------- the operation state machine ----------

void TFLedComponent::process_step() {
  if (this->steps_.empty())
    return;
  const OpStep &step = this->steps_[this->step_index_];

  if (this->rx_waiting_) {
    uint8_t status = 0;
    std::vector<uint8_t> payload;
    if (!this->poll_reply(&status, &payload)) {
      if (millis() - this->rx_start_ < this->rx_timeout_)
        return;  // the answer is not there yet
      // nothing came: throw away what is in the buffer and try again
      this->drain_rx(50);
      if (++this->step_attempt_ < 3) {
        ESP_LOGW(TAG, "the panel did not answer, the frame is sent again");
        this->rx_waiting_ = false;
        return;
      }
      this->step_failed(step, "the panel did not answer");
      return;
    }
    this->rx_waiting_ = false;
    this->tx_pending_ = false;
    if (status != 0) {
      this->step_failed(step, "the panel answered with an error");
      return;
    }
    this->step_attempt_ = 0;
    this->handle_reply(step, status, payload);
    return;
  }

  // the gap between two frames
  if ((int32_t) (millis() - this->gap_until_) < 0)
    return;
  this->send_step(step);
}

void TFLedComponent::send_step(const OpStep &step) {
  std::vector<uint8_t> packet;
  const uint16_t addr = step.addr < 0 ? (uint16_t) this->device_addr_ : (uint16_t) step.addr;
  switch (step.op) {
    case Op::PING:
      packet = tfled_build_frame(0x12, 0, 0, addr, {}, this->next_counter(), this->random_bl(7));
      break;
    case Op::DEVBLOCK:
      packet = tfled_build_frame(0x21, 0, 0, addr, {}, this->next_counter(), this->random_bl(7));
      break;
    case Op::HANDSHAKE: {
      // cmd 0xC1 has its own 16-byte layout (tfled/protocol.py::handshake).
      const uint8_t bl = this->random_bl(15);
      packet = tfled_build_handshake(addr, bl, (uint8_t) (random_uint32() % 100 + 50), (uint8_t) random_uint32(),
                                     (uint8_t) random_uint32(), (uint8_t) random_uint32());
      break;
    }
    case Op::BEGIN:
      packet = tfled_build_frame(0x14, 0, 0, addr, this->begin_payload_, this->next_counter(), this->random_bl(7));
      break;
    case Op::DATA: {
      std::vector<uint8_t> payload(4 + UPLOAD_CHUNK, 0);
      const uint32_t off = this->upload_offset_;
      for (int i = 0; i < 4; i++)
        payload[(size_t) i] = (uint8_t) ((off >> (8 * i)) & 0xFF);
      const size_t left = this->upload_image_.size() - (size_t) off;
      const size_t n = std::min((size_t) UPLOAD_CHUNK, left);
      memcpy(&payload[4], &this->upload_image_[off], n);
      payload.resize(4 + n);
      this->upload_chunk_sent_ = (uint32_t) n;
      // The data frames carry the device word as address.
      packet = tfled_build_frame(0x13, 0, 0, this->device_word_, payload, this->next_counter(), this->random_bl(7));
      break;
    }
    case Op::END: {
      const uint8_t a1 = this->upload_failed_ ? 0 : step.a1;
      packet = tfled_build_frame(0x15, a1, 0, addr, this->end_payload_, this->next_counter(), this->random_bl(7));
      break;
    }
    case Op::WRITE_BLOCK:
      packet = tfled_build_frame(0x20, 0x02, 0, addr, this->device_block_, this->next_counter(), this->random_bl(7));
      break;
    case Op::WRITE_SLEEP:
      packet = tfled_build_frame(0x24, 0, 0, addr, this->sleep_payload_, this->next_counter(), this->random_bl(7));
      break;
    case Op::WRITE_DATE:
      packet = tfled_build_frame(0x25, 0, 0, addr, this->date_payload_, this->next_counter(), this->random_bl(7));
      break;
  }
  // A late answer of the panel (the one of the command before) would be taken for the answer of
  // this command, so the buffer is emptied before the frame goes out.
  this->drain_rx(0);
  // The frame before was answered, so it is on the wire completely; if it was not (a retry), the
  // line is flushed first, so that two frames cannot overlap.
  if (this->tx_pending_)
    this->flush();
  this->write_array(packet.data(), packet.size());
  this->tx_pending_ = true;
  this->rx_buf_.clear();
  this->rx_scan_ = 0;
  this->rx_waiting_ = true;
  this->rx_start_ = millis();
  this->rx_timeout_ = step.timeout_ms;
}

void TFLedComponent::handle_reply(const OpStep &step, uint8_t status, const std::vector<uint8_t> &payload) {
  (void) status;
  switch (step.op) {
    case Op::PING: {
      if (payload.size() < 5) {
        this->operation_failed("the answer of the panel is too short");
        return;
      }
      this->model_ = (uint16_t) ((payload[0] << 8) | (payload[1] & 0x0F));
      this->firmware_ =
          std::to_string(payload[2]) + "." + std::to_string(payload[3]) + "." + std::to_string(payload[4]);
      if (step.check_model && this->model_ != SUPPORTED_MODEL) {
        char msg[80];
        snprintf(msg, sizeof(msg), "the panel is model 0x%04x, only 0x%04x is supported", (unsigned) this->model_,
                 (unsigned) SUPPORTED_MODEL);
        this->operation_failed(msg);
        return;
      }
      this->connected_ = true;
      this->status_clear_warning();
      break;
    }
    case Op::DEVBLOCK: {
      if (payload.size() < 0x70) {
        this->operation_failed("the device block is too short");
        return;
      }
      this->device_block_ = payload;
      this->device_word_ = (uint16_t) (payload[4] | (payload[5] << 8));
      this->width_ = (uint16_t) (payload[6] | (payload[7] << 8));
      this->height_ = (uint16_t) (payload[8] | (payload[9] << 8));
      if (this->op_upload_) {
        if (this->op_render_text_) {
          this->op_render_text_ = false;
          if (!this->render_pending_text())
            return;
        } else if (this->upload_image_.empty()) {
          this->operation_failed("there is nothing to upload");
          return;
        } else {
          this->build_upload_payloads();
        }
      }
      if (this->op_brightness_) {
        const int what = this->build_brightness_block();
        if (what < 0)
          return;
        if (what > 0) {
          // the panel already has this level
          this->operation_done();
          return;
        }
      }
      if (this->op_publish_status_) {
        TFLedStatus status_block;
        decode_status(this->device_block_, &status_block);
        this->publish_status(status_block);
      }
      break;
    }
    case Op::HANDSHAKE:
      break;
    case Op::BEGIN:
      break;
    case Op::DATA: {
      this->upload_offset_ += this->upload_chunk_sent_;
      if (this->upload_offset_ < this->upload_image_.size()) {
        // the panel needs a moment before the next block
        this->gap_until_ = millis() + step.gap_ms;
        return;  // the next block follows
      }
      break;
    }
    case Op::END: {
      if (this->upload_failed_) {
        // the upload was aborted (a data block did not get through): the panel has the
        // old program, not the new one
        this->operation_failed("the upload was aborted, the panel keeps the old program");
        return;
      }
      this->last_upload_hash_ = this->pending_hash_;
      this->last_upload_ms_ = millis();
      this->has_uploaded_ = true;
      this->upload_image_.clear();
      if (this->message_text_ != nullptr && !this->pending_message_.empty()) {
        this->message_text_->publish_state(this->pending_message_);
        this->last_message_ = this->pending_message_;
      }
      ESP_LOGI(TAG, "the program is on the panel");
      break;
    }
    case Op::WRITE_BLOCK: {
      this->busy_start_ = millis();
      this->busy_ms_ = BRIGHTNESS_BUSY_MS;
      this->publish_brightness(this->pending_level_);
      ESP_LOGI(TAG, "the brightness is %u", (unsigned) this->pending_level_);
      break;
    }
    case Op::WRITE_SLEEP:
      ESP_LOGI(TAG, "the schedule is written");
      break;
    case Op::WRITE_DATE:
      this->last_date_days_ = (int32_t) this->pending_date_;
      this->date_pending_ = false;
      this->date_retry_ = false;
      ESP_LOGI(TAG, "the date is written");
      break;
  }

  this->step_index_++;
  this->step_attempt_ = 0;
  if (this->step_index_ >= this->steps_.size()) {
    this->operation_done();
    return;
  }
  this->gap_until_ = millis() + this->steps_[this->step_index_].gap_ms;
}

// A step did not work.  A data block is skipped (the panel is told to abort the program), a
// program that does not start or does not end is tried once more from the beginning.
void TFLedComponent::step_failed(const OpStep &step, const char *reason) {
  ESP_LOGW(TAG, "%s", reason);
  if (step.op == Op::DATA) {
    this->upload_failed_ = true;
    this->upload_offset_ = this->upload_image_.size();
    this->step_index_++;
    this->step_attempt_ = 0;
    if (this->step_index_ < this->steps_.size())
      this->gap_until_ = millis() + this->steps_[this->step_index_].gap_ms;
    return;
  }
  if ((step.op == Op::BEGIN || step.op == Op::END) && this->upload_retries_ < 1) {
    this->upload_retries_++;
    ESP_LOGW(TAG, "the upload is tried once more");
    this->upload_offset_ = 0;
    this->upload_failed_ = false;
    this->build_upload_steps();
    return;
  }
  this->operation_failed(reason);
}

void TFLedComponent::operation_failed(const std::string &reason) {
  ESP_LOGW(TAG, "%s", reason.c_str());
  if (this->op_is_date_) {
    // the date did not get through (the panel was off, the answer was too short, ...):
    // try it again in a minute
    this->date_pending_ = false;
    this->date_retry_ = true;
    this->date_fail_ms_ = millis();
  }
  if (this->op_ping_only_) {
    // only a ping that fails means that the panel is not there
    this->connected_ = false;
    this->status_set_warning("the panel does not answer");
  } else {
    this->publish_error(reason);
  }
  // the text entity shows the message that is on the panel, not the one that failed
  if (this->message_text_ != nullptr && !this->last_message_.empty())
    this->message_text_->publish_state(this->last_message_);
  this->steps_.clear();
  this->step_index_ = 0;
  this->rx_waiting_ = false;
  // the frame that did not get through may still be on the wire: the line is flushed, so the
  // next frame does not wait for it and does not overlap with it
  this->flush();
  this->tx_pending_ = false;
  this->upload_image_.clear();
  this->op_render_text_ = false;
  this->op_upload_ = false;
  this->op_brightness_ = false;
  this->op_publish_status_ = false;
  this->op_ping_only_ = false;
  this->op_is_date_ = false;
}

void TFLedComponent::operation_done() {
  // The panel did what it was asked to: the last error is not the truth any more.  The poll of
  // the connection is not a request of the user, so it does not clear the error.
  if (!this->op_ping_only_ && !this->last_error_.empty()) {
    if (this->error_sensor_ != nullptr)
      this->error_sensor_->publish_state("");
    this->last_error_.clear();
  }
  this->steps_.clear();
  this->step_index_ = 0;
  this->rx_waiting_ = false;
  this->op_render_text_ = false;
  this->op_upload_ = false;
  this->op_brightness_ = false;
  this->op_publish_status_ = false;
  this->op_ping_only_ = false;
  this->op_is_date_ = false;
}

void TFLedComponent::start_ping_operation() {
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->op_ping_only_ = true;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

// The steps of a program upload: ping, read the panel, handshake, begin, the data blocks, end.
void TFLedComponent::build_upload_steps() {
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, true});
  this->steps_.push_back({Op::DEVBLOCK, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::HANDSHAKE, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::BEGIN, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::DATA, 0, 0, -1, REPLY_TIMEOUT_MS, UPLOAD_GAP_MS, false});
  this->steps_.push_back({Op::END, 5, 0, -1, 3000, UPLOAD_END_GAP_MS, false});
  this->op_upload_ = true;
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

void TFLedComponent::build_brightness_steps() {
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, true});
  this->steps_.push_back({Op::DEVBLOCK, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::WRITE_BLOCK, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

// The first field of the 0x14 payload is the size of one frame, not the size of the program.
void TFLedComponent::build_upload_payloads() {
  this->begin_payload_.assign(8, 0);
  const uint32_t max_bytes = tfled_frame_bytes(this->width_, this->height_);
  for (int i = 0; i < 4; i++) {
    this->begin_payload_[(size_t) i] = (uint8_t) ((max_bytes >> (8 * i)) & 0xFF);
    this->begin_payload_[4 + (size_t) i] = (uint8_t) ((this->upload_image_.size() >> (8 * i)) & 0xFF);
  }
  uint32_t sum = 0;
  for (uint8_t byte : this->upload_image_)
    sum += byte;
  const uint32_t checksum = ~sum;
  this->end_payload_.assign(8, 0);
  for (int i = 0; i < 4; i++) {
    this->end_payload_[(size_t) i] = (uint8_t) ((checksum >> (8 * i)) & 0xFF);
    this->end_payload_[4 + (size_t) i] = (uint8_t) ((this->upload_image_.size() >> (8 * i)) & 0xFF);
  }
}

// Render the message and build the program image of it.
bool TFLedComponent::render_pending_text() {
  if (this->width_ == 0 || this->height_ == 0) {
    this->operation_failed("the size of the panel is unknown");
    return false;
  }
  const std::string &text = this->pending_text_.text;
  uint8_t scale = this->pending_text_.scale;
  uint8_t max_scale = (uint8_t) (this->height_ / 8);
  if (max_scale < 1)
    max_scale = 1;
  if (scale == 0)
    scale = tfled_auto_scale(text, this->width_, this->height_);
  if (scale > max_scale)
    scale = max_scale;  // the glyph has to fit into the panel

  // How much memory does the message need?  The bitmap of the text and the program image.
  const size_t glyphs = std::min((size_t) text.size(), (size_t) MAX_TEXT);
  const size_t ink_bytes = (glyphs * 8 * (size_t) scale * 8 * (size_t) scale + 7) / 8;
  const size_t pages = (glyphs * 8 * (size_t) scale + this->width_ - 1) / this->width_ + 1;
  const size_t frame_bytes = tfled_frame_bytes(this->width_, this->height_);
  const size_t image_bytes = 0x84 + 0x1BC + 0x14 + pages * (4 + frame_bytes);
  if (!this->check_heap(ink_bytes + 2 * image_bytes + 4096))
    return false;

  const TFLedInk ink =
      tfled_render_text(text, scale, this->pending_text_.red, this->pending_text_.green, this->pending_text_.blue);
  this->upload_image_ = tfled_build_text_image(ink, this->width_, this->height_, this->pending_text_.effect,
                                               this->pending_text_.align, this->pending_text_.speed, 100, 60,
                                               (uint32_t) millis() ^ (uint32_t) this->counter_);
  this->build_upload_payloads();
  return true;
}

// The device block with the new brightness.  0: the block is ready, 1: nothing to do,
// -1: the block is broken.
int TFLedComponent::build_brightness_block() {
  if (this->device_block_.size() != 0x70) {
    this->operation_failed("the device block has the wrong size");
    return -1;
  }
  const uint8_t old_level = this->device_block_[0x50];
  if (this->pending_windows_.empty() && !this->pending_clear_windows_ && this->pending_mode_ < 0 &&
      old_level == this->pending_level_) {
    // the panel already has this level: writing it again would only wear the flash
    ESP_LOGD(TAG, "the panel already has the brightness %u", (unsigned) this->pending_level_);
    this->publish_brightness(this->pending_level_);
    return 1;
  }
  this->device_block_[0x50] = this->pending_level_;
  if (this->pending_mode_ >= 0)
    this->device_block_[0x51] = (uint8_t) this->pending_mode_;
  size_t used = 0;
  for (const auto &window : this->pending_windows_) {
    if (used >= 6)
      break;
    const size_t off = 0x52 + 5 * used;
    this->device_block_[off] = (uint8_t) (window.start & 0xFF);
    this->device_block_[off + 1] = (uint8_t) (window.start >> 8);
    this->device_block_[off + 2] = (uint8_t) (window.end & 0xFF);
    this->device_block_[off + 3] = (uint8_t) (window.end >> 8);
    this->device_block_[off + 4] = window.value;
    used++;
  }
  if (used > 0 || this->pending_clear_windows_) {
    // An unused window is marked with 0x8000 in its start time.  A leftover window overrides
    // the manual level, so the slots that are not used have to be marked.
    for (size_t i = used; i < 6; i++) {
      const size_t off = 0x52 + 5 * i;
      this->device_block_[off] = 0x00;
      this->device_block_[off + 1] = 0x80;
      this->device_block_[off + 2] = 0x00;
      this->device_block_[off + 3] = 0x00;
      this->device_block_[off + 4] = 0x00;
    }
  }
  return 0;
}

void TFLedComponent::build_schedule_payload() {
  this->sleep_payload_.assign(24, 0);
  this->sleep_payload_[0] = this->pending_schedule_state_;
  this->sleep_payload_[1] = this->pending_schedule_mode_;
  this->sleep_payload_[4] = (uint8_t) (this->pending_schedule_start_ & 0xFF);
  this->sleep_payload_[5] = (uint8_t) (this->pending_schedule_start_ >> 8);
  this->sleep_payload_[6] = (uint8_t) (this->pending_schedule_end_ & 0xFF);
  this->sleep_payload_[7] = (uint8_t) (this->pending_schedule_end_ >> 8);
  for (size_t i = 0; i < this->pending_schedule_windows_.size() && i < 4; i++) {
    const size_t off = 8 + 4 * i;
    this->sleep_payload_[off] = (uint8_t) (this->pending_schedule_windows_[i].first & 0xFF);
    this->sleep_payload_[off + 1] = (uint8_t) (this->pending_schedule_windows_[i].first >> 8);
    this->sleep_payload_[off + 2] = (uint8_t) (this->pending_schedule_windows_[i].second & 0xFF);
    this->sleep_payload_[off + 3] = (uint8_t) (this->pending_schedule_windows_[i].second >> 8);
  }
}

void TFLedComponent::build_date_payload() {
  this->date_payload_.assign(8, 0);
  for (int i = 0; i < 4; i++)
    this->date_payload_[(size_t) i] = (uint8_t) ((this->pending_date_ >> (8 * i)) & 0xFF);
}

// Is there enough memory left for the message?
bool TFLedComponent::check_heap(size_t needed) {
  (void) needed;
#ifdef USE_ESP32
  const size_t free_block = heap_caps_get_largest_free_block(0);
  if (free_block != 0 && needed > free_block) {
    ESP_LOGW(TAG, "not enough memory: %u bytes are needed, %u are free", (unsigned) needed,
             (unsigned) free_block);
    return false;
  }
#endif
  return true;
}

// The hash of the message: the same message is not uploaded twice.
uint32_t TFLedComponent::hash_pending_text() const {
  uint32_t h = 2166136261u;
  auto mix = [&h](uint8_t value) {
    h ^= value;
    h *= 16777619u;
  };
  for (char c : this->pending_text_.text)
    mix((uint8_t) c);
  mix(this->pending_text_.effect);
  mix(this->pending_text_.red);
  mix(this->pending_text_.green);
  mix(this->pending_text_.blue);
  mix(this->pending_text_.align);
  mix(this->pending_text_.speed);
  mix(this->pending_text_.scale);
  return h;
}

// A program image that arrives as a hex string.
bool TFLedComponent::parse_program(const std::string &hex, std::vector<uint8_t> *image, std::string *error) {
  size_t digits = 0;
  for (char c : hex) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
      continue;
    const bool is_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!is_hex) {
      *error = "the program is not a hex string";
      return false;
    }
    digits++;
  }
  if (digits == 0) {
    *error = "the program is empty";
    return false;
  }
  if (digits % 2 != 0) {
    *error = "the program has an odd number of digits";
    return false;
  }
  const size_t size = digits / 2;
  if (size > MAX_PROGRAM_BYTES) {
    *error = "the program is too big";
    return false;
  }
  image->clear();
  image->reserve(size);
  int hi = -1;
  for (char c : hex) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
      continue;
    int v;
    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = c - 'a' + 10;
    else
      v = c - 'A' + 10;
    if (hi < 0) {
      hi = v;
    } else {
      image->push_back((uint8_t) ((hi << 4) | v));
      hi = -1;
    }
  }
  if (image->size() < 0x84 + 0x1BC) {
    *error = "the program is too short";
    return false;
  }
  const uint32_t program_offset = (uint32_t) ((*image)[0x80] | ((*image)[0x81] << 8) | ((*image)[0x82] << 16) |
                                               ((*image)[0x83] << 24));
  if (program_offset != 0x84 || (*image)[0x7A] != 0x50) {
    *error = "the program is not a program image";
    return false;
  }
  return true;
}

// ---------- the requests ----------

void TFLedComponent::request_send_text(const std::string &text, uint8_t effect, uint8_t red, uint8_t green,
                                       uint8_t blue, uint8_t align, uint8_t speed, uint8_t scale) {
  PendingText pending;
  pending.text = text;
  pending.effect = effect;
  pending.red = red;
  pending.green = green;
  pending.blue = blue;
  pending.align = align;
  pending.speed = speed;
  pending.scale = scale;
  this->enqueue(TFLedJobKind::TEXT, [this, pending]() { this->do_send_text(pending); });
}

void TFLedComponent::request_send_image(const std::vector<uint8_t> &image) {
  this->enqueue(TFLedJobKind::PROGRAM, [this, image]() {
    if (image.empty()) {
      ESP_LOGW(TAG, "the program image is empty");
      return;
    }
    this->pending_message_.clear();
    this->pending_hash_ = 0;
    this->upload_image_ = image;
    this->upload_offset_ = 0;
    this->upload_failed_ = false;
    this->upload_retries_ = 0;
    this->op_render_text_ = false;
    this->build_upload_steps();
  });
}

void TFLedComponent::request_send_program(std::string hex) {
  this->enqueue(TFLedJobKind::PROGRAM, [this, hex = std::move(hex)]() { this->do_send_program(hex); });
}

void TFLedComponent::request_set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows,
                                            bool clear_windows) {
  this->enqueue(TFLedJobKind::BRIGHTNESS, [this, value, mode, windows, clear_windows]() {
    this->do_set_brightness(value, mode, windows, clear_windows);
  });
}

void TFLedComponent::request_set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                                          const std::vector<std::pair<uint16_t, uint16_t>> &windows) {
  this->enqueue(TFLedJobKind::SCHEDULE, [this, state, mode, start_min, end_min, windows]() {
    this->do_set_schedule(state, mode, start_min, end_min, windows);
  });
}

void TFLedComponent::request_set_date(uint32_t days_since_epoch) {
  this->enqueue(TFLedJobKind::DATE, [this, days_since_epoch]() { this->do_set_date(days_since_epoch); });
}

void TFLedComponent::request_read_status() {
  this->enqueue(TFLedJobKind::STATUS, [this]() { this->do_read_status(); });
}

void TFLedComponent::do_send_text(const PendingText &text) {
  this->rate_limit_logged_ = false;
  this->pending_text_ = text;
  this->pending_hash_ = this->hash_pending_text();
  if (this->has_uploaded_ && this->pending_hash_ == this->last_upload_hash_) {
    ESP_LOGW(TAG, "the same message is already on the panel, the upload was skipped");
    return;
  }
  this->pending_message_ = text.text;
  this->upload_image_.clear();
  this->upload_offset_ = 0;
  this->upload_failed_ = false;
  this->upload_retries_ = 0;
  this->op_render_text_ = true;
  this->build_upload_steps();
}

void TFLedComponent::do_send_program(const std::string &hex) {
  std::vector<uint8_t> image;
  std::string error;
  if (!this->parse_program(hex, &image, &error)) {
    ESP_LOGW(TAG, "the program was not sent: %s", error.c_str());
    this->publish_error("the program was not sent: " + error);
    return;
  }
  if (!this->check_heap(image.size() * 2 + 4096))
    return;
  this->pending_message_.clear();
  this->pending_hash_ = 0;
  this->upload_image_ = std::move(image);
  this->upload_offset_ = 0;
  this->upload_failed_ = false;
  this->upload_retries_ = 0;
  this->op_render_text_ = false;
  this->build_upload_steps();
}

void TFLedComponent::do_set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows,
                                       bool clear_windows) {
  this->pending_level_ = value;
  this->pending_mode_ = mode;
  this->pending_windows_ = windows;
  this->pending_clear_windows_ = clear_windows;
  this->op_brightness_ = true;
  this->build_brightness_steps();
}

void TFLedComponent::do_set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                                     const std::vector<std::pair<uint16_t, uint16_t>> &windows) {
  this->pending_schedule_state_ = state;
  this->pending_schedule_mode_ = mode;
  this->pending_schedule_start_ = start_min;
  this->pending_schedule_end_ = end_min;
  this->pending_schedule_windows_ = windows;
  this->build_schedule_payload();
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::WRITE_SLEEP, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

void TFLedComponent::do_set_date(uint32_t days) {
  this->op_is_date_ = true;
  this->pending_date_ = days;
  this->build_date_payload();
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::WRITE_DATE, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

void TFLedComponent::do_read_status() {
  this->op_publish_status_ = true;
  this->steps_.clear();
  this->steps_.push_back({Op::PING, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->steps_.push_back({Op::DEVBLOCK, 0, 0, -1, REPLY_TIMEOUT_MS, 0, false});
  this->step_index_ = 0;
  this->step_attempt_ = 0;
  this->rx_waiting_ = false;
  this->gap_until_ = millis();
}

// ---------- the request queue ----------

void TFLedComponent::enqueue(TFLedJobKind kind, std::function<void()> job) {
  // Only one request of a kind is pending: a newer one replaces the older one.
  for (auto &entry : this->jobs_) {
    if (entry.kind == kind) {
      ESP_LOGD(TAG, "a newer request replaces the pending one");
      entry.fn = std::move(job);
      return;
    }
  }
  if (this->jobs_.size() >= MAX_JOBS) {
    ESP_LOGW(TAG, "too many requests, the new one was dropped");
    if (kind == TFLedJobKind::DATE) {
      // the date was not queued: try it again in a minute
      this->date_pending_ = false;
      this->date_retry_ = true;
      this->date_fail_ms_ = millis();
    }
    return;
  }
  this->jobs_.push_back({kind, std::move(job)});
}

void TFLedComponent::process_jobs() {
  if (this->jobs_.empty() || !this->steps_.empty())
    return;
  if (this->busy_ms_ > 0 && millis() - this->busy_start_ < this->busy_ms_)
    return;
  // The first request that can run now: an upload waits for the rate limit of the panel, the
  // other requests do not have to wait for it.
  auto it = this->jobs_.begin();
  while (it != this->jobs_.end()) {
    const bool is_upload = it->kind == TFLedJobKind::TEXT || it->kind == TFLedJobKind::PROGRAM;
    if (!is_upload || !this->has_uploaded_ || millis() - this->last_upload_ms_ >= UPLOAD_RATE_LIMIT_MS)
      break;
    if (!this->rate_limit_logged_) {
      ESP_LOGW(TAG, "the panel needs a moment, the upload is delayed");
      this->rate_limit_logged_ = true;
    }
    ++it;
  }
  if (it == this->jobs_.end())
    return;  // everything waits for the rate limit of the panel
  Job next = std::move(*it);
  this->jobs_.erase(it);
  next.fn();
}

// ---------- the state of the panel ----------

void TFLedComponent::publish_brightness(uint8_t level) {
  this->panel_level_ = level;
  if (this->number_ != nullptr)
    this->number_->publish_state((float) level);
  if (this->select_ != nullptr && level < this->select_->size())
    this->select_->publish_state((size_t) level);
  if (this->light_ != nullptr)
    this->light_->sync_state(level);
}

void TFLedComponent::publish_status(const TFLedStatus &status) {
  this->publish_brightness(status.brightness);
  if (this->status_sensor_ != nullptr)
    this->status_sensor_->publish_state(status.to_string());
}

void TFLedComponent::publish_error(const std::string &message) {
  this->last_error_ = message;
  if (this->error_sensor_ != nullptr)
    this->error_sensor_->publish_state(message);
}

// ---------- the component ----------

void TFLedComponent::setup() {
  ESP_LOGI(TAG, "starting, address %u", (unsigned) this->device_addr_);
  if (this->ping_sync()) {
    this->connected_ = true;
    ESP_LOGI(TAG, "model 0x%04x, firmware %s", (unsigned) this->model_, this->firmware_.c_str());
  } else {
    ESP_LOGW(TAG, "the panel does not answer");
    this->status_set_warning("the panel does not answer");
  }
  const auto packet = tfled_build_frame(0x21, 0, 0, this->device_addr_, {}, this->next_counter(), this->random_bl(7));
  std::vector<uint8_t> reply;
  if (this->send_and_wait(packet, &reply, 500) && reply.size() >= 0x70) {
    this->device_block_ = reply;
    this->device_word_ = (uint16_t) (reply[4] | (reply[5] << 8));
    this->width_ = (uint16_t) (reply[6] | (reply[7] << 8));
    this->height_ = (uint16_t) (reply[8] | (reply[9] << 8));
    TFLedStatus status;
    decode_status(this->device_block_, &status);
    ESP_LOGI(TAG, "panel %ux%u, word %u, ip %s", (unsigned) status.width, (unsigned) status.height,
             (unsigned) status.word, status.ip.c_str());
    this->publish_status(status);
  }
}

void TFLedComponent::update() {
  // keep the connection state fresh, but only when nothing else is going on
  if (this->steps_.empty() && this->jobs_.empty())
    this->start_ping_operation();
}

void TFLedComponent::loop() {
  this->process_jobs();
  this->process_step();
#ifdef USE_TIME
  // the date of the panel, once a day
  if (this->time_id_ != nullptr) {
    const auto now = this->time_id_->now();
    if (now.is_valid() && now.year >= 2021) {
      const int32_t days = tfled_days_from_civil(now.year, now.month, now.day_of_month);
      // the last attempt has to be a minute old, otherwise the date is written again and again
      const bool may_try = !this->date_retry_ || (millis() - this->date_fail_ms_) >= 60000;
      if (days != this->last_date_days_ && !this->date_pending_ && may_try) {
        this->date_pending_ = true;
        this->request_set_date((uint32_t) days);
      }
    }
  }
#endif
}

void TFLedComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "TF-M3U / TF-M6UR:");
  ESP_LOGCONFIG(TAG, "  address: %u", (unsigned) this->device_addr_);
  ESP_LOGCONFIG(TAG, "  panel: %ux%u", (unsigned) this->width_, (unsigned) this->height_);
  ESP_LOGCONFIG(TAG, "  model: 0x%04x", (unsigned) this->model_);
  ESP_LOGCONFIG(TAG, "  firmware: %s", this->firmware_.c_str());
}

// ---------- the light platform ----------

light::LightTraits TFLedLight::get_traits() {
  auto traits = light::LightTraits();
  traits.set_supported_color_modes({light::ColorMode::BRIGHTNESS});
  return traits;
}

void TFLedLight::setup_state(light::LightState *state) { this->state_ = state; }

void TFLedLight::write_state(light::LightState *state) {
  auto parent = this->parent_;
  if (parent == nullptr || state == nullptr)
    return;
  // The sign carries the brightness in the device block; 0 turns the panel off.
  const float brightness = state->remote_values.get_brightness();
  const bool on = state->remote_values.is_on();
  // The panel's brightness scale is 0..15, not 0..255.
  uint8_t level = on ? (uint8_t) (brightness * 15.0f + 0.5f) : 0;
  if (level > 15)
    level = 15;
  if (level == 0) {
    // "off" would blank the sign; the brightness is a setting of the panel, so the panel keeps
    // its level.  The light follows the panel instead (see sync_state).
    ESP_LOGD(TAG, "the light was switched off, the panel keeps its brightness");
    if (parent->panel_level() <= 15)
      this->sync_state(parent->panel_level());
    return;
  }
  if (level == parent->panel_level())
    return;  // the panel already has this level
  parent->request_set_brightness(level, -1, {}, false);
}

// The panel is the truth: the light shows the level the panel has.
void TFLedLight::sync_state(uint8_t level) {
  if (this->state_ == nullptr)
    return;
  if (level > 15)
    return;  // the level of the panel is not known yet
  light::LightColorValues values;
  values.set_state(level > 0);
  values.set_brightness((float) level / 15.0f);
  this->state_->set_external_state(values);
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
  // The state is published when the program is on the panel, not when the request is made.
  parent->request_send_text(value, effect, red, green, blue, align, speed, 0);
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
  parent->request_set_brightness(level, -1, {}, false);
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
  // The state is published when the panel has the new level.
  parent->request_set_brightness(level, -1, {}, false);
}

}  // namespace tfled
}  // namespace esphome
