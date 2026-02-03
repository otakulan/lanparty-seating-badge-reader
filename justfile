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

# =============================================================================
# Linting & Formatting
# =============================================================================

# Source files to check
src_files := "src/*.c src/*.h include/*.h include/*.h.example"

# Format all C source files with clang-format
format:
    @echo "Formatting C source files..."
    clang-format -i {{src_files}}
    @echo "Done!"

# Check formatting without modifying files (for CI)
format-check:
    @echo "Checking code formatting..."
    clang-format --dry-run --Werror {{src_files}}
    @echo "Formatting OK!"

# Run clang-tidy static analysis (requires compile_commands.json)
clang-tidy:
    @if [ ! -f compile_commands.json ]; then \
        echo "Error: compile_commands.json not found. Run 'just compiledb' first."; \
        exit 1; \
    fi
    @echo "Running clang-tidy..."
    clang-tidy --config-file=.clang-tidy -p . src/*.c
    @echo "clang-tidy OK!"

# Run clang-tidy with auto-fix
clang-tidy-fix:
    @if [ ! -f compile_commands.json ]; then \
        echo "Error: compile_commands.json not found. Run 'just compiledb' first."; \
        exit 1; \
    fi
    @echo "Running clang-tidy with auto-fix..."
    clang-tidy --config-file=.clang-tidy -p . --fix src/*.c

# Run cppcheck static analysis
cppcheck:
    @echo "Running cppcheck..."
    cppcheck --enable=warning,performance,portability \
        --suppress=missingIncludeSystem \
        --suppress=unmatchedSuppression \
        --suppress=unusedFunction \
        --error-exitcode=1 \
        --inline-suppr \
        --std=c11 \
        -I include \
        -I src \
        --quiet \
        src/*.c
    @echo "cppcheck OK!"

# Run cppcheck with verbose output
cppcheck-verbose:
    cppcheck --enable=all \
        --suppress=missingIncludeSystem \
        --suppress=unmatchedSuppression \
        --std=c11 \
        -I include \
        -I src \
        src/*.c

# Run all linters (clang-tidy + cppcheck)
lint: clang-tidy cppcheck
    @echo "All linting checks passed!"

# Run all CI checks locally (format + lint + build)
check: format-check lint build
    @echo ""
    @echo "=========================================="
    @echo "  All CI checks passed!"
    @echo "=========================================="

# Run only quick checks (format + cppcheck, no build)
check-quick: format-check cppcheck
    @echo "Quick checks passed!"
