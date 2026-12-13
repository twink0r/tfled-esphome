#pragma once

// ESPHome component for the TF-M3U / TF-M6UR LED sign controller (model word 0x9006, fw 0.7.6).
//
// The wire protocol was reverse engineered from PowerLed.exe and verified on real hardware with the
// Python tool in this repo (tfled/protocol.py, tfled/device.py, tfled/config.py).  Every command
// below follows the path that was verified on the panel:
//
//   0x12  ping / info                     (model, firmware)
//   0x21  read the 0x70-byte device block (size, word, network, schedule, brightness)
//   0xC1  handshake
//   0x14/0x13/0x15  program upload
//   0x20  write the device block back (brightness, mask 2)
//   0x24  write the 24-byte sleepcfg block (power schedule)
//   0x25  set the controller date (days since 1970-01-01)
//
// The XML config upload (cmd 0x20 with an XML payload) is NOT used: the 0x9006 rejects it with
// status 5.  Brightness goes through the device block instead.

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/light/light_output.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/text/text.h"
#include "esphome/components/number/number.h"
#include "esphome/components/select/select.h"

#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "tfled_image.h"

namespace esphome {
namespace tfled {

// One brightness window: minutes since midnight and the level used in that window.
struct TFLedWindow {
  uint16_t start;
  uint16_t end;
  uint8_t value;
};

// Everything the 0x70-byte device block tells us (tfled/device.py::status).
struct TFLedStatus {
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t word = 0;
  std::string ip;
  std::string gateway;
  std::string netmask;
  uint8_t sleep_state = 0;
  uint8_t sleep_mode = 0;
  uint16_t sleep_start = 0;
  uint16_t sleep_end = 0;
  std::vector<std::pair<uint16_t, uint16_t>> sleep_windows;
  uint8_t brightness = 0;
  uint8_t brightness_mode = 0;
  std::vector<TFLedWindow> brightness_windows;

  std::string to_string() const;
};

class TFLedBrightnessSelect;

class TFLedComponent : public PollingComponent, public uart::UARTDevice {
 public:
  TFLedComponent() = default;

  void setup() override;
  void update() override;
  void loop() override;
  void dump_config() override;

  // ---------- protocol ----------
  // Send one command frame and read the (unscrambled) reply.
  // addr < 0 means "use the configured device address".
  bool call(uint8_t cmd, const std::vector<uint8_t> &payload, uint8_t a1 = 0, uint8_t a2 = 0, int addr = -1,
            std::vector<uint8_t> *reply = nullptr, uint32_t timeout_ms = 500);
  bool ping();
  bool read_device_block(std::vector<uint8_t> *block);
  bool handshake();

  // ---------- commands (all verified on hardware) ----------
  // Read and decode the device block.
  bool read_status(TFLedStatus *status);
  // Brightness: rewrite the device block with the lightercfg bytes changed (cmd 0x20, mask 2).
  // mode < 0 keeps the stored mode.  The panel needs ~1.5 s to apply the new level.
  bool set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows,
                     bool clear_windows = false);
  // Power schedule (cmd 0x24): state 0/1, mode 1 = manual / 2 = timed, minutes since midnight.
  bool set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                    const std::vector<std::pair<uint16_t, uint16_t>> &windows);
  // Controller date (cmd 0x25): days since 1970-01-01.  The device has no time-of-day command.
  bool set_date(uint32_t days_since_epoch);
  // Replace the stored program with a device program image (cmd 0x14 / 0x13 / 0x15).
  bool send_image(const std::vector<uint8_t> &image, uint32_t max_frame_bytes, uint32_t chunk = 128);
  // Render text and upload it as one program.
  bool send_text(const std::string &text, uint8_t effect, uint8_t red, uint8_t green, uint8_t blue, uint8_t align,
                 uint8_t speed, uint8_t scale);

  // ---------- accessors ----------
  uint16_t width() const { return this->width_; }
  uint16_t height() const { return this->height_; }
  uint8_t device_addr() const { return this->device_addr_; }
  void set_device_addr(uint8_t addr) { this->device_addr_ = addr; }
  bool connected() const { return this->connected_; }
  void set_status_sensor(text_sensor::TextSensor *sensor) { this->status_sensor_ = sensor; }

  // The brightness entity mirrors the panel: Home Assistant then shows the real
  // level instead of "unknown", and the light entity can no longer blank the sign.
  void set_number(number::Number *number) { this->number_ = number; }
  /// The dropdown with the brightness levels.
  void set_select(TFLedBrightnessSelect *select) { this->select_ = select; }
  /// Tell Home Assistant what the panel is actually doing.
  void publish_brightness(uint8_t level);

