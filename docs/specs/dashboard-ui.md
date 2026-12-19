# Device console UI specification

Status: implemented in `web/` (console layout v2) against the `0e9dad3` backend
contracts (`value_mapping`, `raw_stereo`, live `/api/v1/calibration/detect`,
4+4 outer-corner coverage + `capture_summaries`, and optional SoC health
telemetry). Optional telemetry rows remain hidden when a runtime omits them.

## Intent

The console is a bench instrument for one stereo camera. The picture is the
primary object; settings are a dense column of labels and values; time-based
signals run underneath the picture. Colour encodes state, never category.

The console must remain truthful about three scopes:

| Scope | Meaning | Where it appears |
| --- | --- | --- |
| This view | Affects only this browser tab | Top of the settings rail, viewport toolbar right |
| Device | Affects every client of this camera | Below the "Device — all clients" rule in the rail; view buttons marked `device-wide`; System page |
| My application | Generates code; changes nothing on the device | Outputs page |

Scope is communicated by placement and one label, not by repeated prose.

## Information architecture

Four top-level tabs in the header. The former Overview page is removed; its
content is redistributed to the header (identity and status), the Monitor
setup strip, and the signal strip.

| Tab | Section id | Content |
| --- | --- | --- |
| Monitor | `monitor` | Viewport, settings rail, signal strip, first-run setup strip |
| Calibrate | `calibrate` | Positioning preview, session, coverage, capture log, results, activation |
| Outputs | `outputs` | Application output recipe and connection code |
| System | `system` | Software, diagnostics, delivery permissions, shared picture quality, preview encoder |

Legacy deep links continue to resolve:

| Legacy hash | Opens |
| --- | --- |
| `#overview`, `#viewer`, `#exposure`, `#presets`, `#algorithm` | Monitor (scrolls to the named rail section when it exists) |
| `#network` | Outputs |
| `#device`, `#streaming`, `#diagnostics`, `#recovery` | System (scrolls to the section) |
| `#calibration` | Calibrate |

Unknown hashes land on Monitor.

## Header (48 px desktop)

Left to right: brand mark, four text tabs (active tab underlined in the accent
colour, no background fill), then an identity cluster aligned right:

| Item | Source | Notes |
| --- | --- | --- |
| Device name | `setup/status.display_name` | Plain text |
| Software | `diagnostics.versions` (fetched once per session) | `—` until loaded |
| Link | `capabilities.connection` path and `local_address` | e.g. `ETH 192.0.2.10` |
| Calibration | `health.calibration_sha256` (first 8 hex) and readiness label | Word coloured: green accepted, amber provisional or needed, red unavailable |
| Connection | Health poll result and age | `Live`, `Stale` (no successful poll for 6 s), `Capture down` (setup reachable, health failing), `Offline` |

No glowing dots. At widths below 800 px the tabs move to a second row and the
identity cluster shows only calibration and connection.

## Monitor

```
┌────────────────────────────────────────────┬───────────────────┐
│ setup strip (only while setup incomplete)  │ This view         │
│ view buttons · other source  device-wide   │  preview rate     │
│ ┌────────────────────────────────────────┐ │  row guides       │
│ │ viewport (square corners)        scale │ │  colour map       │
│ └────────────────────────────────────────┘ │ Device — all ──── │
│ footer: seq · age · codec · size · rate    │  depth profile    │
├────────────────────────────────────────────┤  capture rows L│R  │
│ signal strip: compute, stages, depth rate, │  matcher rows     │
│ exposure L/R, frame gaps, SoC              │ ▌N changes  Apply │
└────────────────────────────────────────────┴───────────────────┘
```

Grid: `minmax(0,1fr) 360px`. Below 1100 px the rail stacks under the signal
strip.

### Setup strip

Shown while connection or capture is not complete, while calibration readiness
is `calibration_needed` or `unavailable`, or while setup reports a reboot,
capture error or error. One line: four step labels with status words
(Connection, Capture, Depth profile, Outputs) followed by the setup phase text.
No numbered circles.

### Viewport

* View buttons map to the shared encoder source: Left → `left_color`,
  Right → `right_color`, Pair → `rectified_stereo_rgb`, Disparity →
  `disparity`, Depth → `depth`. The "Other source" selector exposes every
  encoder source. The group carries a `device-wide` label.
