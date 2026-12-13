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
//
// Every request is queued and the panel is talked to in loop(), one frame per loop: a program
// upload takes seconds and must not block the rest of ESPHome.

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
#ifdef USE_TIME
#include "esphome/components/time/real_time_clock.h"
#endif

#include <deque>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "tfled_image.h"
#include "tfled_protocol.h"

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

// The kinds of request the component queues.  At most one request of a kind is pending, a
// newer request of the same kind replaces the older one.
enum class TFLedJobKind : uint8_t {
  BRIGHTNESS,
  TEXT,
  PROGRAM,
  SCHEDULE,
  DATE,
  STATUS,
};

class TFLedBrightnessSelect;
class TFLedMessageText;
class TFLedLight;

class TFLedComponent : public PollingComponent, public uart::UARTDevice {
 public:
  TFLedComponent() = default;

  void setup() override;
  void update() override;
  void loop() override;
  void dump_config() override;

  // ---------- requests ----------
  // They only queue the work, the panel is talked to in loop(), one frame per loop.
  void request_send_text(const std::string &text, uint8_t effect, uint8_t red, uint8_t green, uint8_t blue,
                         uint8_t align, uint8_t speed, uint8_t scale);
  void request_send_image(const std::vector<uint8_t> &image);
  void request_send_program(std::string hex);
  void request_set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows,
                              bool clear_windows = false);
  void request_set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                            const std::vector<std::pair<uint16_t, uint16_t>> &windows);
  void request_set_date(uint32_t days_since_epoch);
  void request_read_status();

  // ---------- accessors ----------
  uint16_t width() const { return this->width_; }
  uint16_t height() const { return this->height_; }
  uint8_t device_addr() const { return this->device_addr_; }
  void set_device_addr(uint8_t addr) { this->device_addr_ = addr; }
  bool connected() const { return this->connected_; }
  /// The brightness level the panel has (0xFF while it is unknown).
  uint8_t panel_level() const { return this->panel_level_; }
  void set_status_sensor(text_sensor::TextSensor *sensor) { this->status_sensor_ = sensor; }
  void set_error_sensor(text_sensor::TextSensor *sensor) { this->error_sensor_ = sensor; }
  void set_number(number::Number *number) { this->number_ = number; }
  void set_select(TFLedBrightnessSelect *select) { this->select_ = select; }
  void set_message_text(TFLedMessageText *text) { this->message_text_ = text; }
  void set_light(TFLedLight *light) { this->light_ = light; }
  /// Tell Home Assistant what the panel is actually doing.
  void publish_brightness(uint8_t level);
  void publish_status(const TFLedStatus &status);
  void publish_error(const std::string &message);
#ifdef USE_TIME
  /// The clock the date of the panel is taken from (optional).
  void set_time_id(time::RealTimeClock *tc) { this->time_id_ = tc; }
