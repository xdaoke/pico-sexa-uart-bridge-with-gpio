#!/usr/bin/env python3
"""Ubuntu host tool for the Pico GPIO command CDC port.

Usage:
    python3 gpio_ctl.py --find              # auto-detect the command port
    python3 gpio_ctl.py /dev/ttyACM6 PING
    python3 gpio_ctl.py /dev/ttyACM6 SET 18
    python3 gpio_ctl.py /dev/ttyACM6 READ 18
    python3 gpio_ctl.py /dev/ttyACM6 PULL 19 1
    python3 gpio_ctl.py /dev/ttyACM6 MON 19 3 --watch
"""
import sys
import time
import glob

try:
    import serial
except ImportError:
    sys.exit("pyserial not installed: pip3 install pyserial")


def find_port():
    for path in sorted(glob.glob("/dev/ttyACM*")):
        try:
            s = serial.Serial(path, 115200, timeout=0.4)
            s.write(b"PING\n")
            s.flush()
            time.sleep(0.1)
            ans = s.read(s.in_waiting or 1).decode(errors="ignore")
            s.close()
            if "PONG" in ans:
                return path
        except (serial.SerialException, OSError):
            continue
    return None


def main():
    args = sys.argv[1:]
    watch = "--watch" in args
    args = [a for a in args if a != "--watch"]

    if not args or args[0] == "--find":
        port = find_port()
        print(port or "command port not found")
        return

    port, cmd = args[0], " ".join(args[1:])
    s = serial.Serial(port, 115200, timeout=1)
    s.reset_input_buffer()
    s.write((cmd + "\n").encode())
    print((cmd + "\n").encode())
    s.flush()
    time.sleep(0.05)
    got = s.read(s.in_waiting or 1).decode(errors="ignore").strip()
    print(got or "(no reply)")

    if watch:
        print("watching events (Ctrl-C to stop)...")
        s.reset_input_buffer()
        try:
            while True:
                line = s.readline().decode(errors="ignore").strip()
                if line:
                    print(line)
        except KeyboardInterrupt:
            pass
    s.close()


if __name__ == "__main__":
    main()
