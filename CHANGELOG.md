# Changelog

## [Unreleased]

## [v0.2.0-beta.3] - 2026-12-23

### Added

- Add an opt-in 8-bit ARM64 NEON 3-way L2-resident CS-Census SGM stereo matcher (`census_sgm`) with two-level vectorized uniqueness checks and overlapped stripe warm-up.
- Add the non-default `optimized_10hz` matcher profile alongside `nuvoctl profile` (`list`, `show`, `set`) and `--depth-profile` on `install-nuvo-depth-minimal.sh` for co-hosted Raspberry Pi 5 robot workloads.
- Add dynamic subscription updates (`set_demand`) and verified sealed local-socket frame decoding (`measurements_verified`) in the C++20 client SDK, plus `.nvr.gz` compressed recording support in the Python SDK.

### Changed

- Replace per-frame capture heap allocations with a fixed `CaptureLease` slot pool, persistent DMA mappings, fused L1 disparity-to-depth lookup tables, and 8-wide NEON invalid-ignoring `3x3` and `5x5` median filters.
- Encode unrectified camera previews directly from planar YUV420, bound local frame-server wire caching to 24 MiB, and unify JSON configuration parsing on `nlohmann_json`.

### Fixed

- Enforce universal `cv::getValidDisparityROI` border invalidation across all stereo matchers and remove sentinel-bleeding internal disparity blurs.
- Self-heal legacy calibration transaction journal ownership and permissions on startup while preserving existing validated per-unit calibration bundles across upgrades.
- Harden gateway socket `accept4` error handling, preserve forward-predicted EMA history across knee-safe stereo auto-exposure steps, and remove unused GPU rectification and in-process IPC code.

## [v0.2.0-beta.2] - 2026-12-21

### Added

- Add live side-by-side raw stereo preview (`raw_stereo`) and read-only ChArUco corner detection (`/api/v1/calibration/detect`) with real-time corner overlay, 4+4 outer-corner target rectangles, and hands-free auto-capture in the browser calibration view.
- Add read-only Raspberry Pi 5 SoC temperature, CPU frequency, and throttle telemetry to live health status and the Monitor Signals strip.
- Add `nuvoctl calibrate` terminal workflow and allow `nuvo-depth-calibration` to run alongside `nuvo-depth-minimal` without installing the web console.
- Package the standalone C++20 client SDK (`libnuvo-depth-client-dev`) with a runnable quickstart example and add optional `--uncalibrated-raw-only` capture mode and CSI camera-swap configuration support.

### Changed

- Redesign the web console into Monitor, Calibrate, Outputs, and System views with colour-mapped depth/disparity previews, metric scale bars, declared invalid-pixel hatching, compact calibration capture logs, and clean retryable solve errors.
- Relax Raspberry Pi 5 libcamera compatibility bounds for libcamera 0.8+ and modernize `raspi-utils-dt` packaging dependencies.

### Fixed

- Mark `tools/calibration/nuvo_calibration.py` executable in source control and allow `nuvo-gateway` to launch readable `.py` calibration scripts via `/usr/bin/python3` when needed.
- Fix wide-angle barrel distortion solving in the ChArUco calibration solver using a compact non-folded rational initializer for outlier rejection and model selection.
- Harden native runtime IPC, local frame server session scoping, C++ SDK framing/HTTPS transport, and calibration activation/rollback timeouts.

## [v0.2.0-beta.1] - 2026-12-19

### Added

- Add live side-by-side raw stereo preview (`raw_stereo`) and read-only ChArUco corner detection (`/api/v1/calibration/detect`) with real-time corner overlay, 4+4 outer-corner target rectangles, and hands-free auto-capture in the browser calibration view.
- Add read-only Raspberry Pi 5 SoC temperature, CPU frequency, and throttle telemetry to live health status and the Monitor Signals strip.
- Add `nuvoctl calibrate` terminal workflow and allow `nuvo-depth-calibration` to run alongside `nuvo-depth-minimal` without installing the web console.
- Package the standalone C++20 client SDK (`libnuvo-depth-client-dev`) with a runnable quickstart example and add optional `--uncalibrated-raw-only` capture mode and CSI camera-swap configuration support.

### Changed

- Redesign the web console into Monitor, Calibrate, Outputs, and System views with colour-mapped depth/disparity previews, metric scale bars, declared invalid-pixel hatching, compact calibration capture logs, and clean retryable solve errors.
- Relax Raspberry Pi 5 libcamera compatibility bounds for libcamera 0.8+ and modernize `raspi-utils-dt` packaging dependencies.

### Fixed

- Fix wide-angle barrel distortion solving in the ChArUco calibration solver using a compact non-folded rational initializer for outlier rejection and model selection.
- Harden native runtime IPC, local frame server session scoping, C++ SDK framing/HTTPS transport, and calibration activation/rollback timeouts.

## [v0.1.1-beta.10] - 2026-11-02

### Fixed

- Reduce native startup dependencies with a lightweight configuration preflight shared by full and minimal installations.
- Bound trigger configuration queries to five seconds and report each preparation stage with flushed monotonic timestamps.

### Added

- Report available SD/MMC error counters in read-only diagnostics so recovered storage timeouts remain visible.
- Document the investigated Pi 5 storage stalls and provide an optional, device-specific SD high-speed compatibility overlay source without enabling it during installation.

## [v0.1.1-beta.9] - 2026-10-28

### Added