#endif

 protected:
  // ---------- the serial link ----------
  bool send_and_wait(const std::vector<uint8_t> &packet, std::vector<uint8_t> *reply, uint32_t timeout_ms);
  bool poll_reply(uint8_t *status, std::vector<uint8_t> *payload);
  void drain_rx(uint32_t drain_ms);
  uint8_t next_counter();
  uint8_t random_bl(uint8_t mask);
  bool ping_sync();

  // ---------- the operation state machine ----------
  // One step of a longer operation.  Every step is one frame on the wire.
  enum class Op : uint8_t { PING, DEVBLOCK, HANDSHAKE, BEGIN, DATA, END, WRITE_BLOCK, WRITE_SLEEP, WRITE_DATE };

  struct OpStep {
    Op op;
    uint8_t a1 = 0;
    uint8_t a2 = 0;
    int16_t addr = -1;    // -1: the address of the panel
    uint32_t timeout_ms = 1000;
    uint32_t gap_ms = 0;  // wait this long after the previous reply
    bool check_model = false;
  };

  // The message that is waiting to be rendered and uploaded.
  struct PendingText {
    std::string text;
    uint8_t effect = TFLED_EFFECT_STAY;
    uint8_t red = 255;
    uint8_t green = 0;
    uint8_t blue = 0;
    uint8_t align = TFLED_ALIGN_CENTER;
    uint8_t speed = 1;
    uint8_t scale = 0;
  };

  void process_step();
  void send_step(const OpStep &step);
  void handle_reply(const OpStep &step, uint8_t status, const std::vector<uint8_t> &payload);
  void step_failed(const OpStep &step, const char *reason);
  void operation_failed(const std::string &reason);
  void operation_done();
  void start_ping_operation();
  void build_upload_steps();
  void build_brightness_steps();
  bool render_pending_text();
  void build_upload_payloads();
  int build_brightness_block();
  void build_schedule_payload();
  void build_date_payload();
  bool parse_program(const std::string &hex, std::vector<uint8_t> *image, std::string *error);
  bool check_heap(size_t needed);
  uint32_t hash_pending_text() const;
  void do_send_text(const PendingText &text);
  void do_send_program(const std::string &hex);
  void do_set_brightness(uint8_t value, int mode, const std::vector<TFLedWindow> &windows, bool clear_windows);
  void do_set_schedule(uint8_t state, uint8_t mode, uint16_t start_min, uint16_t end_min,
                       const std::vector<std::pair<uint16_t, uint16_t>> &windows);
  void do_set_date(uint32_t days);
  void do_read_status();

  // ---------- the request queue ----------
  void enqueue(TFLedJobKind kind, std::function<void()> job);
  void process_jobs();

  uint8_t counter_ = 5;    // the first frame uses counter 6
  uint8_t device_addr_ = 1;
  uint16_t device_word_ = 0;
  uint16_t width_ = 0;
  uint16_t height_ = 0;
  uint16_t model_ = 0;
  std::string firmware_;
  bool connected_ = false;
  uint8_t panel_level_ = 0xFF;  // the level the panel has, 0xFF while it is unknown
  uint32_t busy_start_ = 0;      // the panel needs a moment after a brightness write
  uint32_t busy_ms_ = 0;

  // the state machine
  std::vector<OpStep> steps_;
  size_t step_index_ = 0;
  uint8_t step_attempt_ = 0;
  bool rx_waiting_ = false;
  bool tx_pending_ = false;  // a frame was sent and not answered yet
  uint32_t rx_start_ = 0;
  uint32_t rx_timeout_ = 0;
  uint32_t gap_until_ = 0;
  std::vector<uint8_t> rx_buf_;
  size_t rx_scan_ = 0;

  // the operation that is running
  std::vector<uint8_t> upload_image_;
  uint32_t upload_offset_ = 0;
  uint32_t upload_chunk_ = 128;
  uint32_t upload_chunk_sent_ = 0;
  uint8_t upload_retries_ = 0;
  bool upload_failed_ = false;
  bool op_render_text_ = false;
  bool op_upload_ = false;
  bool op_brightness_ = false;
  bool op_publish_status_ = false;
  bool op_ping_only_ = false;
  bool op_is_date_ = false;
  std::vector<uint8_t> begin_payload_;
  std::vector<uint8_t> end_payload_;
  std::vector<uint8_t> device_block_;
  std::vector<uint8_t> sleep_payload_;
  std::vector<uint8_t> date_payload_;
  PendingText pending_text_;
  std::string pending_message_;
  uint8_t pending_schedule_state_ = 0;
  uint8_t pending_schedule_mode_ = 1;
  uint16_t pending_schedule_start_ = 0;
  uint16_t pending_schedule_end_ = 0;
  std::vector<std::pair<uint16_t, uint16_t>> pending_schedule_windows_;
  uint32_t pending_date_ = 0;
  std::string last_message_;
  uint32_t pending_hash_ = 0;
  uint8_t pending_level_ = 0;
  int pending_mode_ = -1;
  std::vector<TFLedWindow> pending_windows_;
  bool pending_clear_windows_ = false;

  // the panel stores a program in its flash, so uploads are rare and never the same twice
  uint32_t last_upload_hash_ = 0;
  uint32_t last_upload_ms_ = 0;
  bool has_uploaded_ = false;
  bool rate_limit_logged_{false};  // the delay of an upload was reported once

  // the queue
  struct Job {
    TFLedJobKind kind;
    std::function<void()> fn;
  };
  std::deque<Job> jobs_;

  std::string last_error_;  // the last error, for the error sensor
  text_sensor::TextSensor *status_sensor_{nullptr};
  text_sensor::TextSensor *error_sensor_{nullptr};
  number::Number *number_{nullptr};
  TFLedBrightnessSelect *select_{nullptr};
  TFLedMessageText *message_text_{nullptr};
  TFLedLight *light_{nullptr};
  // The date of the panel.  The values exist without a clock too, so the code around them
  // does not have to be guarded.
  int32_t last_date_days_ = -1;
  bool date_pending_{false};      // a date write is on the way
  bool date_retry_{false};        // the last date write did not work
  uint32_t date_fail_ms_{0};      // when it did not work
#ifdef USE_TIME
  time::RealTimeClock *time_id_{nullptr};
#endif
};

// ---------- helpers shared by the actions ----------

