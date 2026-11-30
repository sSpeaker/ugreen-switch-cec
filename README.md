# ugreen-switch-cec

HDMI-CEC for the **UGREEN CM624** (3 in / 1 out HDMI 2.1 switch, ITE IT6636FN + Zbit ZB32L003F8 host MCU), which
ships without CEC support. After the mod the switch behaves like a proper CEC switch:

- turn a source on (PS5 controller, Shield remote) and the switch selects its input
- pick a device on the TV (Samsung: long-press OK on the source, Anynet+ device list) and the switch follows
- the TV sees every device behind the switch, not just the active one
- optional: put a device to standby some time after the switch leaves its input (e.g. the PS5)
- web UI, REST API, Home Assistant webhook events, live CEC + IR log, raw CEC send, IR remote actions
- firmware updates over Wi-Fi for both MCUs, stock firmware restorable

## How it works

| part | role |
|---|---|
| hardware mod | pin 13 (CEC) of all four HDMI connectors tied into one bus, see [docs/wiring.md](docs/wiring.md) |
| **ZB32L003** (switch MCU) | replacement firmware [`zb32fw/`](zb32fw): does everything the stock firmware did (button, remote, LEDs, IT6636 input select over I2C, last input kept in flash) **plus all CEC logic** on PD4 and a text command interface on its UART |
| **ESP32-C3** (added) | [`src/bridge.cpp`](src/bridge.cpp): Wi-Fi, web UI, REST API, live CEC/IR logger, raw CEC send, IR actions, HA webhook, OTA for itself and SWD programming of the ZB32 |

The IT6636 does the actual HDMI work on its own firmware; the ZB32 only tells it which input to use
(I2C 0x58, reg 0x10 = 2 - input, then reg 0xFD = 0x04). Reverse-engineering notes: [docs/stock-firmware.md](docs/stock-firmware.md).

### CEC behaviour (zb32fw)

- The switch has no logical address; it listens to everything and sends as "unregistered" (F).
- Its own physical address (e.g. `3.1.0.0` behind a soundbar on TV HDMI 3) is learned once from two devices behind it.
  Connector N has path `base + (4 - N)` in the next digit: the IT6636 numbers its inputs in reverse.
- `<Active Source>`, `<Set Stream Path>`, `<Routing Change>`, `<Routing Information>` to a path behind the switch select
  that input.
