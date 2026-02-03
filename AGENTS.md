# LAN Party Seating Badge Reader - Agent Guide

> **IMPORTANT**: Keep this document in sync with the codebase.

## Project Overview

ESP32-S3 firmware for a badge exit scanner at LAN party events. Reads USB HID badge scans and sends HTTP requests to cancel reservations.

**Stack:** C / ESP-IDF / FreeRTOS / PlatformIO

**Hardware:** ESP32-S3-DevKitC-1-N16R8 (16MB Flash, 8MB PSRAM)

## Quick Start

```bash
cd ~/src/lanparty-seating-badge-reader
direnv allow                              # Setup nix environment (first time: ~2min)
just build                                # Build firmware (first time: downloads toolchain ~500MB)
just compiledb                            # Generate LSP support
just flash                                # Flash to connected device
# Open provisioning.html in Chrome/Edge to configure WiFi + API
```

## Architecture

### Boot Flow

```mermaid
flowchart TD
    START[Boot] --> NVS[Initialize NVS]
    NVS --> BTN{BOOT button<br/>held 5s?}
    BTN -->|Yes| ERASE[Erase NVS] --> PROV
    BTN -->|No| CHECK{NVS has<br/>credentials?}
    CHECK -->|No| PROV[BLE Provisioning Mode<br/>Cyan LED pulse]
    CHECK -->|Yes| LOAD[Load config from NVS]
    LOAD --> NORMAL[Normal Operation Mode]
    PROV --> BLE[Wait for WebBluetooth]
    BLE --> SAVE[Save to NVS]
    SAVE --> REBOOT[Reboot]
    REBOOT --> START
    NORMAL --> WIFI[Connect WiFi]
    WIFI --> USB[Start USB Host]
    USB --> MAIN[Main Loop<br/>Green LED]
```

### FreeRTOS Multi-Task Design

```mermaid
flowchart LR
    subgraph Core0["Core 0"]
        USBLIB["USB Library Task"]
        HID["HID Host Task<br/>Priority 2"]
    end
    
    subgraph Core1["Core 1"]
        MAIN["Main Task<br/>Priority 1"]
    end
    
    USBLIB --> HID
    HID -->|"BadgeQueue<br/>(depth 1)"| MAIN
    MAIN --> WIFI["WiFi"]
    MAIN --> HTTP["HTTP Client"]
    MAIN --> LED["LED Driver"]
    MAIN --> HTTPD["Web Server /logs"]
```

**Why two cores?**
- USB Host needs consistent, non-blocking polling on Core 0
- HTTP requests can block for seconds
- Separating them ensures badge scans are never missed

### Key Data Structures

```c
// Badge event passed through FreeRTOS queue
typedef struct {
    char uid[BADGE_MAX_LENGTH + 1];
    TickType_t timestamp;
} badge_event_t;

// LED state machine states
typedef enum {
    LED_STATE_IDLE,               // Dim green - ready
    LED_STATE_PROVISIONING,       // Cyan pulse - BLE setup
    LED_STATE_WIFI_DISCONNECTED,  // Purple pulse - no network
    LED_STATE_PROCESSING,         // Blue blink - HTTP in progress
    LED_STATE_FEEDBACK_SUCCESS,   // Green flash 2x
    LED_STATE_FEEDBACK_NOT_FOUND, // Orange flash 2x  
    LED_STATE_FEEDBACK_ERROR      // Red flash 3x
} led_state_t;

// API result
typedef enum {
    API_RESULT_SUCCESS,       // 200 OK
    API_RESULT_NOT_FOUND,     // 404
    API_RESULT_ERROR,         // Other HTTP errors
    API_RESULT_NETWORK_ERROR  // Connection failed
} api_result_t;
```

### Communication

- **Inter-task:** FreeRTOS queue (`badge_queue`) with depth 1
- **Queue behavior:** `xQueueOverwrite` - latest badge wins if queue full
- **WiFi state:** Event-based via `esp_event` system
- **Logging:** `ESP_LOGI`, `ESP_LOGW`, `ESP_LOGE` macros