- Acquire native depth, validity and matching geometry through a standalone C++ client over the local socket, verified HTTPS or NVR1 replay, preserving capture identity and calibration authority.
- Connect same-Pi ROS 2 containers using native runtime and numeric access-group discovery from the minimal installation.
- Validate and activate an explicitly supplied compatible per-unit calibration bundle through the native control service, with verified fresh frames and rollback on failure.
- Receive associated numeric measurements and encoded pictures together, with Python preview and paired-output examples.

### Changed

- Organize the console into Overview, Live view, Outputs and Device, with clear shared-setting scope, visible preview state and demand-driven encoding.
- Select application delivery by Ethernet, USB 2.0 or WLAN, with separate permission for raw and numeric data over Wi-Fi.
- Stabilize shared stereo exposure updates and reduce unnecessary image conversion, remapping and retained frame memory.

### Fixed

- Preserve the native runtime directory across service restarts so existing container mounts can receive replacement sockets.
- Reject malformed or contradictory measurement metadata and verify explicit calibration confirmation against the active native run.
- Preserve existing device identity, validated per-unit calibration and provisional beta 5 geometry during upgrades; an upgrade alone does not require recalibration.

## [v0.1.1-beta.8] - 2026-10-22

### Fixed

- Verify supplied calibration through the shared activation transaction and restore the previous selection on startup failure.
- Report malformed calibration/status state with an actionable unavailable result.
- Preserve minimal preview and validated calibration policies during upgrades, including stopped services.
- Keep deliberately disabled capture disabled when an old validated status file remains, and separate stopped-service state from activation verification.
- Bound public-release discovery and handle unusable IPv6 paths without changing device network settings.
- Preserve committed configuration on storage errors and allow retries after a process crash.
- Release finished SDK sessions without interrupting other clients and report session-capacity failures accurately.
- Keep the two-thread CPU baseline, preserve validated per-unit bundles and reuse unchanged beta 5 shared geometry with provisional authority.

### Added

- Guide the first fresh depth sample in the console and Python quickstart, retaining original frame identity, validity and calibration metadata.
- Show consistent calibration readiness and next actions in installation, console and CLI.
- Import compatible existing per-unit calibration on full and minimal with dry-run validation, transactional activation and rollback.
- Follow one centrally approved public release in rolling installers, keeping future upgrades independent of README command edits.
- Export allowlisted read-only diagnostics from the console and terminal, with installed-version and supported upgrade guidance.
- Run Python depth, pixel, display, stream, recording and replay examples and a public C decoder example.
- Reproduce host dependencies and exercise native, SDK and rendered-browser checks continuously.

## [v0.1.1-beta.7] - 2026-10-22

### Added

- Guide the first fresh depth sample in the console and Python quickstart, with original calibration and frame metadata retained in saved output.
- Show the same calibration readiness, explanation and next action in installer completion, console and terminal status.
- Import compatible existing calibration bundles in both full and minimal installations with dry-run validation, verified activation and rollback.
- Require an explicit provisional-preview choice on fresh installations and keep advanced calibration parameters expandable.

### Fixed

- Resolve rolling installers through one explicitly approved public release, keeping unreleased candidates separate from installation recommendations.
- Align supported-platform prerequisites, automatic HTTPS connection instructions and the Balanced starting recommendation.
- Preserve validated per-unit calibration and the unchanged beta 5 geometry through reinstalls and upgrades; keep shared geometry provisional.
- Restore the previous bundle and capture policy after failed or interrupted calibration activation.

## [v0.1.1-beta.6] - 2026-10-21

### Added

- Offer a minimal Raspberry Pi 5 package using the existing native depth pipeline with raw depth output.
- Configure the minimal installation over SSH with an interactive terminal wizard and `nuvoctl` commands.
- Capture float depth, validity masks and metadata, or stream raw frames from the terminal.
- Provide separate signed bundles and version-pinned install scripts for the full appliance and minimal raw depth profiles.

### Changed

- Keep the full appliance installation available with its existing browser interface and setup workflow.
- Omit the browser interface, network setup, SDK, calibration tools and encoder from the minimal installation.

## [v0.1.1-beta.5] - 2026-10-21

### Changed

- Open the HTTPS console directly without a browser password, setup code, or owner-password prompt.
- Install and reinstall without creating browser credentials; preserve existing device identity, calibration and network settings.
- Process independent image and depth subscriptions on separate bounded workers.
- Reuse bounded frame buffers and draw only visible live canvases.

### Fixed

- Restore browser sessions automatically after expiry or a gateway restart while retaining origin and CSRF checks.
- Reject stale encoded captures after startup or reconnect and wait for fresh output.
- Accept encoded frames with the device's canonical UUID format during startup.
- Keep image delivery current when an older depth result finishes.
- Report completed depth output separately from image-only publications.

### Removed

- Retire the parked pipeline editor, parallel legacy Python processor and its private output libraries.
- Replace photographic demo placeholders with waiting and disconnected live-view states.

## [v0.1.1-beta.4] - 2026-10-19

### Changed

- Combine installation downloads into one signed package bundle.
- Support terminal questions and masked input with the curl installer.

## [v0.1.1-beta.3] - 2026-10-19

### Fixed

- Accept browser-normalized hostnames when confirming a Wi-Fi connection.
- Save and verify the Wi-Fi country before starting the setup hotspot.
- Display hotspot recovery errors and check the boot configuration earlier.

## [v0.1.1-beta.2] - 2026-10-19

### Fixed

- Normalize release asset filenames before signing the installation manifest.
- Pin the tested camera libraries and preserve setup state during reinstall.