  // Long running work (an upload takes seconds) is queued and done in loop(), so the service
  // call returns immediately and the ESPHome main loop keeps running.
  void enqueue(std::function<void()> job);
  // Publish the decoded device block to the status text sensor.
  void publish_status(const TFLedStatus &status);

 protected:
  bool send_and_wait(const std::vector<uint8_t> &packet, std::vector<uint8_t> *reply, uint32_t timeout_ms);
  std::vector<uint8_t> build_frame(uint8_t cmd, uint8_t a1, uint8_t a2, uint16_t addr,
                                   const std::vector<uint8_t> &payload, uint8_t counter, uint8_t bl);
  uint8_t next_counter();
  void process_jobs();

  uint8_t counter_ = 5;  // the first frame uses counter 6
  uint8_t device_addr_ = 1;
  uint16_t device_word_ = 0;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  uint16_t model_ = 0;
  std::string firmware_;
  bool connected_ = false;
  uint32_t busy_until_{0};  // the panel needs a moment after a brightness write
  std::mt19937 rng_{std::random_device{}()};
  std::vector<std::function<void()>> jobs_;
  text_sensor::TextSensor *status_sensor_{nullptr};
  number::Number *number_{nullptr};
  TFLedBrightnessSelect *select_{nullptr};
};

// ---------- helpers shared by the actions ----------

// "360:1080:15,1080:1440:3" -> brightness windows; "360:1080" -> start/end pairs.
std::vector<TFLedWindow> tfled_parse_windows(const std::string &text);
std::vector<std::pair<uint16_t, uint16_t>> tfled_parse_pairs(const std::string &text);
// "2026-12-09" -> days since 1970-01-01, -1 when the string cannot be read.
int32_t tfled_parse_date(const std::string &text);
// "255,0,0" -> the three colour channels.
void tfled_parse_color(const std::string &text, uint8_t &red, uint8_t &green, uint8_t &blue);

// ---------- actions (the ESPHome services) ----------

template<typename... Ts> class TFLedSendTextAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(std::string, text)
  TEMPLATABLE_VALUE(std::string, color)
  TEMPLATABLE_VALUE(uint8_t, speed)
  TEMPLATABLE_VALUE(uint8_t, scale)

  void set_effect(uint8_t effect) { this->effect_ = effect; }
  void set_align(uint8_t align) { this->align_ = align; }

  void play(const Ts &...x) override {
    auto text = this->text_.value(x...);
    uint8_t red = 255, green = 0, blue = 0;
    tfled_parse_color(this->color_.value_or(x..., std::string("255,0,0")), red, green, blue);
    const uint8_t effect = this->effect_;
    const uint8_t align = this->align_;
    const uint8_t speed = this->speed_.value_or(x..., 1);
    const uint8_t scale = this->scale_.value_or(x..., 0);
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    parent->enqueue([parent, text, effect, red, green, blue, align, speed, scale]() {
      parent->send_text(text, effect, red, green, blue, align, speed, scale);
    });
  }

 protected:
  uint8_t effect_{TFLED_EFFECT_STAY};
  uint8_t align_{TFLED_ALIGN_CENTER};
};

// Hex string ("aabbcc") to bytes.  Used by tfled.send_program, which takes the
// program image as text so it can travel through an API service.
inline std::vector<uint8_t> tfled_parse_hex(const std::string &text) {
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

template<typename... Ts> class TFLedSendImageAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_BYTES(image)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    auto image = this->image_.value(x...);
    parent->enqueue([parent, image]() { parent->send_image(image, image.size()); });
  }
};

// Sends a finished device program image that arrives as a hex string, so the
// program is not compiled into the firmware.
template<typename... Ts> class TFLedSendProgramAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(std::string, image)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    auto hex = this->image_.value(x...);
    parent->enqueue([parent, hex]() {
      const auto bytes = tfled_parse_hex(hex);
      if (bytes.empty()) {
        ESP_LOGW("tfled", "the program image is empty");
        return;
      }
      parent->send_image(bytes, 0);
    });
  }
};

template<typename... Ts> class TFLedSetBrightnessAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(uint8_t, value)
  TEMPLATABLE_VALUE(int, mode)
  TEMPLATABLE_VALUE(std::string, windows)
  /// Clear the brightness windows of the panel (they can override the manual level).
  void set_clear_windows(bool clear) { this->clear_windows_ = clear; }

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    uint8_t value = this->value_.value(x...);
    int mode = this->mode_.value_or(x..., -1);
    std::string windows = this->windows_.value_or(x..., std::string());
    const bool clear_windows = this->clear_windows_;
    parent->enqueue([parent, value, mode, windows, clear_windows]() {
      parent->set_brightness(value, mode, tfled_parse_windows(windows), clear_windows);
    });
  }

 protected:
  bool clear_windows_{false};
};

