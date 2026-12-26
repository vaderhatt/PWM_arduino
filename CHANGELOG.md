# Changelog

## Unreleased

### Fixed
- Identify CH340 adapters by VID/PID, reject ambiguous matches, support ARDUINO_PORT,
  and rediscover the port after USB disconnection.
- Derive the tachometer noise threshold from max RPM and configured pulses/rev,
  preserving legitimate 3000 RPM pulses; handle tach stops and micros rollover.
- Use 2 tach pulses/revolution: full-PWM hardware readings of ~10 ms per edge
  are consistent with the P12 Pro PST's ~3000 RPM rating; independent mechanical
  calibration remains unverified.
- Start at 100% PWM and force full speed after 3 seconds without valid GPU telemetry.
- Send explicit FAULT messages for failed/partial queries and changed GPU counts instead of a fake 0°C sample.
- Reject malformed, non-finite, oversized, and incomplete serial frames without refreshing the valid-data timer.
- Cancel active PWM ramps and reset EMA smoothing on faults, and apply 80°C full-speed demand immediately.
- Bound serial processing and enable Wire timeouts on supported cores to keep fan supervision responsive.

### Changed
- Replace zero-RPM stop + 71% kick-start cycling with an always-on quiet idle floor (12% / PWM 31, ~800 RPM on ARCTIC P12 Pro PST), continuous piecewise-linear 55–80°C curve (100% at 80°C), asymmetric temperature EMA (~3 s rising, ~16 s falling, immediate bypass at rising ≥ 78°C), and 50 Hz `OCR1A` slew-rate ramping.
- Include `TARGET` and `SMOOTH` fields in `STATUS` diagnostics and show active ramp transitions (`Fan XX% -> YY%`) on the LCD.

### Added
- Read-only STATUS serial diagnostics, without refreshing the temperature timeout.
- Firmware control-logic and Python bridge regression tests for data-loss behavior.

## [0.2.1] - 2026-05-31

### Fixed
- Fixed OpenRC service startup by using `command_background` and a pidfile instead of relying on ad-hoc `start-stop-daemon` argument construction.

## [0.2.0] - 2026-05-30

### Added
- 25 kHz PWM output on Arduino Nano D9 for 4-wire PC fans.
- Tachometer input on D2 with interrupt-based RPM calculation.
- ARCTIC P12 Pro PST RPM calibration and tach noise filtering.
- Fan spin-up kick and minimum stable PWM duty.
- LCD I2C address auto-detection.
- Serial boot/status message from the Arduino firmware.
- Robust Python serial bridge with CH340 auto-detection and reconnect loop.

### Changed
- Serial protocol now sends space-separated temperature/load pairs for all GPUs.
- Fan control now ramps from 50°C to 85°C with hysteresis.
- LCD display now shows GPU temperature/load and fan RPM.

## [0.1.0] - 2024-05-30

### Added
- Initial release
- Arduino sketch for I2C LCD 20x4 display
- Python bridge script reading nvidia-smi data
- OpenRC init script for Gentoo
- Gentoo ebuild (pwm_arduino-0.1.ebuild)
- Fan PWM control via Arduino pin 9
- Dual GPU monitoring (GPU0 + GPU1)
- Real-time temperature display on LCD

### Technical Details
- Communication: USB serial @ 9600 baud
- Protocol: 6-byte ASCII packets per update
- Update rate: 1 second interval
- Fan control: PWM ramp starting at 60°C threshold
