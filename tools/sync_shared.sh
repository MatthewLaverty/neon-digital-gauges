#!/bin/sh
# Copy shared code into the Arduino sketch folders (Arduino can't include files outside the sketch folder).
# Run after editing anything in firmware/gauge/ or firmware/hub/*.h. `sh tools/sync_shared.sh --check` fails if a copy is out of date.
cd "$(dirname "$0")/.." || exit 1
status=0
sync() {   # sync <src dir> <dst dir> <files...>
  src=$1; dst=$2; shift 2
  for f in "$@"; do
    if [ "$CHECK" = 1 ]; then cmp -s "$src/$f" "$dst/$f" || { echo "out of date: $dst/$f"; status=1; }
    else cp "$src/$f" "$dst/$f"; echo "copied $f -> $dst"; fi
  done
}
[ "$1" = "--check" ] && CHECK=1
G=firmware/gauge
sync $G firmware/tach-demo/tach_demo needle_render.h can_bus.h cluster_frames.h haltech_can.h
sync $G firmware/five-inch/five_inch needle_render.h can_bus.h cluster_frames.h haltech_can.h
sync $G firmware/knob/knob_main can_bus.h cluster_frames.h
sync $G firmware/hub/hub_main can_bus.h cluster_frames.h haltech_can.h
sync firmware/hub firmware/hub/hub_main alerts.h alerts_config.h buzzer.h dimmer.h park_lamp.h
exit $status