- A `<Set Stream Path>` to the switch itself (the TV's "External device" entry) is answered with `<Routing Information>`
  of the active input, and the device there is woken if it sleeps.
- Standby list: devices named there get `<Standby>` N seconds after the switch leaves their input; chosen again while
  going down, they are woken once they report `<Inactive Source>` (via `<Set Stream Path>`, the only wake-up a PS5 accepts).
- A device re-plugged into an *inactive* input keeps its old physical address until that input is selected once
  (the IT6636 serves EDID/HPD to the active input only).

## Firmware files ([`firmware/`](firmware))

| file | what | how |
|---|---|---|
| `esp32c3-bridge-2.2-full.bin` | ESP32-C3, complete flash image | first install over USB: `esptool.py --chip esp32c3 write_flash 0x0 esp32c3-bridge-2.2-full.bin` |
| `esp32c3-bridge-2.2-ota.bin` | ESP32-C3 application | web UI -> System -> ESP firmware, or `curl -F file=@... http://ugreen-switch.local/api/update/esp` |
| `zb32fw-0.4.bin` | ZB32L003 replacement firmware | web UI -> System -> ZB32 firmware (programs over SWD, only changed sectors, verified) |
| `stock/ugreen-cm624-zb32l003-stock-v2.0.0.bin` | original UGREEN firmware, full 64 KB flash (FW V2.0.0, build 2025-09-03; the flash is not read-protected) | same ZB32 upload restores the stock switch |

## Setup

1. Do the wiring ([docs/wiring.md](docs/wiring.md)).
2. Flash the ESP over USB (full image above, or `pio run -e bridge -t upload`).
3. The ESP opens an access point `ugreen-switch-XXXX` with a setup page (http://192.168.4.1/): System -> Wi-Fi.
   Credentials stay in the ESP. Afterwards the UI is at `http://ugreen-switch.local/` (or the IP from your router).
4. System -> ZB32 firmware: upload `zb32fw-0.4.bin`.
5. Settings: the switch address is learned by itself; put devices on the standby list if you want.

Build from source: `pio run -e bridge` (ESP), `cd zb32fw && pio run` (ZB32; bare metal, `ststm32` toolchain with an own
linker script). `pio run -e probe` is the bring-up/debug firmware (USB console: UART sniffer with autobaud, SWD dump,
CEC/IR sniffers, `tools/esp.py dump` for the flash dump).

## Web UI

Inputs (with device names and signal), status, CEC devices; CEC tab with a live CEC + IR log (filters per type and
text, pause) and a raw frame sender; Settings (automation, standby list and delay, power-up input, LEDs, front remote,
TV routing answers, auto-switch on new signal, IR actions with learn, Home Assistant webhook, input labels, switch
address); System (firmware updates, device name, password, Wi-Fi, restart). Optional HTTP Basic password (user
`admin`), cleared over USB with `webpass`.

## API

| method | path | what |
|---|---|---|
| GET | `/api/status` | input, inputs (name, label, device, signal, active), active source, TV state, config, versions |
| POST | `/api/input` `n=1..3` | select input |
| GET | `/api/devices` | CEC devices (logical/physical address, name, vendor, power, input) |
| POST | `/api/config` `auto= delay= sleep= base= boot= leds= ir= route= autosig=` | switching options (stored in the ZB32) |
| POST | `/api/settings` `name= password= l1= l2= l3=` | device name (restarts), web password, input labels |
| POST | `/api/cec/send` `frame=F4:36` | send a raw CEC frame |
| GET | `/api/cec/log?n=100` | last frames |
| GET | `/api/ir/last`, `/api/ir/log` | IR sniffer (IRremoteESP8266, ~100 protocols; unknown codes as raw timings) |
| GET/POST | `/api/ir/actions` `rules=` | IR actions: one per line, tab separated `name proto value action arg repeat`; actions `input N`, `next`, `cec <hex>`, `zb <command>`, `hook <event>` |
| POST | `/api/ha` `url= events=0\|1 irall=0\|1 test=1` | Home Assistant webhook |
| WS | `/ws` | live JSON: CEC frames, IR codes, events |
| POST | `/api/zb32/command` `cmd=` | raw ZB32 command |
| POST | `/api/update/esp`, `/api/update/zb32` | firmware upload (multipart field `file`) |
| POST | `/api/zb32/reset`, `/api/reboot`, `/api/wifi` `ssid= pass=` | maintenance |

ZB32 UART commands (115200 8N1): `port 1-3`, `next`, `status`, `ver`, `cfg`, `devs`, `set auto|leds|ir|route|autosig 0|1`,
`set boot 0-3` (0 = last used), `set delay N`, `set sleep NAME,NAME`, `set base a.b.c.d|clear`, `cectx F4:36`,
`dbg 0|1`, `i2c r REG`, `i2c w REG VAL`. Events: `port=N src=...`, `switched N`, `signal ...`, `cec select|standby|wake|tx ...`.

## Home Assistant

Events are pushed to a webhook trigger (no token): set the URL in Settings -> Home Assistant, e.g.
`http://homeassistant.local:8123/api/webhook/ugreen_switch`. Payloads: `{"event":"input","input":2}`,
`{"event":"active_source","name":"PlayStation 5","la":4,"path":"3.1.2.0"}`, `{"event":"tv","state":"on|standby"}`,
`{"event":"ir_action","name":...,"action":...,"arg":...}`, `{"event":"ir","proto":...,"value":...}` (if enabled),
`{"event":"test"}`.

```yaml
# automation
triggers:
  - trigger: webhook
    webhook_id: ugreen_switch
    allowed_methods: [POST]
    local_only: true
actions:
  - choose:
      - conditions: "{{ trigger.json.event == 'ir_action' and trigger.json.name == 'Soundbar Info' }}"
        sequence: []
```

State and commands over REST:

```yaml
rest:
  - resource: http://ugreen-switch.local/api/status
    scan_interval: 5
    sensor:
      - name: HDMI switch input
        value_template: "{{ value_json.input }}"
      - name: HDMI switch active source
        value_template: "{{ value_json.active.name if value_json.active else 'none' }}"
rest_command:
  hdmi_switch_input:
    url: http://ugreen-switch.local/api/input
    method: post
    content_type: application/x-www-form-urlencoded
    payload: "n={{ n }}"
  hdmi_cec_send:
    url: http://ugreen-switch.local/api/cec/send
    method: post
    content_type: application/x-www-form-urlencoded
    payload: "frame={{ frame }}"
```

## Tools

- `tools/espd.py`: keeps the ESP's USB serial open (opening it resets the C3), logs to `logs/esp.log`, takes commands
  (`espd.py send <cmd>`; `touch logs/pause` frees the port for flashing)
- `tools/wslog.py [host]`: follows `/ws` over the network into `logs/net.log`
- `tools/zb32flash.py image.bin [--run]`: program the ZB32 through the probe firmware over USB
- `tools/esp.py`: one-shot commands and the CRC-checked flash dump for the probe firmware

## Findings worth knowing

- Stock UART (115200) is output only: banner, `key_next`, `Switch reg Done.`, `s_channel_change = 0，Switch Done.`.
- Remote: NEC address 0x80, commands 0x02 / 0x04 / 0x06 = input 1 / 2 / 3, 0x08 = next.
- IT6636 reg 0x11 is a source-signal mask (bit 2 = input 1, bit 1 = input 2, bit 0 = input 3).
- Samsung TVs list everything behind a soundbar as one source ("External device over soundbar"); the individual CEC
  devices are in the Anynet+ submenu (long-press OK on that source).
- The PS5 goes to rest on `F4:36` (takes tens of seconds) and only wakes on `<Set Stream Path>` to its address.
- Samsung soundbar remotes stretch "0" spaces to ~550 us on held keys; IR timing tolerance is 35 %.
