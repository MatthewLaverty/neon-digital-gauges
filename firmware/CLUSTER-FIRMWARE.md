# Cluster firmware: flash and test over USB (2026-11-29)

Four sketches, one per board. The hub holds all the state, the knob sends events, and the screens follow the hub. Each board also works on its own: with nothing on the bus, the tach and 5" run their demo needles, and the knob works locally like the demo.

| Board | Sketch folder | What it does |
|---|---|---|
| Hub, ESP32-S3-DevKitC-1 | `firmware/hub/hub_main` | Reads the Haltech, knob, park lamps, dimmer and ignition. Sends faces, night, brightness, cue, odometer/trip and alerts. Drives the buzzer and saves state |
| Knob, CrowPanel 1.28" | `firmware/knob/knob_main` | Selector UI. Sends tap/hold/select to the hub and shows the hub's faces. ODO/TRIP stop: ODO, TRIP, CAN CHECK |
| Tach, Waveshare 2.8C | `firmware/tach-demo/tach_demo` | Needle from Haltech 0x360, night, brightness, shutdown fade, cue ring, live ODO/TRIP readout and its cue box |
| 5", Waveshare ESP32-S3-Touch-LCD-5 | `firmware/five-inch/five_inch` | Temp and fuel needles, coolant/oil and level/ethanol faces, lamps, cue boxes. CAN CHECK monitor |

## Software (all boards)
Use Arduino IDE 2 with "esp32 by Espressif Systems" 3.3.x. Libraries (Library Manager): **LovyanGFX** for the knob and 5", and **AnimatedGIF** for the tach. Unzip and open the `.ino` file. Keep every file in its folder; the shared `.h` files are copies made by `tools/sync_shared.sh`.

## Tools menu

| Setting | Hub | Knob | Tach | 5" |
|---|---|---|---|---|
| Board | ESP32S3 Dev Module | same | same | same |
| USB CDC On Boot | Enabled | Enabled | Enabled (required: the CAN pins are the UART pins) | Enabled |
| Flash Size | 16MB | 16MB | 16MB | 16MB (8MB if your board is the 8 MB version) |
| PSRAM | OPI PSRAM (N16R8) | OPI PSRAM | OPI PSRAM | OPI PSRAM |
| Partition Scheme | Default | Default | **Custom** (`partitions.csv`) | Default (sketch is about 0.95 MB) |

To upload, plug the board in over USB-C and click **Upload**. If the port doesn't show or the upload fails, hold **BOOT**, tap **RESET**, release BOOT, upload again, then press RESET. Compile-checked with esp32 core 3.3.12. None of it has run on hardware yet.

## Bench test, in order
1. **Hub alone.** Open the Serial Monitor at 115200. You should see `hub ready: CAN up` and a status line once a second. With no other node on the bus, the `fail` count climbs and the controller goes error-passive. That's normal, because nothing ACKs.
2. **Add the tach.** Its status line should show `hub ok`. The park-lamp switch on GPIO2 should flip the tach to night within about 0.3 s. Type `s2` into the hub's Serial Monitor (select the tach) and a red ring should pulse for 5 s. Type `s3` and a box should pulse around the readout. Type `t3` and the readout should switch to TRIP.
3. **Add the 5".** Night should follow the switch. Type `s0` and `s1` for the cue boxes, `t0` for the oil face, and `t1` for the ethanol face. Type `t3` until the readout passes TRIP: the next tap is CAN CHECK, and the 5" switches to the monitor list.
4. **Add the knob.** Turning should move the cue across temp, fuel, speedo, tach and ODO/TRIP. Tap should change faces on the screens. On ODO/TRIP, tap cycles ODO, TRIP, then CAN CHECK. The first turn after 5 s idle only re-shows the cue; it doesn't move.
5. **Haltech data.** Without the ECU, the needles run their demo (tach drive cycle, 5" slow sweep). With a USB-CAN adapter, `tools/bench/fake_haltech.py` drives them.

The hub's Serial Monitor takes these commands (one per line): `t<stop>` tap, `h<stop>` hold, `s<stop>` select (stops: 0 temp, 1 fuel, 2 tach, 3 ODO/TRIP, 4 speedo), `n` night toggle, `o123416` set the odometer.

## Things to know
- **Termination.** Every Waveshare SN65HVD230 board has a fixed 120 ohm resistor. With the knob's board added mid-bus, there are three: about 40 ohm instead of 60. Short bench wires usually still work. Watch the TEC/REC counters on the CAN CHECK screen: they should stay at 0 with everything powered. For the car, the knob's transceiver should have no terminator. That needs a transceiver board without the resistor (or with a jumper), not a modified cable.
- **Tach boot noise.** At reset, the ESP32-S3 ROM prints boot text on GPIO43, which is the tach's CAN TX. That puts a few milliseconds of garbage on the bus at tach power-up. Other nodes log an error frame or two and recover. It's harmless, but it is why the counters may tick once at power-up.
- **5" backlight** is on/off only (CH422G DISP). The dimmer and shutdown fade can't dim it. It switches off at the end of the fade.
- **Placeholders to set:** coolant needle scale C 100 F / H 260 F, oil C 100 F / H 320 F, and tank 47.3 L (12.5 gal). These are at the top of `five_inch.ino`. The hub uses the `config/cluster-config.md` defaults built in; reading that file at boot is not implemented.
- **Not done yet:** tach boost face, alert flashing on the screens (the hub computes and sends it, and drives the buzzer), startup-art sync, and the knob's startup art.
- **5" orientation:** the art assumes the board is mounted upright in landscape. If the panel is upside down in the frame, the exporter (`tools/five-inch/export_5in_art.py`) needs a flip.
