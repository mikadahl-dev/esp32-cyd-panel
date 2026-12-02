# Liest die serielle Ausgabe des Panels; optional Befehle senden: monitor.py <sek> [befehl ...]
import sys, time, serial
s = serial.Serial(sys.argv[1] if sys.argv[1].startswith("/dev") else "/dev/ttyUSB0", 115200, timeout=0.2)
args = sys.argv[2:] if sys.argv[1].startswith("/dev") else sys.argv[1:]
dur = float(args[0]) if args else 10
s.dtr = False; s.rts = False
time.sleep(0.3)
for cmd in args[1:]:
    s.write((cmd + "\n").encode()); time.sleep(0.3)
end = time.time() + dur
while time.time() < end:
    d = s.read(512)
    if d: sys.stdout.write(d.decode(errors="replace")); sys.stdout.flush()
