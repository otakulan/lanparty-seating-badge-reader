# LAN Party Seating - Badge Exit Scanner

ESP32-S3 firmware for an exit badge reader that integrates with [lanparty-seating](https://github.com/otakulan/lanparty-seating). When attendees scan their badge at the exit, this device sends an API request to cancel their seat reservation.

## Quick Start

### Prerequisites

- [Nix](https://nixos.org/download.html) with flakes enabled
- [direnv](https://direnv.net/) (recommended)
- Chrome or Edge browser (for BLE provisioning)

### Setup

```bash
# Clone and enter the repository
cd ~/src/lanparty-seating-badge-reader

# Allow direnv (downloads dependencies)
direnv allow

# Build firmware
just build

# Flash to device (requires USB connection to UART port)
just flash

# Open provisioning.html in Chrome/Edge to configure WiFi and API
```

### Available Commands

| Command | Description |
|---------|-------------|
| `just build` | Build firmware |
| `just flash` | Build and flash to device |
| `just monitor` | Open serial monitor |
| `just fm` | Flash then monitor |
| `just clean` | Clean build artifacts |
| `just compiledb` | Regenerate compile_commands.json for LSP |
| `just devices` | List connected devices |
| `just fullclean` | Remove all PlatformIO data |

## Hardware Requirements

| Component | Description |
|-----------|-------------|
| **ESP32-S3-DevKitC-1-N16R8** | Main microcontroller board (16MB Flash, 8MB PSRAM) |
| **USB OTG Y-Cable** | Connects to USB port - splits into power input + USB-A host |
| **USB Power Brick** | 5V power supply, connects to Y-cable power input |
| **USB HID Badge Reader** | Keyboard-emulating badge scanner, connects to Y-cable USB-A port |

### Hardware Setup

The ESP32-S3 USB port operates in **Host mode** to read from the badge reader. Since the USB port can't provide enough power while acting as a host, a **Y-cable** (or OTG adapter with power input) is required to supply external power.

```mermaid
graph LR
    subgraph ESP["ESP32-S3-DevKitC-1"]
        UART["UART Port<br/>(USB-C)<br/>Optional: flash/debug"]
        USBPORT["USB Port<br/>(USB-A)"]
        LED["RGB LED<br/>(GPIO 48)"]
    end
    
    subgraph YCABLE["USB OTG Y-Cable"]
        YPOWER["Power Input<br/>(Micro-USB/USB-C)"]
        YHOST["USB-A Host Port"]
        YDEVICE["Device Connector"]
    end
    
    PWR["USB Power Brick<br/>5V"] --> YPOWER
    READER["USB HID Badge Reader"] --> YHOST
    YDEVICE --> USBPORT
    
    PC["Computer<br/>(for flashing)"] -.->|"Optional"| UART
```

**Note:** The UART port is only needed when flashing firmware or viewing debug logs. During normal operation, only the USB port (with Y-cable, power, and badge reader) is required.

## Provisioning

The device is configured via **Bluetooth Low Energy (BLE)** using a web-based provisioning tool.

### First-Time Setup

1. Flash the firmware to the ESP32-S3
2. The device boots into **provisioning mode** (cyan pulsing LED)
3. Open `provisioning.html` in **Chrome** or **Edge** (WebBluetooth required)
4. Click "Connect via Bluetooth" and select `LAN_BADGE_READER_XXXX`
5. Scan for WiFi networks and select yours
6. Enter WiFi password, API URL, and API token
7. Click "Apply & Connect"
8. Device saves config to NVS and reboots into normal mode (green LED)

**Note:** The included `provisioning.html` is a sample implementation. You can integrate WebBluetooth provisioning into your own admin interface using the [esp-ble-prov](https://www.npmjs.com/package/esp-ble-prov) library.

```mermaid
sequenceDiagram
    participant Browser as Chrome/Edge
    participant ESP as ESP32-S3
    
    Browser->>ESP: WebBluetooth Connect
    Browser->>ESP: Scan WiFi networks
    ESP-->>Browser: Network list
    Browser->>ESP: Send API config
    Browser->>ESP: Send WiFi credentials
    ESP->>ESP: Save to NVS
    ESP->>ESP: Reboot
    Note over ESP: Normal operation<br/>(green LED)
```

### Factory Reset

To erase stored configuration and return to provisioning mode:

1. Hold the **BOOT button** during device startup
2. Keep holding for **5 seconds** (LED flashes red)
3. Device erases NVS and reboots into provisioning mode (cyan LED)

## LED Status Indicators

| Color | Pattern | Meaning |
|-------|---------|---------|
| Cyan | Pulsing | Provisioning mode - waiting for BLE setup |
| Dim Green | Solid | Ready - waiting for badge scan |
| Blue | Blinking | Processing API request |
| Bright Green | 2 flashes | Success - reservation cancelled |
| Orange/Yellow | 2 flashes | No active reservation for this badge |
| Red | 3 flashes | Error (API or network) |
| Purple | Pulsing | WiFi disconnected |

## Web Log Viewer

Once connected to WiFi, access real-time logs at:

```
http://<device-ip>/logs
```

The log viewer auto-refreshes every 2 seconds.

## API Endpoint Specification

The firmware expects the following API endpoint on the server:

### `POST /api/v1/reservations/cancel`

**Headers:**
```
Content-Type: application/json
Authorization: Bearer <API_BEARER_TOKEN>
```

**Request Body:**
```json
{
  "badge_uid": "ABC123DEF456"
}
```

**Success Response (200):**
```json
{
  "status": "ok",
  "message": "Reservation cancelled"
}
```

**Not Found Response (404):**
```json
{
  "status": "error",
  "message": "No active reservation found for this badge"
}
```

---

## Development

### Architecture

The firmware uses a **FreeRTOS multi-task architecture** to ensure badge scans are never missed, even during network operations:

```mermaid
flowchart LR
    subgraph Core0["Core 0"]
        USB["USB Host Task<br/>Priority 2"]
    end
    
    subgraph Core1["Core 1"]
        MAIN["Main Task<br/>Priority 1"]
    end
    
    USB -->|"BadgeQueue<br/>(depth 1)"| MAIN
    MAIN --> WIFI["WiFi"]
    MAIN --> HTTP["HTTP API"]
    MAIN --> LED["LED Feedback"]
    MAIN --> WEB["Web Server<br/>/logs"]
```

#### Why Two Tasks?

| Concern | USB Host Task | Main Task |
|---------|---------------|-----------|
| **Timing** | High - USB needs consistent polling | Low - HTTP can block for seconds |
| **Blocking** | None - event-driven | Yes - HTTP requests |
| **Core** | Core 0 (USB peripheral) | Core 1 (application) |
| **Priority** | Higher (2) | Lower (1) |

#### Data Flow

1. Badge reader sends HID keyboard reports (one per character)
2. USB Host Task accumulates characters in local buffer
3. On Enter key, badge UID is copied to `BadgeEvent` and sent to queue
4. Main Task receives from queue, makes HTTP request, shows LED feedback
5. If new badge scanned during HTTP request, it overwrites the queue (latest wins)

### Configuration

#### Runtime Configuration (Recommended)

Use BLE provisioning to configure WiFi and API settings. Configuration is stored in NVS (non-volatile storage) and persists across reboots.

#### Compile-Time Configuration (Development)

For development, you can optionally set defaults in `include/config.h`:

```c
// WiFi credentials (fallback if NVS empty)
#define WIFI_SSID "YourNetworkName"
#define WIFI_PASSWORD "YourWiFiPassword"

// API endpoint (fallback if NVS empty)
#define API_BASE_URL "http://192.168.1.100:4000"
#define API_BEARER_TOKEN "your-secret-api-token-here"
```

| Setting | Default | Description |
|---------|---------|-------------|
| `BADGE_QUEUE_DEPTH` | 1 | Badge queue size (1 = latest wins) |
| `MAIN_TASK_POLL_MS` | 50 | LED update frequency when idle |
| `FEEDBACK_DURATION_MS` | 400 | How long to show success/error feedback |
| `HTTP_TIMEOUT_MS` | 10000 | HTTP request timeout |
| `LED_PIN` | 48 | GPIO pin for NeoPixel LED |

### References

- [ESP-IDF WiFi Provisioning](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/provisioning/wifi_provisioning.html)
- [esp-ble-prov library](https://www.npmjs.com/package/esp-ble-prov) (WebBluetooth client)
