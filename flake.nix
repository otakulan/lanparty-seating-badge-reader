{
  description = "ESP32-S3 Badge Exit Scanner for LAN Party Seating";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
    flake-parts.url = "github:hercules-ci/flake-parts";
    devenv.url = "github:cachix/devenv";
  };

  outputs =
    inputs@{ flake-parts, devenv, ... }:
    flake-parts.lib.mkFlake { inherit inputs; } {
      imports = [ inputs.devenv.flakeModule ];

      perSystem =
        {
          config,
          pkgs,
          system,
          ...
        }:
        {
          devenv.shells.default = {
            packages = with pkgs; [
              # PlatformIO ecosystem
              platformio-core

              # For LSP support (clangd) and linting (clang-format, clang-tidy)
              clang-tools

              # Static analysis
              cppcheck

              # ESP32 tools
              esptool

              # Python (needed by PlatformIO)
              python3

              # Command runner
              just

              # Serial monitor tools
              minicom
              screen
            ];

            # Shell hook - runs when entering the dev environment
            enterShell = ''
              echo ""
              echo "=========================================="
              echo "  ESP32-S3 Badge Exit Scanner"
              echo "  Development Environment"
              echo "=========================================="
              echo ""
              echo "Commands (via just):"
              echo "  just build      - Build firmware"
              echo "  just flash      - Build and flash to device"
              echo "  just monitor    - Open serial monitor"
              echo "  just fm         - Flash then monitor"
              echo "  just clean      - Clean build artifacts"
              echo "  just compiledb  - Regenerate compile_commands.json for LSP"
              echo ""
              echo "Linting & Formatting:"
              echo "  just format     - Format all C code"
              echo "  just lint       - Run static analysis"
              echo "  just check      - Run all CI checks locally"
              echo ""

              # Check if config.h exists
              if [ ! -f include/config.h ]; then
                echo "NOTE: include/config.h not found!"
                echo "      Copy include/config.h.example to include/config.h"
                echo "      and edit with your WiFi/API credentials."
                echo ""
              fi

              # Generate compile_commands.json for LSP if it doesn't exist
              # but only if the project has been built at least once
              if [ ! -f compile_commands.json ] && [ -d .pio ]; then
                echo "Generating compile_commands.json for LSP support..."
                pio run -t compiledb 2>/dev/null || true
              fi
            '';

            # Environment variables
            env = {
              # Keep PlatformIO data local to project for reproducibility
              PLATFORMIO_CORE_DIR = ".pio";
              # Unset CC/CXX to let PlatformIO use the ESP-IDF toolchain
              # These would otherwise point to Nix's clang which doesn't support Xtensa
              CC = "";
              CXX = "";
            };
          };
        };

      systems = [
        "x86_64-linux"
        "x86_64-darwin"
        "aarch64-linux"
        "aarch64-darwin"
      ];
    };
}
