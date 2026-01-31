# ESP32-S3 Badge Exit Scanner - Build Commands
#
# Run `just` or `just --list` to see available commands

# Default recipe - build the firmware
default: build

# Build firmware
build:
    pio run

# Build and flash to connected device
flash:
    pio run -t upload

# Open serial monitor (115200 baud)
monitor:
    pio device monitor

# Flash then immediately open serial monitor
fm: flash monitor

# Alias for flash-monitor
upload-monitor: fm

# Clean build artifacts
clean:
    pio run -t clean

# Full clean - removes all PlatformIO data (forces toolchain re-download)
fullclean:
    rm -rf .pio
    rm -f compile_commands.json

# Generate compile_commands.json for LSP/clangd support
compiledb:
    pio run -t compiledb

# Check if device is connected
devices:
    pio device list

# Show project info
info:
    pio project config

# Update PlatformIO packages
update:
    pio pkg update

# Install dependencies (usually automatic, but can be run manually)
deps:
    pio pkg install

# Run in verbose mode (for debugging build issues)
build-verbose:
    pio run -v

# Flash in verbose mode
flash-verbose:
    pio run -t upload -v

# Erase NVS partition (factory reset)
erase-nvs:
    pio run -t erase -e erase_nvs

# Factory reset - erase NVS and reflash
factory-reset: erase-nvs flash
