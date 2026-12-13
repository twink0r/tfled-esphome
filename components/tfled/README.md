# tfled — ESPHome component for PowerLed TF-M3U / TF-M6UR LED sign controllers

Serial protocol reverse-engineered from `PowerLed.exe` and **verified on the panel** with the
Python tool of the same repo (`tfled/protocol.py`, `tfled/device.py`, `tfled/config.py`).
Works over UART at 57600 8N1.

The component covers the same commands as the Python CLI and the desktop app:

| service | command | what it does |
|---------|---------|--------------|
| `tfled.send_text` | 0x14/0x13/0x15 | renders text with the built-in 8x8 font and replaces the stored program |
| `tfled.send_image` | 0x14/0x13/0x15 | uploads a device program image (hex string) |
| `tfled.send_program` | 0x14/0x13/0x15 | uploads a device program image given as a hex string (runtime, nothing compiled in) |
| `tfled.set_brightness` | 0x20 (mask 2) | rewrites the device block with a new level |
| `tfled.set_schedule` | 0x24 | the 24-byte sleepcfg block (power on/off windows) |
| `tfled.set_date` | 0x25 | the controller date (days since 1970-01-01) |
| `tfled.get_status` | 0x21 | reads the device block and publishes it to the status sensor |

Plus a `light` platform (brightness), a `text_sensor` platform (the decoded device block), a
`number` platform (the brightness level 0..15) and a `select` platform (the same as a
dropdown: the option list is read as "level by position", so the first option is level 0).

## Files

| file | purpose |
|------|---------|
| `__init__.py` | the component, the services |
| `light/__init__.py` | the light platform |
| `number/__init__.py` | the brightness number (0..15) |
| `select/__init__.py` | the brightness dropdown (the option list is read as "level by position") |
| `text_sensor/__init__.py` | the status text sensor |
| `tfled.h` / `tfled.cpp` | the component, the actions, the light, the sensor |
| `tfled_image.h` / `tfled_image.cpp` | the program-image builder (no ESPHome dependency) |
| `tfled_font.h` | the 8x8 bitmap font (public domain, IBM VGA font) |

## Install

Copy this directory into your ESPHome config's `esphome/components/` folder:

```
esphome/
  components/
    tfled/
      __init__.py
      light/__init__.py
      text_sensor/__init__.py
      tfled.h
      tfled.cpp
      tfled_image.h
      tfled_image.cpp
      tfled_font.h
```

or install it from GitHub (the component lives in its own repository):

```yaml
external_components:
  - source:
      type: git
      url: https://github.com/twink0r/tfled-esphome
    components: [tfled]
```

## YAML example

```yaml
esphome:
  name: led-sign

esp32:
  board: esp32dev

external_components:
  - source:
      type: local
      path: /path/to/LED/esphome/components
    components: [tfled]

uart:
  id: my_uart
  tx_pin: GPIO26   # to the sign's RX
  rx_pin: GPIO25   # from the sign's TX
  baud_rate: 57600

tfled:
  id: sign
  address: 1
  update_interval: 60s

light:
  - platform: tfled
    id: sign_light
    name: "LED Sign"
    tfled_id: sign

text_sensor:
  - platform: tfled
    id: sign_status
    name: "LED Sign Status"
    tfled_id: sign

button:
  - platform: template
    name: "Hello"
    on_press:
      - tfled.send_text:
          text: "HELLO"
          effect: scroll-left
          color: "255,0,0"
          speed: 10
          tfled_id: sign
```

## Service options

`tfled.send_text`

| option | default | meaning |
|--------|---------|---------|
| `text` | required | the message |
| `effect` | `stay` | `stay`, `scroll-left`, `left`, `scroll-right`, `right`, `up`, `down` |
| `color` | `255,0,0` | the three colour channels, `r,g,b` |
| `align` | `center` | `left`, `center`, `right` |
| `speed` | `1` | the scroll speed of the device (bigger is slower) |
| `size` | `0` | the font scale, `0` = as large as fits the panel |

`tfled.set_brightness`: `value` (0..255), `mode` (-1 keeps the stored mode), `windows`
(`"360:1080:15,1080:1440:3"`, minutes since midnight).

`tfled.set_schedule`: `state` (0/1), `mode` (1 = manual, 2 = timed), `start_min`, `end_min`,
`windows` (`"480:1080,1200:1300"`).

`tfled.set_date`: `days` (days since 1970-01-01) or `date` (`"2026-12-09"`).

`tfled.send_image`: `image`, the device program image as a hex string (the format
`tfled/image.py` writes, not a PNG).

`tfled.send_program`: `image`, the same program image as a hex string. It exists so the
program can arrive at runtime: the YAML below exposes it as the API service
`send_program`, and the host pushes any program to the board with
`tfled push FILE --host led-panel.local` (see the repo README).

All services queue their work: the call returns at once and the transfer runs in the background,
so the ESPHome main loop keeps running.

## Text rendering

The component has no font file: it renders the text with the public-domain 8x8 IBM VGA font
(`tfled_font.h`), scaled by an integer factor, and cuts the result to the ink bounding box. The
program image is built exactly like `tfled/image.py` does (file header, program header, one text
item, three plane-major bit planes), so the output is byte for byte the same as the Python
tool's — `tests/test_esphome_component.py` checks that.

## A small network API for the desktop app

The panel can also be driven over the network. **No custom server code is needed** — every
endpoint is a plain ESPHome entity, so the ESP32 keeps its stock `web_server`:

| endpoint | does |
|----------|------|
| `GET /text_sensor/sign_status` | the decoded device block (JSON) |
| `POST /text/sign_message/set?value=HELLO` | show a message on the panel |
| `POST /number/sign_brightness/set?value=15` | set the brightness level |
| `POST /button/sign_refresh/press` | read the device block again |

```yaml
web_server:
  port: 8123
  version: 3

mdns:
  services:
    - service: _tfled          # the device shows up as _tfled._tcp.local
      protocol: _tcp
      port: 8123
      txt:
        api: "1"
        model: "0x9006"

text:
  - platform: template
    id: sign_message
    name: "LED Sign Message"
    mode: text
    optimistic: true
    set_action:
      - tfled.send_text:
          text: !lambda "return x;"
          effect: scroll-left
          color: "255,0,0"
          speed: 10
          tfled_id: sign

number:
  - platform: template
    id: sign_brightness
    name: "LED Sign Brightness"
    min_value: 0
    max_value: 255
    step: 1
    set_action:
      - tfled.set_brightness:
          value: !lambda "return (int) x;"
          tfled_id: sign
```

More endpoints can be added the same way: a `text` entity for the date, one `number` entity
per schedule window, a `button` for "clear the screen".


## Notes and limits

- The panel replaces its stored program with every upload; there is no read-back.
- The device has no time-of-day command: only the date can be set.
- The XML config upload (cmd 0x20 with an XML payload) is rejected by this model (status 5);
  brightness therefore goes through the device block.
- The brightness level range (0..255) and the brightness windows are not verified on hardware.
- The colour belongs to the text program, so the light platform only carries the brightness.

## License

Reverse-engineered for interoperability. Use at your own risk.
