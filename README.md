# ESPCUA: ESP32-P4 IP-KVM & CUA-Driver Host Adapter

An open-source, high-performance IP-KVM solution built for the **Waveshare ESP32-P4-Nano-WiFi6-DB** development board paired with the **Geekworm C790 (Toshiba TC358743XBG)** HDMI-to-CSI bridge module. This system enables AI models, computer-use agents (such as Anthropic CUA / CUA-Driver), and remote administrators to observe and operate physical computers at bare-metal level—from UEFI/BIOS setup through the operating system desktop.

---

## Architecture Overview

```
                      +-------------------------------------------------------+
                      |                   TARGET COMPUTER                     |
                      |                                                       |
                      |  [ HDMI Output ]    [ USB Port ]    [ Front Panel ]   |
                      +-------+------------------+-----------------+----------+
                              |                  |                 |
                              | HDMI Cable       | USB Data Cable  | Optocoupler
                              | (Video Stream)   | (HID Keyboard   | Isolation
                              |                  |  & Mouse)       | (PWR/RST/LEDs)
                              v                  v                 v
                      +-------+------------------+-----------------+----------+
                      | C790 HDMI-CSI Bridge     |                 |          |
                      | (TC358743XBG @ 0x0F)     |                 |          |
                      +-------+------------------+                 |          |
                              | 15-pin FPC (2-lane MIPI-CSI)       |          |
                              v                                    v          |
+---------------------+--------------------------------------------+----------+
|                     |             WAVESHARE ESP32-P4-NANO                   |
|                     |                                                       |
|   CONTROLLER /      |   * Dual-Core RISC-V @ 400 MHz + 32MB PSRAM           |
|   LLM AGENT         |   * 2-lane MIPI CSI Receiver (esp_driver_cam)         |
|                     |   * Hardware Baseline JPEG Encoder (esp_driver_jpeg)  |
|  [ CUA-Driver ]     |   * TinyUSB Composite HID (Interface 0 & 1)           |
|  [ Python SDK ]     |   * ATX Power State Machine & S3 Sleep Detector       |
|  [ Web Browser ]    |   * HTTP REST & Multipart MJPEG Server (port 80)     |
+---------^-----------+-------------------------------------------------------+
          |
          | HTTP REST & MJPEG Stream (WiFi 6 / Ethernet)
          +-------------------------------------------------------------------+
```

---

## Hardware Pinout & Wiring

### 1. C790 to ESP32-P4-Nano (15-pin 1.0mm FPC Ribbon Cable)
The Geekworm C790 module connects directly to the 15-pin FPC camera port on the Waveshare ESP32-P4-Nano via a standard pin-for-pin ribbon cable:

| FPC Pin | Signal | Description | ESP32-P4 Routing |
|:---:|:---|:---|:---|
| 1 | GND | Ground | Board GND |
| 2 | CSI_D0_N | MIPI CSI Data Lane 0 (Negative) | CSI_D0_N |
| 3 | CSI_D0_P | MIPI CSI Data Lane 0 (Positive) | CSI_D0_P |
| 4 | GND | Ground | Board GND |
| 5 | CSI_D1_N | MIPI CSI Data Lane 1 (Negative) | CSI_D1_N |
| 6 | CSI_D1_P | MIPI CSI Data Lane 1 (Positive) | CSI_D1_P |
| 7 | GND | Ground | Board GND |
| 8 | CSI_CLK_N | MIPI CSI Clock Lane (Negative) | CSI_CLK_N |
| 9 | CSI_CLK_P | MIPI CSI Clock Lane (Positive) | CSI_CLK_P |
| 10 | GND | Ground | Board GND |
| 11 | NC / GPIO 6 | Hardware Reset (optional) | GPIO 6 |
| 12 | NC | Unused | - |
| 13 | SCL | I2C Clock (TC358743 control) | **GPIO 8** |
| 14 | SDA | I2C Data (TC358743 control) | **GPIO 7** |
| 15 | 3V3 | Power Supply | 3.3V Power Rail |

