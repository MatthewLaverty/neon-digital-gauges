# Speedo sketch (2026-11-30)
`speedo_main/` builds for the Waveshare ESP32-S3-Touch-LCD-2.8C (480x480, layout test on the screen we have) or the ESP32-P4-WIFI6-Touch-LCD-4C (720x720, the real O100 speedo opening). Tools > Board picks it. Settings, wiring and bench steps: `firmware/CLUSTER-FIRMWARE.md`.

Art: `python3 tools/alt-faces/export_round_art.py speedo 2.8c` and `... speedo 4c` write `speedo_art_480.h` / `speedo_art_720.h`. The Waveshare 2.8C driver files and the shared headers are copies; run `sh tools/sync_shared.sh` after editing the originals.
