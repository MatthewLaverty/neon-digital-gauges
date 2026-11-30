# Cluster behaviour spec (owner, 2026-10-22)

Settings named in `code` live in `config/cluster-config.md`. All items are owner-confirmed as of 2026-10-22.

## 1. Selection cue on the cluster screens
- **When:** the knob lands on a stop. The matching cluster screen draws a border in redline red (the active palette's redline tick colour, owner confirmed: day 232,77,61, night 240,5,50). The border pulses between 8 px and 4 px wide (`cue_width_max_px`, `cue_width_min_px`, period `cue_pulse_ms`, configurable, default 1 s: owner confirmed).
- **Where:**
  - Round gauges: just inside the visible aperture of the overlay, so the full ring is seen. The border follows the overlay opening, not the panel edge (owner confirmed).
  - Temp and fuel share the 5" board; each gets its own ring.
  - ODO/TRIP stop: a rounded rectangle around the readout and its ODO/TRIP legend on the tach screen (`cue_odo_corner_radius_px`, `cue_odo_padding_px`).
- **Stops:**
  - No action for 5 s after a selection (`cue_idle_timeout_ms`).
  - 2 s after a tap or hold commits (`cue_after_action_ms`).
  - Turning to another stop moves the cue and restarts its 5 s.
- **Resume:**
  - The knob is used again 10 s or less after the cue ended (`cue_resume_window_ms`): selection starts on the last gauge.
  - Otherwise it starts at the first stop in `select_order`.
  - The first turn or press after a timeout only shows the cue on the starting stop and doesn't advance (owner confirmed).
- **Order:** `select_order`. The default is left to right across the cluster: temp, fuel, speedo, tach, ODO/TRIP. This changes the knob demo's order (temp, fuel, tach, ODO/TRIP, speedo).
- **Knob screen:** the cue is not mirrored to the knob screen.
- **Alerts:** a gauge that is flashing an alert keeps its flash. The cue is drawn over the flash, and face changes stay locked (owner confirmed) (`alert_lock_controls`).
- **CAN:** the hub drives the cue. 0x6A1 byte 4 = cued stop (0xFF = none), byte 5 = cue phase sequence.

- **CAN check (2026-11-29):** the ODO/TRIP stop has a third tap position after ODO and TRIP. It sets 0x6A1 byte 0 bit 5. The 5" switches to a live CAN monitor (every ID heard, its rate, age and data, plus the controller error counters, and whether the Haltech, hub and knob are heard). The knob shows its own CAN face (bus state, frames per second, hub heard, error counters). Tap again to go back to ODO. Not saved, so a restart always comes back on ODO. On the bench, holding a finger on the 5" for 2 s does the same without the knob. The 5" BOOT button can't be used for this because GPIO0 is an LCD data line on that board, and RESET only restarts the board.
- **Wake gate (changed 2026-11-29):** only the first input after the knob screen has gone to sleep (15 s) is swallowed as a wake. Swallowing the first input after every cue timeout (2-5 s) felt like lag on the bench. `WAKE_ONLY_FROM_SLEEP 0` in `knob_main.ino` restores the old rule.
- **Hold on ODO/TRIP:** resets the trip only while TRIP is shown (the demo reset it from ODO too).

## 2. State persists across restarts
- **What is saved:** the last-used configuration, saved in the hub's flash (NVS):
  - each gauge's face (coolant/oil, fuel/E85, rpm/boost, speedo/data)
  - the speedo data order
  - ODO vs TRIP on the readout
  - the trip offset
  - the last knob stop
- **When:** 2 s after the last change, and again during the shutdown hold. Rare writes, so flash wear isn't a concern.
- **Night mode:** not saved; it always comes from the park-lamp input.
- **Alerts:** a face forced by an alert is not saved. The pre-alert face is.

## 3. Settings file
`config/cluster-config.md` holds every user-adjustable setting: alerts, order, startup animation, timings, thresholds and brightness. It is plain Markdown tables. The hub reads it at boot and falls back to built-in defaults for anything missing.

## 4. Selector knob
- **Key-on:** mirrors the startup art (`knob_startup_art`).
- **Sleep:**
  - Screen off if there's no interaction within 15 s of key-on (`knob_sleep_no_use_ms`).
  - Screen off 15 s after the last interaction (`knob_sleep_after_use_ms`).
- **Wake:** any turn, tap or hold. The waking input only wakes the knob and starts the cue; it doesn't also act (owner confirmed).
- **Saving power:** asleep, the backlight is off. The knob keeps listening on CAN and to the encoder.

## 5. Brightness
- **Per-screen peak:** `peak_brightness_tach`, `peak_brightness_speedo`, `peak_brightness_5in` and `knob_peak_brightness` let the screens be matched. Sent in 0x6A4.
- **Night:** the dash dimmer sets it (`firmware/hub/dimmer.h`); each screen scales the dimmer value by its own peak.
- **Day:** `day_brightness`.
- **Colour balance:** per-screen colour balance is deferred (owner).
- **5" board caveat:** the Waveshare 5" backlight is on/off only. Without the R21 mod, or a board with PWM backlight, the 5" can't follow the dimmer or its peak.

## 6. Startup art (assets in progress)
On the center large screen (`startup_art_screen = center`), about 2 s total (`startup_art_ms`). The center screen is the speedo today. The owner may move the tach there, so the art follows whichever gauge sits in the center position (`center_gauge`), not a named gauge:
1. Fade up from black to the first-gen Neon logo.
2. The second-gen logo drops onto it and replaces it.
3. The third-gen logo drops on and replaces it.
4. Flare to a vignetted white.
5. Collapse back to the ACR logo over black.

Then fade to black and up to the gauges within about 2 s more (`startup_to_gauges_ms`). The knob mirrors the sequence. All the other cluster screens stay black during the art, then fade up to the gauges together with the center screen (owner confirmed).

- **Resolution:** the art is authored for the center panel (800x800 if it is the 3.4C) and scaled down for the knob (240x240).

- **Sync:** the hub sends a start trigger (0x6A1 byte 2 bit 2) once it is up, so the center screen and the knob start together. A screen that hears nothing within 1.5 s of power-up starts on its own.
- **Skip:** `startup_art = false` goes straight to the gauges. If the key is cycled during the shutdown fade, the screens fade straight back up without the art (owner confirmed).

## 7. Shutdown
- **Fade:** no art; every screen fades to black over 1 s (`shutdown_fade_ms`).
- **Power:** this needs power management. If the cluster runs from an ignition-switched feed, power disappears the moment the key turns, before any fade or save.
- **Fix (proposed, see `docs/bench/POC-WIRING.md`, "Power latch"):**
  - Feed the cluster from constant battery through a relay.
  - The relay is held on by either the ignition feed or a hub "hold" pin.
  - The hub senses ignition on GPIO7 through an optocoupler.
- **Key-off sequence:**
  1. The hub sees key-off (100 ms debounce) and sends shutdown (0x6A1 byte 2 bit 1).
  2. The screens fade.
  3. The hub saves state and waits `shutdown_hold_ms` (1.5 s).
  4. The hub drops the hold pin.
- **Draw:** zero when off. It also keeps the screens from browning out if the ignition feed sags.
- **Software fallback:** if the latch isn't built, the hub can treat 0.5 s of CAN silence from the Haltech as key-off. But by then the screens may already have lost power, so the fade isn't guaranteed.

## 8. Gauge screen timing (2026-10-25)
- **Refresh:** the 480x480 RGB-panel gauges refresh at about 60 Hz (`gauge_panel_pclk_hz`).
- **Frame rate:** the needle is drawn at a locked 30 fps by default (`gauge_fps_lock`; 60 or unlocked optional), in step with the panel.
- **Renderer:** shared, in `firmware/gauge/needle_render.h`.
- **Flash writes:** gauge boards never write to their own flash while the screen is running, because the RGB LCD stops while the flash cache is off. The one exception is caching 0x6A4 settings, which happens only after the shutdown fade. The hub owns persisted state.
- **Board init (Waveshare 2.8C and any board with the TCA9554 expander):** the onboard buzzer on EXIO8 must be switched off before the expander pins become outputs (latch 0x7F, then EXIO8 low). The cluster's only audible alert is the hub's TMX-12S.