### 2. Motherboard ATX Front Panel Header Pins
Motherboard front-panel pins must be connected via galvanic isolation circuits (e.g. PC817 / EL817 optocouplers):

| ATX Function | Target Header Pin | ESP32-P4 GPIO | Direction | Recommended Circuit |
|:---|:---|:---:|:---:|:---|
| **PWR_SW** | Power Switch (+ / -) | **GPIO 20** | Output (Active High) | Optocoupler (Collector -> PWR_BTN#, Emitter -> GND) |
| **RESET_SW** | Reset Switch (+ / -) | **GPIO 21** | Output (Active High) | Optocoupler (Collector -> RESET#, Emitter -> GND) |
| **PWR_LED** | Power LED (+ / -) | **GPIO 22** | Input | Optocoupler / Resistor divider (3.3V safe) |
| **HDD_LED** | HDD Activity LED | **GPIO 23** | Input | Optocoupler / Resistor divider (3.3V safe) |

> **USB Pin & Header Note**: On ESP32-P4, `GPIO 24/25` are dedicated to the internal USB-Serial-JTAG PHY and `GPIO 26/27` map to the secondary USB 1.1 Full-Speed OTG PHY, while the primary USB OTG 2.0 PHY (`port=1`) connects to the onboard USB-A port and its parallel breakout header pins (`D+`, `D-`, `GND` — recommended with a 3-wire USB-to-DuPont data cable leaving `+5V` disconnected). Keep ATX/expansion wiring on `GPIO 20–23` to avoid USB conflicts.

---

## Critical Electrical Precautions

1. **USB 5V VBUS Backfeed Prevention**:
   The ESP32-P4-Nano development board and the target PC motherboard both supply +5V on their USB ports. Connecting a standard USB-A to USB-A cable without modification can cause backfeeding damage to either power regulator. **Always use a data-only USB cable (red +5V wire cut) or insert a Schottky diode on the VBUS line.**
2. **ATX Galvanic Isolation**:
   Do not directly connect ESP32-P4 GPIOs to motherboard front panel pins. Motherboard front panels often operate with 5V or 3.3V standby pull-ups referenced to PC power ground. Use PC817 optocouplers with 330Ω input current-limiting resistors to protect both devices.
3. **MIPI-CSI Pixel Clock Ceiling (81 Mpixel/s)**:
   The 15-pin FPC connector supports 2 data lanes. In 2-lane mode, the TC358743 CSI transmitter throughput is physically bounded to ~81 Mpixel/s. The firmware's internal EDID caps advertised display modes to **1280x720 @ 60Hz** (74.25 MHz pixel clock) or **1920x1080 @ 30Hz** (74.25 MHz pixel clock). Outputting 1080p @ 60Hz (148.5 MHz) will overflow the CSI FIFO and result in video failure.

---

## Firmware Build and Flash Instructions

### Prerequisites
- ESP-IDF v5.3+ installed and activated:
  ```bash
  . $HOME/esp/esp-idf/export.sh
  ```

### Step-by-Step Compilation & Flashing
```bash
# 1. Navigate to the ESPCUA firmware directory
cd ESPCUA

# 2. Set target to ESP32-P4
idf.py set-target esp32p4

# 3. Configure local WiFi credentials (git-ignored)
cp sdkconfig.local.example sdkconfig.local
# Edit sdkconfig.local with your WiFi SSID and password (or run idf.py menuconfig)

# 4. Compile the firmware
idf.py build

# 5. Flash to ESP32-P4-Nano and open serial monitor
idf.py -p /dev/ttyUSB0 flash monitor
```

---

## Web Management Console (`http://<ESP32-P4-IP>/`)

Once the ESP32-P4 joins your network, open `http://<ESP32-P4-IP>/` in any modern desktop or mobile browser to launch the built-in **Web KVM Management Console**. The single-page console is embedded directly in firmware flash (`GET /`) with zero external CDN or font dependencies, so it operates completely offline on isolated LANs.

- **Live MJPEG Viewport & Snapshot Fallback**: Streams hardware-encoded video from `/api/v1/stream` with automatic snapshot fallback (`/api/v1/capture`), one-click stream reconnect, Fit / Actual-size (`1:1`) scaling toggle, and fullscreen view.
- **Pixel-Accurate Absolute Mouse Control**: Supports left, middle, right, and double-click, click-and-drag (`drag`), mouse wheel scrolling (`scroll`), and optional real-time cursor hover sync—automatically compensating for `object-fit: contain` letterbox/pillarbox margins against the detected HDMI resolution.
- **Keyboard Capture, BIOS Shortcuts & Text Paste**: Toggleable keyboard capture forwards keystrokes and modifier combinations (`Ctrl`, `Shift`, `Alt`, `Win/GUI`) directly to USB HID; includes a one-click shortcut bar (`Esc`, `Tab`, `Enter`, `Backspace`, `Del`, `F2 (BIOS)`, `F10`, `F11`, `F12 (Boot)`, `Win`, `Alt+F4`, `Ctrl+Alt+Del`) and a text paste/type box for bulk ASCII input with optional trailing `Enter`.
- **ATX Motherboard Power Controls**: Dedicated controls for Power On (`on`), Short Power Press (`click`), Force Shutdown 5s (`hold`, with confirmation), Hard Power Cycle (`cycle`, with confirmation), and Hardware Reset (`reset`).
- **Real-Time System, HDMI & CSI Telemetry**: Continuously monitors motherboard power state (`ON` / `OFF` / `SLEEP`), `PWR_LED` and `HDD_LED` indicators, motherboard uptime, HDMI `+5V` DDC presence, TMDS clock lock, video sync lock, HDMI/DVI signal mode, detected resolution, live stream FPS, captured/encoded/dropped frame counters, JPEG encode time, and ESP32-P4 uptime plus free internal/PSRAM heap.
- **Live Firmware Log Console**: Polls `GET /api/v1/logs?since=<seq>` incrementally to display real-time ESP-IDF boot and runtime logs alongside UI action events, with severity colorization (`ERROR` / `WARN` / `INFO`), level filtering (`ALL` / `WARN+ERR` / `UI`), auto-scroll, and clear controls.

---

## Host Python Adapter & Multi-Agent Skill (`espcua`)

> **For AI Agents (Antigravity / Claude Code / Codex / DeepSeek `dsh` / Cursor)**: Follow [AGENT_INSTALL.md](./AGENT_INSTALL.md) for zero-dependency, repo-local installation and verification instructions.

The `host/` directory (published standalone at [`chnzzh/espcua-driver`](https://github.com/chnzzh/espcua-driver)) contains the zero-dependency `espcua` Python package, `espcua-driver` CLI, `espcua-mcp` stdio MCP server, and multi-harness `SKILL.md`.

### Installation
```bash
cd ESPCUA/host
pip install -e .
```

### Python SDK Usage (CUA-Driver & LLMs)
```python
from espcua import ESPCUADriver, ESPCUAClient

# Connect to ESP32-P4 IP-KVM
driver = ESPCUADriver(host="192.168.1.100", port=80)

# 1. Capture current desktop state (returns image file and resolution)
state = driver.get_desktop_state(screenshot_out_file="/tmp/screen.jpg")
print(f"Screen resolution: {state['dimensions']['width']}x{state['dimensions']['height']}")
print(f"Power status: {state['power_state']}")

# 2. Pixel-grounded click via Absolute Pointer (no cursor drift!)
driver.click(x=960, y=540, button="left")

# 3. Type credentials or terminal commands
driver.type_text("ls -la\n", delay_ms=10)

# 4. Inject hotkey combination
driver.hotkey(["ctrl", "alt", "delete"])

# 5. Motherboard Power Control
driver.power("on")      # Power on if off
driver.power("click")   # Short 500ms ACPI pulse
driver.power("hold")    # 5000ms forced hard shutdown
driver.power("cycle")   # Hard power cycle (5s hold -> 3s wait -> 500ms click)

# 6. Batch step execution (CUA-Driver run_steps format)
steps = [
    {"tool": "move_cursor", "args": {"x": 200, "y": 150}},
    {"tool": "click", "args": {"x": 200, "y": 150}},
    {"tool": "type_text", "args": {"text": "sudo reboot\n"}},
]
driver.run_steps(steps)

# 7. Fetch incremental firmware logs via low-level REST client
client = ESPCUAClient(host="192.168.1.100", port=80)
logs = client.get_logs(since=0)
for entry in logs["logs"]:
    print(f"[{entry['seq']}] ({entry['ts_ms']} ms) {entry['line']}")
# Poll only newer entries on subsequent calls
next_logs = client.get_logs(since=logs["next_seq"])
```

### CLI Tool (`espcua-driver`)
```bash
# Capture screenshot to file
espcua-driver --host 192.168.1.100 screenshot -o screen.jpg

# Click specific screen pixel coordinate
espcua-driver --host 192.168.1.100 click 960 540 --button left

# Move cursor
espcua-driver --host 192.168.1.100 move 500 300

# Type text into target console
espcua-driver --host 192.168.1.100 type "uname -a\n"

# Send hotkey combo
espcua-driver --host 192.168.1.100 hotkey ctrl alt delete

# ATX Motherboard control
espcua-driver --host 192.168.1.100 power on
espcua-driver --host 192.168.1.100 power status
espcua-driver --host 192.168.1.100 power cycle

# Batch execution via JSON steps
espcua-driver --host 192.168.1.100 run-steps '[{"tool":"click","args":{"x":100,"y":200}},{"tool":"type_text","args":{"text":"admin\n"}}]'
```

---

## REST API Reference

Base URL: `http://<ESP32-P4-IP>`

### 1. Capture JPEG Snapshot
- **Endpoint**: `GET /api/v1/capture` (optional query: `?quality=15..95`)
- **Behavior**: Without `quality`, returns the latest stream frame zero-copy at the current stream quality. With `?quality=Q` (`1..100`, clamped to hardware range `15..95`), performs a one-shot hardware JPEG encode of a fresh raw frame at `Q` without altering the ongoing `/api/v1/stream` quality.
- **Response**: Binary JPEG (`image/jpeg`)
- **Headers**:
  - `X-Video-Width`: Width in pixels (e.g. `1280` or `1920`)
  - `X-Video-Height`: Height in lines (e.g. `720` or `1080`)
  - `X-Frame-Timestamp`: Timestamp in milliseconds
  - `X-JPEG-Quality`: Effective hardware JPEG quality used for this snapshot
- **Example**:
  ```bash
  curl -o snapshot.jpg "http://192.168.1.100/api/v1/capture?quality=85"
  ```

### 2. Video MJPEG Stream
- **Endpoint**: `GET /api/v1/stream` or `GET /stream`
- **Response**: Multipart MJPEG stream (`multipart/x-mixed-replace;boundary=...`)
- **Example**:
  Open `http://192.168.1.100/api/v1/stream` in any web browser or VLC player.

### 3. Video Link Status
- **Endpoint**: `GET /api/v1/video/status`
- **Response**:
  ```json
  {
    "ddc5v_present": true,
    "tmds_clock_locked": true,
    "video_sync_locked": true,
    "is_hdmi": true,
    "detected_resolution": {
      "width": 1280,
      "height": 720,
      "interlaced": false
    },
    "stream_stats": {
      "current_fps": 30.0,
      "frames_captured": 1420,
      "frames_encoded": 1418,
      "frames_dropped": 2
    }
  }
  ```

### 4. Keyboard Input Injection
- **Endpoint**: `POST /api/v1/hid/keyboard`
- **Actions**: `press`, `down`, `up`, `type`, `hotkey`, `raw`
- **Examples**:
  ```bash
  # Press Enter key
  curl -X POST http://192.168.1.100/api/v1/hid/keyboard \
       -H "Content-Type: application/json" \
       -d '{"action": "press", "key": "Enter"}'

  # Type text string
  curl -X POST http://192.168.1.100/api/v1/hid/keyboard \
       -H "Content-Type: application/json" \
       -d '{"action": "type", "text": "echo hello\n", "delay_ms": 10}'

  # Send Ctrl+Alt+Del hotkey combo
  curl -X POST http://192.168.1.100/api/v1/hid/keyboard \
       -H "Content-Type: application/json" \
       -d '{"action": "hotkey", "keys": ["ctrl", "alt", "delete"]}'
  ```

### 5. Mouse Input Injection
- **Endpoint**: `POST /api/v1/hid/mouse`
- **Modes**: `absolute` (0..32767 mapped across screen pixels) or `relative`
- **Actions**: `move`, `click`, `double_click`, `down`, `up`, `drag`, `scroll`
- **Examples**:
  ```bash
  # Absolute click at pixel (960, 540) on 1920x1080 screen
  curl -X POST http://192.168.1.100/api/v1/hid/mouse \
       -H "Content-Type: application/json" \
       -d '{"mode": "absolute", "action": "click", "x": 960, "y": 540, "screen_width": 1920, "screen_height": 1080, "button": "left"}'

  # Scroll wheel down
  curl -X POST http://192.168.1.100/api/v1/hid/mouse \
       -H "Content-Type: application/json" \
       -d '{"mode": "absolute", "action": "scroll", "wheel": -5}'
  ```

### 6. ATX Power Control
- **Endpoint**: `POST /api/v1/atx/power`
- **Actions**: `click` (500ms short pulse), `hold` (5000ms forced off), `on`, `off`, `cycle`
- **Example**:
  ```bash
  # Power On target motherboard
  curl -X POST http://192.168.1.100/api/v1/atx/power \
       -H "Content-Type: application/json" \
       -d '{"action": "on"}'
  ```

### 7. ATX Reset Control
- **Endpoint**: `POST /api/v1/atx/reset`
- **Example**:
  ```bash
  curl -X POST http://192.168.1.100/api/v1/atx/reset \
       -H "Content-Type: application/json" \
       -d '{"action": "pulse", "duration_ms": 500}'
  ```

### 8. ATX Power Status
- **Endpoint**: `GET /api/v1/atx/status`
- **Response**:
  ```json
  {
    "power_state": "on",
    "pwr_led": true,
    "hdd_led": false,
    "uptime_seconds": 3840
  }
  ```

### 9. System Telemetry
- **Endpoint**: `GET /api/v1/system/status`
- **Response**:
  ```json
  {
    "status": "ok",
    "device": "ESP32-P4-Nano-IPKVM",
    "free_heap": 245760,
    "free_psram": 31457280,
    "free_internal_heap": 245760,
    "uptime_sec": 4200
  }
  ```

### 10. Firmware Logs (Incremental Ring Buffer)
- **Endpoint**: `GET /api/v1/logs?since=<seq>`
- **Query Parameters**:
  - `since` (optional, default `0`): Sequence cursor (`uint32`); returns up to 64 log entries with `seq > since`, along with `next_seq` for incremental polling and `dropped` if the ring buffer wrapped past unread entries.
- **Response**:
  ```json
  {
    "status": "ok",
    "next_seq": 3,
    "dropped": 0,
    "logs": [
      {"seq": 1, "ts_ms": 1500, "line": "I (1500) MAIN: ESP32-P4 IP-KVM starting..."},
      {"seq": 2, "ts_ms": 2041, "line": "I (2041) C790: TC358743 C790 HDMI bridge initialized successfully"},
      {"seq": 3, "ts_ms": 7187, "line": "I (7187) KVM_NET: Got IPv4 Address: 192.168.1.100"}
    ]
  }
  ```
- **Example**:
  ```bash
  curl "http://192.168.1.100/api/v1/logs?since=0"
  ```

### 11. Web Management Console
- **Endpoint**: `GET /`
- **Response**: Embedded single-page Web KVM dashboard (`text/html; charset=utf-8`).

---

## Automated Test Verification

Run all host adapter unit and real-world scenario tests:
```bash
cd ESPCUA
python3 -W error -m unittest discover -s host/tests -v
```
All 50 test cases covering keymap translations, coordinate normalizations, REST endpoints, Web KVM console & log streaming, CUA-Driver primitives, CLI operations, firmware integrity invariants, and Tier 4 workloads execute and pass with zero failures.