## Directory Structure

```
lanparty-seating-badge-reader/
├── src/
│   ├── main.c                # Application entry point
│   ├── api.c / api.h         # HTTP API client
│   ├── badge_reader.c / .h   # USB HID badge reader
│   ├── led.c / led.h         # LED driver (WS2812)
│   ├── log_server.c / .h     # HTTP log server
│   ├── nvs_config.c / .h     # NVS configuration storage
│   ├── provisioning.c / .h   # BLE provisioning
│   ├── wifi.c / wifi.h       # WiFi connection management
│   └── types.h               # Shared type definitions
├── include/
│   ├── config.h              # Local config (gitignored)
│   └── config.h.example      # Config template
├── .github/
│   └── workflows/
│       ├── ci.yml            # PR/push CI (lint + build)
│       └── release.yml       # Tag-based releases
├── partitions.csv            # Custom partition table (3MB app)
├── platformio.ini            # PlatformIO build config
├── sdkconfig.defaults        # ESP-IDF SDK configuration
├── provisioning.html         # WebBluetooth provisioning UI
├── flake.nix                 # Nix devenv setup
├── justfile                  # Build commands
├── .clangd                   # LSP configuration
├── .clang-format             # Code formatting rules
├── .clang-tidy               # Static analysis rules
└── .envrc                    # direnv configuration
```

## Development Commands

| Command | Description |
|---------|-------------|
| `just build` | Build firmware |
| `just flash` | Build and flash |
| `just monitor` | Serial monitor (115200 baud) |
| `just fm` | Flash then monitor |
| `just clean` | Clean build artifacts |
| `just compiledb` | Regenerate `compile_commands.json` for LSP |
| `just fullclean` | Remove all `.pio/` data |
| `just devices` | List connected USB devices |

### Linting & Formatting

| Command | Description |
|---------|-------------|
| `just format` | Format all C code with clang-format |
| `just format-check` | Check formatting (CI mode, no changes) |
| `just lint` | Run all linters (clang-tidy + cppcheck) |
| `just clang-tidy` | Run clang-tidy only (requires compile_commands.json) |
| `just cppcheck` | Run cppcheck only |
| `just check` | Run all CI checks locally (format + lint + build) |
| `just check-quick` | Quick checks (format + cppcheck, no build) |

### CI/CD

The project uses GitHub Actions for continuous integration:

- **CI Workflow** (`.github/workflows/ci.yml`): Runs on push to main and all PRs
  - Format check (clang-format)
  - Static analysis (cppcheck)
  - Build verification
  - Optional clang-tidy analysis

- **Release Workflow** (`.github/workflows/release.yml`): Runs on `v*` tags
  - Builds release firmware
  - Creates GitHub Release with:
    - Firmware binary (.bin)
    - Bootloader and partition binaries
    - SHA256 checksums
    - Auto-generated changelog

## BLE Provisioning

### Overview

Uses ESP-IDF's `wifi_provisioning` component with BLE transport (NimBLE stack).

- **Service UUID:** `a3c87500-8ed3-4bdf-8a39-a01bebede295`
- **Device name prefix:** `LAN_BADGE_READER_`
- **Security:** Security0 (no encryption - suitable for local provisioning)

### Custom Endpoint

The `api-config` custom endpoint receives API configuration as JSON:

```json
{"api_url": "http://192.168.1.100:4000", "api_token": "secret"}
```

### NVS Storage

Configuration stored in NVS namespace `badge_config`:

| Key | Type | Description |
|-----|------|-------------|
| `provisioned` | u8 | 1 if device is provisioned |
| `wifi_ssid` | string | WiFi network name |
| `wifi_pass` | string | WiFi password |
| `api_url` | string | API base URL |
| `api_token` | string | Bearer token |

### References

