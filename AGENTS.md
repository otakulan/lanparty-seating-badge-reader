# LAN Party Seating Badge Reader - Agent Guide

> **IMPORTANT**: Keep this document in sync with the codebase.

## Project Overview

ESP32-S3 firmware for a badge exit scanner at LAN party events. Reads USB HID badge scans and sends HTTP requests to cancel reservations.

**Stack:** C++ / Arduino Framework / ESP-IDF / FreeRTOS / PlatformIO

**Hardware:** ESP32-S3-DevKitC-1-N16R8

## Quick Start

```bash
cd ~/src/lanparty-seating-badge-reader
direnv allow                              # Setup nix environment (first time: ~2min)
cp include/config.h.example include/config.h  # Create config file
# Edit include/config.h with WiFi/API credentials
just build                                # Build firmware (first time: downloads toolchain ~500MB)
just compiledb                            # Generate LSP support
just flash                                # Flash to connected device
just monitor                              # Serial monitor at 115200 baud
```

## Architecture

### FreeRTOS Multi-Task Design

```
+---------------------------+              +---------------------------+
|     USB Host Task         |              |       Main Task           |
|     (Core 0, Pri 2)       |              |      (Core 1, Pri 1)      |
|                           |  BadgeQueue  |                           |
| - USB library events      |  (depth 1)   | - WiFi management         |
| - HID keyboard reports    | -----------> | - HTTP API requests       |
| - Badge char accumulation |              | - LED state machine       |
| - Queue send on Enter     |              | - Serial logging          |
+---------------------------+              +---------------------------+
```

**Why two tasks?**
- USB Host needs consistent, non-blocking polling
- HTTP requests can block for seconds
- Separating them ensures badge scans are never missed

### Key Data Structures

```cpp
// Badge event passed through FreeRTOS queue
struct BadgeEvent {
    char uid[BADGE_MAX_LENGTH + 1];
    TickType_t timestamp;
};

// LED state machine states
enum class LedState {
    IDLE,               // Dim green - ready
    WIFI_DISCONNECTED,  // Purple pulse - no network
    PROCESSING,         // Blue blink - HTTP in progress
    FEEDBACK_SUCCESS,   // Green flash 2x
    FEEDBACK_NOT_FOUND, // Orange flash 2x  
    FEEDBACK_ERROR      // Red flash 3x
};

// API result
enum class ApiResult {
    SUCCESS,       // 200 OK
    NOT_FOUND,     // 404
    ERROR,         // Other HTTP errors
    NETWORK_ERROR  // Connection failed
};
```

### Communication

- **Inter-task:** FreeRTOS queue (`badgeQueue`) with depth 1
- **Queue behavior:** `xQueueOverwrite` - latest badge wins if queue full
- **WiFi state:** `std::atomic<bool>` for thread-safe access
- **Serial logging:** Thread-safe via Arduino Serial's internal mutex

## Directory Structure

```
lanparty-seating-badge-reader/
├── src/
│   └── main.cpp              # All firmware code (~700 lines)
├── include/
│   ├── config.h              # Local config (gitignored)
│   └── config.h.example      # Config template
├── platformio.ini            # PlatformIO build config
├── flake.nix                 # Nix devenv setup
├── justfile                  # Build commands
├── .clangd                   # LSP configuration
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

## Code Patterns

### Non-Blocking LED Updates

All LED functions are time-based and non-blocking:

```cpp
// Good: time-based, called repeatedly from main loop
void blinkLed(uint32_t color, unsigned long now, unsigned long intervalMs) {
    bool on = (now / intervalMs) % 2 == 0;
    setLedColor(on ? color : COLOR_OFF);
}

// Bad: blocking delay
void blinkLedBlocking(uint32_t color) {
    setLedColor(color);
    delay(100);  // BLOCKS - never do this
    setLedColor(COLOR_OFF);
    delay(100);
}
```

### Queue Communication

```cpp
// USB task: send badge to queue (non-blocking, overwrites if full)
BadgeEvent event;
strncpy(event.uid, buffer, BADGE_MAX_LENGTH);
xQueueOverwrite(badgeQueue, &event);

// Main task: receive from queue (with timeout for LED updates)
BadgeEvent event;
if (xQueueReceive(badgeQueue, &event, pdMS_TO_TICKS(50)) == pdTRUE) {
    // Process badge
}
```

### Atomic WiFi State

```cpp
// WiFi callback (runs in WiFi task context)
void onWifiEvent(WiFiEvent_t event) {
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
        wifiConnected.store(true);  // Atomic write
    }
}

// Main task
if (wifiConnected.load()) {  // Atomic read
    // Safe to make HTTP requests
}
```

## Configuration

Edit `include/config.h` (copy from `config.h.example`):

| Setting | Description |
|---------|-------------|
| `WIFI_SSID` / `WIFI_PASSWORD` | Network credentials |
| `API_BASE_URL` | Server URL (e.g., `http://192.168.1.100:4000`) |
| `API_BEARER_TOKEN` | Authentication token |
| `BADGE_QUEUE_DEPTH` | 1 = latest wins, >1 = buffer |
| `DEBUG_SERIAL_INPUT` | 1 = simulate badges via serial |

## API Contract

The firmware expects this endpoint on the server:

```
POST /api/reservations/cancel
Authorization: Bearer <token>
Content-Type: application/json

{"badge_uid": "ABC123DEF456"}

Response 200: {"status": "ok", "message": "..."}
Response 404: {"status": "error", "message": "No reservation found"}
```

## Gotchas

1. **USB Host on Core 0**: The ESP32-S3 USB peripheral is tied to Core 0. The USB Host task must run there.

2. **HID Boot Protocol**: Badge readers use HID boot protocol. We explicitly set this with `hid_class_request_set_protocol()`.

3. **Scancode vs ASCII**: USB HID sends scancodes, not ASCII. The `hidToAscii` lookup table handles conversion.

4. **Enter Key Detection**: Enter is scancode `0x28`, not `'\n'`. Check for it explicitly.

5. **Badge UID Case**: The API expects uppercase. Convert with `toupper()` before sending.

6. **First Build Downloads Toolchain**: PlatformIO downloads ~500MB of ESP32 toolchain on first build. Be patient.

7. **LSP Needs compile_commands.json**: Run `just compiledb` after first successful build for editor LSP support.

8. **config.h is Gitignored**: Always copy from `config.h.example`. The real config contains secrets.

9. **Queue Depth 1 Uses Overwrite**: With `BADGE_QUEUE_DEPTH=1`, we use `xQueueOverwrite()` which replaces the item if queue is full. For depth >1, we use `xQueueSend()` which drops if full.

10. **WiFi Reconnection**: Uses exponential backoff (1s -> 2s -> 4s -> ... -> 30s max). Don't spam reconnection attempts.

## Testing Without Hardware

Set `DEBUG_SERIAL_INPUT 1` in config.h. This:
- Disables USB Host task
- Creates a serial input task instead
- Type badge UIDs in serial monitor + Enter to simulate scans

## Debugging

1. **Serial output**: Always check serial monitor at 115200 baud
2. **Verbose mode**: Set `DEBUG_VERBOSE 1` in config.h
3. **LED states**: Purple = no WiFi, Blue blink = processing, Red = error
4. **Build verbose**: `just build-verbose` for detailed compiler output