// Diagnostic: writes the brightness byte as given, without the 0..15 limit of the
// panel.  Used to find out what the controller does with values above 15.
template<typename... Ts> class TFLedSetRawBrightnessAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(uint8_t, value)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    uint8_t value = this->value_.value(x...);
    parent->enqueue([parent, value]() { parent->set_brightness(value, -1, {}); });
  }
};

template<typename... Ts> class TFLedSetScheduleAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(uint8_t, state)
  TEMPLATABLE_VALUE(uint8_t, mode)
  TEMPLATABLE_VALUE(uint16_t, start_min)
  TEMPLATABLE_VALUE(uint16_t, end_min)
  TEMPLATABLE_VALUE(std::string, windows)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    uint8_t state = this->state_.value(x...);
    uint8_t mode = this->mode_.value_or(x..., 1);
    uint16_t start_min = this->start_min_.value_or(x..., 0);
    uint16_t end_min = this->end_min_.value_or(x..., 0);
    std::string windows = this->windows_.value_or(x..., std::string());
    parent->enqueue([parent, state, mode, start_min, end_min, windows]() {
      parent->set_schedule(state, mode, start_min, end_min, tfled_parse_pairs(windows));
    });
  }
};

template<typename... Ts> class TFLedSetDateAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_VALUE(uint32_t, days)
  TEMPLATABLE_VALUE(std::string, date)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    std::string date = this->date_.value_or(x..., std::string());
    uint32_t days = this->days_.value_or(x..., 0);
    if (!date.empty()) {
      int32_t parsed = tfled_parse_date(date);
      if (parsed >= 0)
        days = (uint32_t) parsed;
    }
    parent->enqueue([parent, days]() { parent->set_date(days); });
  }
};

template<typename... Ts> class TFLedGetStatusAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    parent->enqueue([parent]() {
      TFLedStatus status;
      if (parent->read_status(&status))
        parent->publish_status(status);
    });
  }
};

// ---------- light platform ----------

class TFLedLight : public light::LightOutput, public Component, public Parented<TFLedComponent> {
 public:
  light::LightTraits get_traits() override;
  void write_state(light::LightState *state) override;


 protected:
  // The first write_state() call is the state ESPHome restores at boot (off by
  // default).  Writing that to the panel would set brightness 0 and blank the
  // sign, so the first call is ignored and only real changes are written.
  bool first_write_ = true;
  int last_level_ = -1;
};

// ---------- brightness select ----------

// A dropdown with the brightness levels.  The option list is read as "level by
// position": option 0 is level 0, option 1 is level 1 and so on.
class TFLedBrightnessSelect : public select::Select, public Component, public Parented<TFLedComponent> {
 public:
  void control(const std::string &value) override;

  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent != nullptr)
      parent->set_select(this);
  }
};

// ---------- status text sensor ----------

class TFLedStatusSensor : public text_sensor::TextSensor, public Component, public Parented<TFLedComponent> {
 public:
  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent != nullptr)
      parent->set_status_sensor(this);
  }
  void dump_config() override;
};

// ---------- the API entities ----------
//
// The text and number entities are what the network API (ESPHome's web_server) drives:
// POST /text/<message>/set?value=... shows a message, POST /number/<brightness>/set?value=...
// sets the brightness level.  Both are plain ESPHome entities, no custom server code.

class TFLedMessageText : public text::Text, public Parented<TFLedComponent> {
 public:
  void set_effect(uint8_t effect) { this->effect_ = effect; }
  void set_align(uint8_t align) { this->align_ = align; }
  void set_speed(uint8_t speed) { this->speed_ = speed; }
  void set_color(uint8_t red, uint8_t green, uint8_t blue) {
    this->red_ = red;
    this->green_ = green;
    this->blue_ = blue;
  }

 protected:
  void control(const std::string &value) override;

  uint8_t effect_{TFLED_EFFECT_STAY};
  uint8_t align_{TFLED_ALIGN_CENTER};
  uint8_t speed_{1};
  uint8_t red_{255};
  uint8_t green_{0};
  uint8_t blue_{0};
};

class TFLedBrightnessNumber : public number::Number, public Parented<TFLedComponent> {
 public:
  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent != nullptr)
      parent->set_number(this);
  }

 protected:
  void control(float value) override;
};

}  // namespace tfled
}  // namespace esphome