// "360:1080:15,1080:1440:3" -> brightness windows; "360:1080" -> start/end pairs.
std::vector<TFLedWindow> tfled_parse_windows(const std::string &text);
std::vector<std::pair<uint16_t, uint16_t>> tfled_parse_pairs(const std::string &text);
// "2026-12-09" -> days since 1970-01-01, -1 when the string cannot be read.
int32_t tfled_parse_date(const std::string &text);
// "255,0,0" -> the three colour channels.
void tfled_parse_color(const std::string &text, uint8_t &red, uint8_t &green, uint8_t &blue);
// The days since 1970-01-01 of a date (Howard Hinnant's algorithm).
int32_t tfled_days_from_civil(int year, int month, int day);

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
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    const std::string text = this->text_.value(x...);
    uint8_t red = 255, green = 0, blue = 0;
    tfled_parse_color(this->color_.value_or(x..., std::string("255,0,0")), red, green, blue);
    const uint8_t effect = this->effect_;
    const uint8_t align = this->align_;
    const uint8_t speed = this->speed_.value_or(x..., 1);
    const uint8_t scale = this->scale_.value_or(x..., 0);
    parent->request_send_text(text, effect, red, green, blue, align, speed, scale);
  }

 protected:
  uint8_t effect_{TFLED_EFFECT_STAY};
  uint8_t align_{TFLED_ALIGN_CENTER};
};

template<typename... Ts> class TFLedSendImageAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  TEMPLATABLE_BYTES(image)

  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    const auto image = this->image_.value(x...);
    parent->request_send_image(image);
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
    parent->request_send_program(std::move(hex));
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
    if (value > 15)
      value = 15;  // the panel's scale is 0..15
    const int mode = this->mode_.value_or(x..., -1);
    const std::string windows = this->windows_.value_or(x..., std::string());
    const bool clear_windows = this->clear_windows_;
    parent->request_set_brightness(value, mode, tfled_parse_windows(windows), clear_windows);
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
    const uint8_t value = this->value_.value(x...);
    parent->request_set_brightness(value, -1, {}, false);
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
    const uint8_t state = this->state_.value(x...);
    const uint8_t mode = this->mode_.value_or(x..., 1);
    const uint16_t start_min = this->start_min_.value_or(x..., 0);
    const uint16_t end_min = this->end_min_.value_or(x..., 0);
    const std::string windows = this->windows_.value_or(x..., std::string());
    parent->request_set_schedule(state, mode, start_min, end_min, tfled_parse_pairs(windows));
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
    const std::string date = this->date_.value_or(x..., std::string());
    const uint32_t days = this->days_.value_or(x..., 0);
    if (!date.empty()) {
      const int32_t parsed = tfled_parse_date(date);
      if (parsed < 0) {
        ESP_LOGW("tfled", "'%s' is not a date, the date of the panel was not changed", date.c_str());
        return;
      }
      parent->request_set_date((uint32_t) parsed);
      return;
    }
    if (days == 0) {
      ESP_LOGW("tfled", "neither days nor a date were given, the date of the panel was not changed");
      return;
    }
    parent->request_set_date(days);
  }
};

template<typename... Ts> class TFLedGetStatusAction : public Action<Ts...>, public Parented<TFLedComponent> {
 public:
  void play(const Ts &...x) override {
    auto parent = this->parent_;
    if (parent == nullptr)
      return;
    parent->request_read_status();
  }
};

// ---------- light platform ----------

class TFLedLight : public light::LightOutput, public Component, public Parented<TFLedComponent> {
 public:
  light::LightTraits get_traits() override;
  void write_state(light::LightState *state) override;
  void setup_state(light::LightState *state) override;

  /// Show the level the panel has (the panel is the truth, the light only follows it).
  void sync_state(uint8_t level);

  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent != nullptr)
      parent->set_light(this);
  }

 protected:
  light::LightState *state_{nullptr};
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
//
// The same platform twice: once for the state of the panel and once for the last error.

class TFLedStatusSensor : public text_sensor::TextSensor, public Component, public Parented<TFLedComponent> {
 public:
  /// Show the last error instead of the state of the panel.
  void set_error(bool error) { this->error_ = error; }

  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent == nullptr)
      return;
    if (this->error_)
      parent->set_error_sensor(this);
    else
      parent->set_status_sensor(this);
  }
  void dump_config() override;

 protected:
  bool error_{false};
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
  void set_parent(TFLedComponent *parent) {
    Parented<TFLedComponent>::set_parent(parent);
    if (parent != nullptr)
      parent->set_message_text(this);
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