- [ESP-IDF WiFi Provisioning](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/provisioning/wifi_provisioning.html)
- [esp-ble-prov](https://www.npmjs.com/package/esp-ble-prov) (WebBluetooth client library)

## Code Patterns

### Non-Blocking LED Updates

All LED functions are time-based and non-blocking:

```c
// Good: time-based, called repeatedly from main loop
void update_led_blink(uint32_t color, int64_t now_ms, int interval_ms) {
    bool on = (now_ms / interval_ms) % 2 == 0;
    set_led_color(on ? color : 0);
}

// Bad: blocking delay
void blink_led_blocking(uint32_t color) {
    set_led_color(color);
    vTaskDelay(pdMS_TO_TICKS(100));  // BLOCKS - never do this in main loop
    set_led_color(0);
}
```

### Queue Communication

```c
// USB task: send badge to queue (non-blocking, overwrites if full)
badge_event_t event;
strncpy(event.uid, buffer, BADGE_MAX_LENGTH);
xQueueOverwrite(badge_queue, &event);

// Main task: receive from queue (with timeout for LED updates)
badge_event_t event;
if (xQueueReceive(badge_queue, &event, pdMS_TO_TICKS(50)) == pdTRUE) {
    // Process badge
}
```

## Configuration

### Runtime (NVS) - Primary

Configured via BLE provisioning. Stored in NVS, persists across reboots.

### Compile-time (config.h) - Fallback

Edit `include/config.h` for development defaults:

| Setting | Description |
|---------|-------------|
| `WIFI_SSID` / `WIFI_PASSWORD` | Fallback network credentials |
| `API_BASE_URL` | Fallback server URL |
| `API_BEARER_TOKEN` | Fallback authentication token |
| `BADGE_QUEUE_DEPTH` | 1 = latest wins, >1 = buffer |

## API Contract

```
POST /api/v1/reservations/cancel
Authorization: Bearer <token>
Content-Type: application/json

{"badge_uid": "ABC123DEF456"}

Response 200: {"status": "ok", "message": "..."}
Response 404: {"status": "error", "message": "No reservation found"}
```

## Gotchas

1. **USB Host on Core 0**: The ESP32-S3 USB peripheral is tied to Core 0. The USB Host task must run there.

2. **HID Boot Protocol**: Badge readers use HID boot protocol. We explicitly set this with `hid_class_request_set_protocol()`.

3. **Scancode vs ASCII**: USB HID sends scancodes, not ASCII. The `hid_to_ascii` lookup table handles conversion.

4. **Enter Key Detection**: Enter is scancode `0x28`, not `'\n'`. Check for it explicitly.

5. **Badge UID Case**: The API expects uppercase. Convert with `toupper()` before sending.

6. **First Build Downloads Toolchain**: PlatformIO downloads ~500MB of ESP32 toolchain on first build.

7. **LSP Needs compile_commands.json**: Run `just compiledb` after first successful build.

8. **config.h is Gitignored**: Always copy from `config.h.example`. The real config contains secrets.

9. **Queue Depth 1 Uses Overwrite**: With `BADGE_QUEUE_DEPTH=1`, we use `xQueueOverwrite()` which replaces the item if queue is full.

10. **WiFi Reconnection**: Uses exponential backoff (1s -> 2s -> 4s -> ... -> 30s max).

11. **BLE Security0**: Provisioning uses no encryption. This is acceptable for local network setup but credentials are transmitted in clear over BLE.

12. **WebBluetooth Requirements**: Chrome/Edge only. Requires HTTPS or localhost.

13. **Factory Reset**: Hold BOOT button for 5 seconds during boot to erase NVS and return to provisioning mode.

14. **Custom Partition Table**: Uses `partitions.csv` with 3MB app partition to fit BLE stack (~1.2MB firmware).

## Debugging

1. **Serial output**: Check serial monitor at 115200 baud
2. **Web logs**: Access `http://<device-ip>/logs` for real-time log viewer
3. **LED states**: Cyan = provisioning, Green = ready, Purple = no WiFi, Blue = processing, Red = error
4. **Build verbose**: `pio run -v` for detailed compiler output
