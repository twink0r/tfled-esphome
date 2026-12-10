# tfled-esphome

ESPHome external component for the PowerLed **TF-M3U / TF-M6UR** LED sign controllers (RS232, DB9).

The wire protocol was reverse engineered from `PowerLed.exe` and verified on the panel with the
Python tool of the [tfled](https://github.com/twink0r/tfled) project: model word `0x9006`, fw
`0.7.6`, 128x32, UART 57600 8N1.

## Install

```yaml
external_components:
  - source:
      type: git
      url: https://github.com/twink0r/tfled-esphome
    components: [tfled]
```

## Use

```yaml
uart:
  id: sign_uart
  tx_pin: GPIO17     # to the sign's RX (DB9 pin 3)
  rx_pin: GPIO16     # from the sign's TX (DB9 pin 2)
  baud_rate: 57600

tfled:
  id: sign
  address: 1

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
```

Services (all of them queue the work, so the call returns at once):

| service | options |
|---------|---------|
| `tfled.send_text` | `text`, `effect` (`stay`, `scroll-left`, `left`, `scroll-right`, `right`, `up`, `down`), `color` (`"r,g,b"`), `align` (`left`, `center`, `right`), `speed`, `size` |
| `tfled.send_image` | `image` (a device program image as a hex string) |
| `tfled.set_brightness` | `value` (0..255), `mode`, `windows` (`"360:1080:15"`) |
| `tfled.set_schedule` | `state`, `mode` (1 = manual, 2 = timed), `start_min`, `end_min`, `windows` (`"480:1080"`) |
| `tfled.set_date` | `days` or `date` (`"2026-12-09"`) |
| `tfled.get_status` | none — publishes the decoded device block to the status sensor |

```yaml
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

A full example firmware: [`example/led-sign.yaml`](example/led-sign.yaml).

## What it does

| command | use |
|---------|-----|
| `0x12` | ping / info (model, firmware) |
| `0x21` | read the 0x70-byte device block (size, word, network, schedule, brightness) |
| `0xC1` | handshake |
| `0x14`/`0x13`/`0x15` | program upload in 128-byte chunks |
| `0x20` (mask 2) | brightness: the device block is read, patched and written back |
| `0x24` | power schedule (24-byte sleepcfg block) |
| `0x25` | controller date (days since 1970-01-01) |

The text is rendered with the public-domain 8x8 IBM VGA font (`components/tfled/tfled_font.h`),
scaled by an integer factor; the program image is built exactly like the Python tool does, so
both produce the same bytes (checked by `tests/`).

## Notes and limits

- The panel replaces its stored program with every upload; there is no read-back.
- The device has no time-of-day command, only the date can be set.
- The XML config upload (cmd `0x20` with an XML payload) is rejected by this model (status 5),
  so brightness goes through the device block.
- The brightness range (0..255) and the brightness windows are not verified on hardware.
- The colour belongs to the text program, so the light platform only carries the brightness.
- The ESP32 path itself was built and validated, but not yet run against a panel.

## Development

```bash
uv venv && uv pip install -e . pytest
pytest
```

The test compiles the C++ image builder natively and compares its output byte by byte with a
Python reference that reads the same font table.

## License

MIT, see [LICENSE](LICENSE). The protocol was reverse engineered for interoperability; use it at
your own risk.
