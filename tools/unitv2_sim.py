# /// script
# requires-python = ">=3.9"
# dependencies = ["pyserial>=3.5"]
# ///
"""UnitV2 object-detection simulator for the WatchingEyes Core2.

Streams UnitV2-style recognition JSON lines over a serial port so you can test
the Core2 camera mode (Mode A) without a real M5Stack UnitV2.

Two ways to wire it up:
  * Over the existing USB cable (no extra hardware): point --port at the Core2's
    COM port. The Core2 firmware also reads JSON from its USB serial (see
    pollSimSerial() in src/core2/core2_main.cpp).
  * Over the real UART path: connect a USB-TTL adapter to the Core2 Grove port
    (adapter TX -> Core2 GPIO33, GND common) and point --port at the adapter.

Run it with uv (auto-installs pyserial into an ephemeral env):

    uv run tools/unitv2_sim.py --port COM14
    uv run tools/unitv2_sim.py --port COM14 --pattern sweep --fps 15
    uv run tools/unitv2_sim.py --port COM14 --pattern random --drop 0.2 --echo

Ctrl+C to stop.
"""

from __future__ import annotations

import argparse
import json
import math
import random
import sys
import threading
import time

try:
    import serial  # pyserial
except ImportError:
    sys.exit("pyserial missing — run this via 'uv run tools/unitv2_sim.py ...'")


def make_frame(cx: float, cy: float, w: int, h: int, img_w: int, img_h: int,
               prob: float, obj_class: str) -> dict:
    """Build one UnitV2 recognition frame with a single object."""
    x = int(max(0, min(img_w - w, cx - w / 2)))
    y = int(max(0, min(img_h - h, cy - h / 2)))
    return {
        "num": 1,
        "obj": [{"prob": round(prob, 2), "x": x, "y": y, "w": w, "h": h, "type": obj_class}],
        "running": "Object Recognition",
    }


def empty_frame() -> dict:
    """A valid frame with nothing detected (eyes should go idle)."""
    return {"num": 0, "obj": [], "running": "Object Recognition"}


def position(pattern: str, t: float, img_w: int, img_h: int,
             state: dict) -> tuple[float, float]:
    """Return the object center (cx, cy) for the given pattern at time t."""
    midx, midy = img_w / 2, img_h / 2
    radius = min(img_w, img_h) * 0.30

    if pattern == "static":
        return midx, midy
    if pattern == "circle":
        return midx + radius * math.cos(t), midy + radius * math.sin(t)
    if pattern == "sweep":
        # horizontal left<->right sweep, slight vertical bob
        return midx + radius * math.sin(t), midy + radius * 0.25 * math.sin(t * 2)
    if pattern == "random":
        # jump to a new random target every ~1.2 s, ease toward it
        if t - state.get("last_jump", -99) > 1.2:
            state["last_jump"] = t
            state["tx"] = random.uniform(img_w * 0.15, img_w * 0.85)
            state["ty"] = random.uniform(img_h * 0.15, img_h * 0.85)
        cx = state.get("cx", midx)
        cy = state.get("cy", midy)
        cx += (state.get("tx", midx) - cx) * 0.15
        cy += (state.get("ty", midy) - cy) * 0.15
        state["cx"], state["cy"] = cx, cy
        return cx, cy
    return midx, midy


def reader_thread(ser: serial.Serial, stop: threading.Event) -> None:
    """Print whatever the device sends back (Core2 debug output)."""
    while not stop.is_set():
        try:
            line = ser.readline()
        except Exception:
            break
        if line:
            sys.stdout.write("  <dev> " + line.decode("utf-8", "replace"))
            sys.stdout.flush()


def main() -> int:
    p = argparse.ArgumentParser(description="UnitV2 JSON simulator for WatchingEyes Core2")
    p.add_argument("--port", required=True, help="serial port (e.g. COM14 or /dev/ttyUSB0)")
    p.add_argument("--baud", type=int, default=115200)
    p.add_argument("--fps", type=float, default=10.0, help="frames per second to send")
    p.add_argument("--pattern", choices=["circle", "sweep", "random", "static"],
                   default="circle", help="how the detected object moves")
    p.add_argument("--speed", type=float, default=1.0, help="motion speed multiplier")
    p.add_argument("--img-w", type=int, default=640, help="detection frame width (match IMG_W)")
    p.add_argument("--img-h", type=int, default=480, help="detection frame height (match IMG_H)")
    p.add_argument("--w", type=int, default=180, help="object bounding-box width")
    p.add_argument("--h", type=int, default=200, help="object bounding-box height")
    p.add_argument("--prob", type=float, default=0.92, help="base detection probability")
    p.add_argument("--drop", type=float, default=0.0,
                   help="probability [0..1] of a no-detection frame (tests idle)")
    p.add_argument("--obj-class", default="person", help="reported object type")
    p.add_argument("--settle", type=float, default=2.0,
                   help="seconds to wait after opening the port (Core2 resets on connect)")
    p.add_argument("--echo", action="store_true", help="print the device's serial output")
    args = p.parse_args()

    period = 1.0 / max(0.1, args.fps)
    ser = serial.Serial()
    ser.port = args.port
    ser.baudrate = args.baud
    ser.timeout = 0.2
    # Avoid holding the ESP32 in reset via the auto-reset lines.
    ser.dtr = False
    ser.rts = False
    try:
        ser.open()
    except serial.SerialException as exc:
        sys.exit(f"could not open {args.port}: {exc}")

    print(f"[sim] {args.port} @ {args.baud}  pattern={args.pattern}  "
          f"fps={args.fps}  img={args.img_w}x{args.img_h}")
    print(f"[sim] waiting {args.settle:.1f}s for the Core2 to boot ...")
    time.sleep(args.settle)
    print("[sim] streaming — Ctrl+C to stop")

    stop = threading.Event()
    rt = None
    if args.echo:
        rt = threading.Thread(target=reader_thread, args=(ser, stop), daemon=True)
        rt.start()

    state: dict = {}
    t = 0.0
    sent = 0
    try:
        while True:
            if args.drop > 0 and random.random() < args.drop:
                frame = empty_frame()
            else:
                cx, cy = position(args.pattern, t, args.img_w, args.img_h, state)
                prob = min(0.99, max(0.30, args.prob + random.uniform(-0.05, 0.05)))
                frame = make_frame(cx, cy, args.w, args.h, args.img_w, args.img_h,
                                   prob, args.obj_class)
            line = json.dumps(frame) + "\n"
            ser.write(line.encode("utf-8"))
            sent += 1
            if sent % max(1, int(args.fps)) == 0:
                obj = frame["obj"][0] if frame["obj"] else None
                where = f"x={obj['x']:>3} y={obj['y']:>3}" if obj else "no-detect"
                print(f"\r[sim] sent {sent:>5} frames | {where}   ", end="", flush=True)
            t += period * args.speed
            time.sleep(period)
    except KeyboardInterrupt:
        print("\n[sim] stopped")
    finally:
        stop.set()
        if rt:
            rt.join(timeout=0.5)
        ser.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
