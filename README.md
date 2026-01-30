# LAN Party Seating - Badge Exit Scanner

ESP32-S3 firmware that reads badge scans from a USB HID reader and sends API requests to cancel reservations when attendees exit the LAN party.

## Hardware Requirements

| Component | Description |
|-----------|-------------|
| **ESP32-S3-DevKitC-1-N16R8** | Main microcontroller board (16MB Flash, 8MB PSRAM) |
| **USB Power Brick** | Connected to UART port (provides power + serial debug) |
| **USB HID Badge Reader** | Connected to USB port (keyboard-emulating badge scanner) |

### Hardware Setup

```
                    +---------------------------------+
                    |   ESP32-S3-DevKitC-1-N16R8      |
                    |                                 |
   USB Power -------| UART Port          USB Port ----|--- USB HID Badge Reader
   (5V + Debug)     | (USB-C)            (USB-A)     |    (Types badge + Enter)
                    |                                 |
                    |       [Built-in RGB LED]        |
                    |            (GPIO48)             |
                    +---------------------------------+
```

The ESP32-S3 acts as a **USB Host** for the badge reader, which emulates a keyboard and types the badge serial number followed by Enter.

## Quick Start

### Prerequisites

- [Nix](https://nixos.org/download.html) with flakes enabled
- [direnv](https://direnv.net/) (recommended)

### Setup

```bash
# Clone the repository
cd ~/src/lanparty-seating-badge-reader

# Allow direnv (downloads dependencies)
direnv allow

# Copy and edit configuration
cp include/config.h.example include/config.h
# Edit include/config.h with your WiFi and API credentials

# Build firmware
just build

# Generate LSP support (for editor integration)
just compiledb

# Flash to device
just flash

# Monitor serial output
just monitor

# Or flash and monitor in one command
just fm
```

### Available Commands

Run `just` or `just --list` to see all commands:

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

## Architecture

The firmware uses a **FreeRTOS multi-task architecture** to ensure badge scans are never missed, even during network operations:

```
+----------------------------------------------------------------------+
|                            ESP32-S3                                  |
|                                                                      |
|  +-----------------------+              +-----------------------+    |
|  |   USB Host Task       |              |     Main Task         |    |
|  |   (Core 0, Pri 2)     |              |    (Core 1, Pri 1)    |    |
|  |                       |   BadgeQueue |                       |    |
|  | - USB Host events     |   (depth 1)  | - WiFi management     |    |
|  | - HID keyboard input  | -----------> | - HTTP API requests   |    |
|  | - Badge accumulation  |              | - LED state machine   |    |
|  | - Queue on Enter key  |              | - Serial logging      |    |
|  +-----------------------+              +-----------------------+    |
|                                                                      |
+----------------------------------------------------------------------+
```

### Why Two Tasks?

| Concern | USB Host Task | Main Task |
|---------|---------------|-----------|
| **Timing** | High - USB needs consistent polling | Low - HTTP can block for seconds |
| **Blocking** | None - event-driven | Yes - HTTP requests |
| **Core** | Core 0 (USB peripheral) | Core 1 (application) |
| **Priority** | Higher (2) | Lower (1) |

### Data Flow

1. Badge reader sends HID keyboard reports (one per character)
2. USB Host Task accumulates characters in local buffer
3. On Enter key, badge UID is copied to `BadgeEvent` and sent to queue
4. Main Task receives from queue, makes HTTP request, shows LED feedback
5. If new badge scanned during HTTP request, it overwrites the queue (latest wins)

## LED Status Indicators

| Color | Pattern | Meaning |
|-------|---------|---------|
| Dim Green | Solid | Ready - waiting for badge scan |
| Blue | Blinking | Processing API request |
| Bright Green | 2 flashes | Success - reservation cancelled |
| Orange/Yellow | 2 flashes | No active reservation for this badge |
| Red | 3 flashes | Error (API or network) |
| Purple | Pulsing | WiFi disconnected |

**Note:** A badge scan always interrupts the current state, even during feedback animations.

## Configuration

Copy `include/config.h.example` to `include/config.h` and edit:

```c
// WiFi credentials
#define WIFI_SSID "YourNetworkName"
#define WIFI_PASSWORD "YourWiFiPassword"

// API endpoint
#define API_BASE_URL "http://192.168.1.100:4000"
#define API_BEARER_TOKEN "your-secret-api-token-here"

// Queue depth: 1 = latest badge wins, >1 = buffer multiple badges
#define BADGE_QUEUE_DEPTH 1
```

### Configuration Reference

| Setting | Default | Description |
|---------|---------|-------------|
| `WIFI_SSID` | - | WiFi network name |
| `WIFI_PASSWORD` | - | WiFi password |
| `API_BASE_URL` | - | Server URL (e.g., `http://192.168.1.100:4000`) |
| `API_BEARER_TOKEN` | - | API authentication token |
| `BADGE_QUEUE_DEPTH` | 1 | Badge queue size (1 = latest wins) |
| `MAIN_TASK_POLL_MS` | 50 | LED update frequency when idle |
| `FEEDBACK_DURATION_MS` | 400 | How long to show success/error feedback |
| `HTTP_TIMEOUT_MS` | 10000 | HTTP request timeout |
| `LED_PIN` | 48 | GPIO pin for NeoPixel LED |
| `DEBUG_VERBOSE` | 1 | Enable verbose logging |
| `DEBUG_SERIAL_INPUT` | 0 | Simulate badges via serial |

## Serial Debug Output

Connect to the UART port at 115200 baud:

```
==========================================
  ESP32-S3 Badge Exit Scanner
  Development Environment
==========================================

[BOOT] Initializing...
[BOOT] Queue depth: 1
[MAIN_TASK] Starting main task on core 1
[WIFI] Connecting to LAN-Party-Network...
[WIFI] Connected! IP: 192.168.1.50
[USB_TASK] Starting USB Host task on core 0
[USB_TASK] USB Host initialized, waiting for HID device...
[USB] HID device connected
[USB] Keyboard device started
[MAIN_TASK] Entering main loop, waiting for badge scans...

[USB] Badge queued: ABC123DEF456
[MAIN_TASK] Processing badge: ABC123DEF456
[API] POST http://192.168.1.100:4000/api/reservations/cancel
[API] Response: 200 - {"status":"ok","message":"Reservation cancelled"}
[MAIN_TASK] Result: SUCCESS
```

## API Endpoint Specification

The firmware expects the following API endpoint on the server:

### `POST /api/reservations/cancel`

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

## Testing Without Hardware

Enable debug serial input in `include/config.h`:

```c
#define DEBUG_SERIAL_INPUT 1
```

Then type badge UIDs into the serial monitor and press Enter to simulate badge scans.

## Troubleshooting

### LSP not working / clangd errors

1. Make sure you've run `just build` at least once
2. Generate the compile database: `just compiledb`
3. Restart your editor's LSP server

### USB HID device not detected

- Ensure the badge reader is connected to the USB-A port (not UART)
- Check that the badge reader is a standard USB HID keyboard device
- Some badge readers need a USB hub with external power
- Check serial output for USB-related error messages

### WiFi keeps disconnecting

- Check signal strength at the exit location
- Consider using a WiFi repeater
- The device will auto-reconnect with exponential backoff (1s -> 2s -> 4s -> ... -> 30s max)

### Build errors

- Run `just fullclean` to remove all PlatformIO data and start fresh
- Check that `include/config.h` exists (copy from `config.h.example`)

### API requests failing

- Verify the server is reachable from the ESP32's network
- Check that the Bearer token matches the server configuration
- Enable verbose debug output: `#define DEBUG_VERBOSE 1`

## Development

### Project Structure

```
lanparty-seating-badge-reader/
+-- .clangd                 # LSP configuration
+-- .envrc                  # direnv configuration
+-- .gitignore              # Git ignore rules
+-- flake.nix               # Nix flake with devenv
+-- flake.lock              # Locked dependencies
+-- justfile                # Command runner recipes
+-- platformio.ini          # PlatformIO project config
+-- README.md               # This file
+-- include/
|   +-- config.h            # Your local config (gitignored)
|   +-- config.h.example    # Config template
+-- src/
    +-- main.cpp            # Main firmware source
```

### Adding New Dependencies

Edit `platformio.ini` and add to `lib_deps`:

```ini
lib_deps = 
    bblanchon/ArduinoJson@^7.0.0
    adafruit/Adafruit NeoPixel@^1.12.0
    your/NewLibrary@^1.0.0
```

Then run `just build` to download and `just compiledb` to update LSP.

## License

Part of the LAN Party Seating system.
