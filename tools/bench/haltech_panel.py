"""Live Haltech injector: a window with a slider and an on/off switch per channel, sending the same frames as
fake_haltech.py (Haltech ECU Broadcast CAN Protocol, docs/CAN-MAP.md; 1 Mbit/s, big-endian, 8-byte frames).
pip install python-can pyserial        (tkinter ships with the python.org Mac installer)
python haltech_panel.py /dev/cu.usbmodemXXXX      (ls /dev/cu.* to find it; COMx on Windows)
python haltech_panel.py --virtual                  no adapter, to try the window
- Each channel: tick "send" to transmit it, untick to stop that frame (the gauge then falls back as if the ECU
  stopped sending it). "sweep" moves the value on its own; untick and drag the slider to hold a value.
- Coolant and oil temp share frame 0x3E0: untick both to stop it; untick one and it sends 0 K for that one
  (reads like a failed sensor).
- CEL and decel-cut are tick boxes in the flags frame 0x3E4.
- Trip Meter 1 (0x6F6) is integrated from the speed slider, so the hub odometer counts while speed is sent.
- Close the window (or Ctrl-C) to stop; the adapter is closed and leaves the bus. Quit can.viewer first: only one
  program can hold the adapter.
Alert thresholds the hub uses: firmware/hub/alerts_config.h."""
import sys, time, math, struct, argparse, can, tkinter as tk

ap = argparse.ArgumentParser(); ap.add_argument('port', nargs='?', default=''); ap.add_argument('--virtual', action='store_true')
a = ap.parse_args()
if not a.virtual and not a.port: sys.exit('give the adapter port, e.g. /dev/cu.usbmodem1234, or --virtual')
bus = can.interface.Bus(interface='virtual', channel='bench') if a.virtual else \
      can.interface.Bus(interface='slcan', channel=a.port, bitrate=1000000)
def send(i, data): bus.send(can.Message(arbitration_id=i, data=data.ljust(8, b'\0'), is_extended_id=False))
K = lambda f: int(10 * ((f - 32) / 1.8 + 273.15))                 # deg F -> 0.1 K

# name, unit, min, max, start, sweep period s
CH = [('rpm', 'rpm', 0, 8500, 900, 8), ('speed', 'mph', 0, 160, 0, 20), ('coolant', 'F', 100, 270, 190, 60),
      ('oil temp', 'F', 100, 320, 200, 60), ('oil press', 'psi', 0, 100, 45, 8), ('fuel', 'gal', 0, 12.5, 6, 120),
      ('volts', 'V', 9, 17, 14.1, 30), ('lambda', 'lam', 0.65, 1.3, 1.0, 6)]

root = tk.Tk(); root.title('Haltech injector  ' + ('(virtual)' if a.virtual else a.port))
V = {}
for r, (name, unit, lo, hi, start, per) in enumerate(CH):
    v = {'val': tk.DoubleVar(value=start), 'on': tk.BooleanVar(value=True), 'sweep': tk.BooleanVar(value=False)}
    tk.Label(root, text=f'{name} ({unit})', width=14, anchor='w').grid(row=r, column=0, padx=6)
    tk.Scale(root, variable=v['val'], from_=lo, to=hi, resolution=(hi - lo) / 500, orient='horizontal',
             length=360, showvalue=True).grid(row=r, column=1)
    tk.Checkbutton(root, text='send', variable=v['on']).grid(row=r, column=2)
    tk.Checkbutton(root, text='sweep', variable=v['sweep']).grid(row=r, column=3, padx=6)
    v['lo'], v['hi'], v['per'] = lo, hi, per; V[name] = v
cel = tk.BooleanVar(); decel = tk.BooleanVar(); flags_on = tk.BooleanVar(value=True)
f = tk.Frame(root); f.grid(row=len(CH), column=0, columnspan=4, pady=6, sticky='w', padx=6)
tk.Checkbutton(f, text='flags frame 0x3E4', variable=flags_on).pack(side='left')
tk.Checkbutton(f, text='check engine', variable=cel).pack(side='left', padx=10)
tk.Checkbutton(f, text='decel fuel cut', variable=decel).pack(side='left')
status = tk.StringVar(); tk.Label(root, textvariable=status, anchor='w').grid(row=len(CH) + 1, column=0, columnspan=4, sticky='w', padx=6)

t0 = time.time(); last = t0; trip_m = 0.0; n = 0; errs = 0
def tick():
    global last, trip_m, n, errs
    now = time.time(); t = now - t0
    for v in V.values():                                         # triangle sweep between the slider ends
        if v['sweep'].get():
            ph = (t % v['per']) / v['per']; v['val'].set(v['lo'] + (v['hi'] - v['lo']) * (1 - abs(1 - 2 * ph)))
    g = lambda k: V[k]['val'].get(); on = lambda k: V[k]['on'].get()
    try:
        if on('rpm'): send(0x360, struct.pack('>H', int(g('rpm'))))
        if on('speed'): send(0x370, struct.pack('>H', int(g('speed') * 1.609344 * 10)))
        if on('coolant') or on('oil temp'):
            send(0x3E0, struct.pack('>HHHH', K(g('coolant')) if on('coolant') else 0, 0, 0, K(g('oil temp')) if on('oil temp') else 0))
        if on('fuel'): send(0x3E2, struct.pack('>H', int(g('fuel') * 3.785411784 * 10)))
        if flags_on.get(): send(0x3E4, bytes([0, 0x10 if decel.get() else 0, 0, 0, 0, 0, 0, 0x80 if cel.get() else 0]))
        if on('oil press'): send(0x361, struct.pack('>HH', 0, int(10 * (g('oil press') * 6.894757 + 101.3))))
        if on('lambda'): send(0x368, struct.pack('>H', int(1000 * g('lambda'))))
        if on('volts'): send(0x372, struct.pack('>H', int(10 * g('volts'))))
        if on('speed'): trip_m += g('speed') * 0.44704 * (now - last)
        n += 1
        if n % 10 == 0: send(0x6F6, struct.pack('>ii', 0, int(trip_m)))
    except can.CanError as e:
        errs += 1; status.set(f'send error {errs}: {e}')
    last = now
    if n % 25 == 0 and not errs: status.set(f'sending, trip {trip_m / 1609.344:.2f} mi')
    root.after(20, tick)                                          # 50 Hz, same as fake_haltech.py

def close():
    bus.shutdown(); root.destroy()
root.protocol('WM_DELETE_WINDOW', close)
root.after(20, tick)
try: root.mainloop()
except KeyboardInterrupt: close()
