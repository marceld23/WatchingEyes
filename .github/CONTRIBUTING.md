# Contributing to WatchingEyes

Thanks for stopping by! This is a small hobby project — contributions, ideas and
bug reports are all welcome, and there's no pressure or formal process. Be kind,
have fun. 🙂

## Getting set up

You need [PlatformIO](https://platformio.org/) (CLI or the VS Code extension).
The repo has three build environments — see the README for the full picture:

| Environment     | Device                          |
| --------------- | ------------------------------- |
| `m5stack-core2` | M5Stack Core2 controller        |
| `eye-left`      | Waveshare ESP32-S3-LCD-1.28 (L) |
| `eye-right`     | Waveshare ESP32-S3-LCD-1.28 (R) |

```bash
# build everything
pio run -e m5stack-core2 -e eye-left -e eye-right

# flash a device (one at a time, adjust the port)
pio run -e m5stack-core2 -t upload
```

## Testing without hardware

You can drive the Core2 camera mode without a real UnitV2 using the simulator
(needs [uv](https://docs.astral.sh/uv/)):

```bash
uv run tools/unitv2_sim.py --port COM14 --pattern sweep
```

## Code style

- Match the style of the surrounding code — keep it simple and readable.
- The ESP-NOW message layout lives in [include/gaze_protocol.h](../include/gaze_protocol.h)
  and is shared by all three devices. If you change it, rebuild and reflash
  **all** of them so the byte layout stays in sync.
- Mention which device(s) your change affects (Core2 / eye / protocol / tools).

## Pull requests

Open a PR against `main`. Say what it does and whether you tested it on real
hardware (and which boards). Small, focused PRs are easiest to review.