* When another client is consuming the preview (aggregate
  `preview_demand_cadence_hz` exceeds this browser's own requested rate), a
  view change asks for inline confirmation in the toolbar before writing the
  shared encoder. This is a heuristic; the runtime does not report client
  counts.
* Row guides: horizontal lines every 32 image rows, toggled in "This view".
  Intended for the rectified Pair view.
* Depth and disparity are colour-mapped in the browser (viridis default,
  inferno, grey) so the shared encoder is untouched. A vertical scale bar with
  labels sits at the right edge. Depth ticks: 0.5, 1, 2, 4, 8, 12 m.
* Invalid pixels are drawn as a dark hatch only when the frame metadata
  declares the reserved invalid code (see [Preview value encoding](#preview-value-encoding)).
  Older runtimes that do not declare it render without an invalid overlay.
* Empty state: black viewport, one line of plain reason text in the top-left.
* Footer, one line, monospace numerals: frame sequence, age, codec and size,
  received/requested rate, followed by `Preview · 8-bit, lossy · not a
  measurement` for depth and disparity, and the calibration readiness word.

### Settings rail

* Rows are 28–32 px: label left, value right in monospace, unit in muted
  11 px. Inputs render as values until hovered or focused.
* Left/right telemetry shares one row split by a thin rule (`4000 │ 4000 µs`).
  Exposure differing by more than 1 % or gain by more than 0.02× turns the row
  amber and shows the difference.
* A changed row carries a 2 px amber bar on its left edge.
* One apply bar at the bottom of the rail shows the pending count per section
  (Capture, Matcher) with Discard and Apply. Apply submits every dirty form;
  each section's status line then reports the device confirmation, e.g.
  `Applied · configuration epoch 41` or `Saved · waiting for camera
  confirmation`.
* Depth profile is a selector at the top of the device block with the
  catalogue description as one line underneath. Choosing Custom scrolls to the
  matcher rows.
* Advanced groups (auto exposure limits, auto response, white balance,
  validity, speckle, compute) are one level of disclosure, separated by rules.

### Signal strip

Rows share one 60 s time axis and one hover cursor; hovering any trace shows
the value at that time in every row's readout.

| Row | Source | Readout |
| --- | --- | --- |
| Compute | `processing_ms` per newly published frame | latest, p95, budget difference against the analysis target |
| Stages | `rectification_ms`, `stereo_preprocess_ms`, `stereo_match_ms`, `stereo_postprocess_ms`, remainder | one stacked bar, largest stage named |
| Depth rate | published-frame delta between polls | fps |
| Exposure L/R | `left/right_reported_exposure_us` | two lines |
| Frame gaps | `left/right_sensor_sequence_gaps`, `publication_sequence_gaps` | cumulative and change in window; publication skips labelled as requested |
| SoC | `soc_temperature_c`, `throttle_flags`, `cpu_frequency_mhz` (hidden when absent) | temperature trace, clock MHz, throttle words |

## Calibrate

Two columns: side-by-side raw stereo positioning preview with a 1:1 vector
overlay (left), and the session column (right). The session column holds the
board summary line, a single "Board and thresholds" disclosure containing every
geometry and threshold field (no nested disclosures), Auto-capture, manual
Capture (`Space`), Solve, Chime toggle, next-pose hint, qualification counts,
3 × 3 coverage grid, 2 × 4 outer-corner table, and compact capture log.

* Positioning preview defaults to `raw_stereo` (`1456 × 544` unrectified
  side-by-side monochrome), with single-camera mono/colour fallbacks. Applying
  a positioning source remains an explicit device-wide action.
* While a session is active and the preview is visible and unpaused, the
  browser polls `GET /api/v1/calibration/detect?session=<id>` (~4 Hz, single
  in-flight request, paused during capture and solve) and draws crisp vector
  overlays on `<canvas id="calibrationOverlay">`:
  * **4 + 4 outer-corner target rectangles** (`TL`, `TR`, `BL`, `BR` on Left
    and Right using `coverage.corner_box`: 18 % × 19 %, target 8 corners per
    box), amber while `< target` and green once `>= target`, with `n/8` labels.
  * **Live ChArUco corner detections**: shared corners (`common_ids`) and board
    hull drawn green when `ready_to_capture` and steady, amber when gated
    (duplicate, low corners, blur/exposure, or moving); single-camera corners
    drawn in muted blue-grey.
  * **Steadiness hold bar**: thin 3 px bar along the viewport bottom showing
    continuous steady duration (matched corner-ID motion ≤ 1.8 px for 400 ms).
* **Auto-capture** triggers the authoritative `POST /api/v1/calibration/capture`
  once the steadiness hold reaches 100 % (with a 750 ms post-capture cooldown),
  plays an optional Web Audio accept/reject chime, and automatically pauses
  once `accepted_pairs >= required_pairs`, `coverage.score >= minimum_coverage`,
  and all 8 outer-corner boxes meet their target. Manual capture (`Capture pair`
  or `Space`) remains available at any time.
* Dynamic single-line next-pose hint prioritizes uncovered outer corners
  (`TL`/`TR`/`BL`/`BR`), then missing distance bands (`near`/`mid`/`far`), then
  uncovered 3 × 3 cells, then remaining pair count.
* Coverage grid is 3 × 3, shaded by `coverage.cell_counts` (authoritative
  across page reloads).
* Capture log table reads `capture_summaries` (up to 40 entries, bounded within
  the 64 KiB system-agent limit) and displays index, result, shared corners,
  and either the rejection reason or board position and max radius.
* Solve failures display `status.last_error.message` cleanly in an inline
  banner; Solve remains retryable after adding captures.
* Results table: Metric · Value · Limit · Result, including the `Lens domain`
  invertibility audit (`validation.lens_domain_audit`).
* Activation shows the currently active calibration hash and readiness beside
  Activate and Roll back.

Deferred: per-capture filmstrip thumbnails (not required alongside the live
overlay, latest annotated left/right detections, and `capture_summaries`).

## Outputs

Task and connection choices are segmented controls. "You will receive" is a
table: Product · Grid · Type · Rate, plus an estimate line. Connection code
appears beneath with Copy. Delivery permissions and shared picture quality
live on System.

## System

Plain sections separated by rules: Software (installed versions, approved
update command), Diagnostics, Delivery permissions, Shared picture quality,
Preview encoder.

## Visual system

| Token | Value |
| --- | --- |
| Radius | 2 px on buttons and inputs only; 0 on panels, viewport, tables |
| Separation | 1 px rules; two surface levels (page, rail/strip); no shadows |
| Type | Hanken Grotesk; 11 / 12 / 13 / 15 / 20 px. Numerals in the system monospace stack with tabular figures |
| Accent | One blue, interactive and focus only |
| State | green live/pass, amber stale/pending/provisional, red fault/fail, grey idle |
| Motion | None on values. Stale values dim and show their age |
| Icons | None on headings or rows |

Excluded on purpose: glowing status dots, KPI tile rows, icon-per-heading,
category colour chips, tracked uppercase eyebrows, pill-shaped controls,
backdrop blur, numbered step cards, centred illustrated empty states.

## Preview value encoding

Depth and disparity encoder sources map measurements to 8-bit codes before
compression:

| Code | Meaning |
| --- | --- |
| 0 | Invalid (non-finite measurement) |
| 1–7 | Unused guard band so lossy compression cannot turn valid pixels into "invalid" |
| 8–255 | Linear map of the measurement |

Depth: code 8 = 12.2 m (and farther), code 255 = 0.2 m (and nearer).
Disparity: code 8 = 0 px, code 255 = accepted maximum disparity.

Encoded frame metadata for these sources declares the mapping as flat scalars:

```json
{"value_mapping":"invalid0_linear8_255","value_unit":"m",
 "value_at_min_code":12.2,"value_at_max_code":0.2}
```

The browser treats decoded codes below 4 as invalid only when
`value_mapping` is present. The preview remains unsuitable for measurement.

## Health telemetry fields

Optional fields in `/api/v1/health`. The console hides the SoC signal row when
a runtime omits them and renders the temperature trace, clock frequency, and
throttle words whenever present.

| Field | Type | Meaning |
| --- | --- | --- |
| `soc_temperature_c` | number | SoC temperature in °C |
| `throttle_flags` | integer | Raspberry Pi `get_throttled` bitmask |
| `cpu_frequency_mhz` | number | Current ARM core frequency |

`throttle_flags` bits: 0 under-voltage now, 1 frequency capped now,
2 throttled now, 3 soft temperature limit now, 16–19 the same conditions since
boot.
