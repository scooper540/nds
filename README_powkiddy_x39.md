# DraStic for the Powkiddy X39 / X39 Pro (and X45 / X51 / X70)

Branch `powkiddy` of this fork of [steward-fu/nds](https://github.com/steward-fu/nds), from the tag
`final-china-devices`. It adds the target `powkiddy_x39`, for the Actions ATM7051 / ATS3605 consoles that have
only a framebuffer (no GPU, no 2D accelerator).

## What it adds

- `sdl2/src/video/nds/nds_x39.c`: the Miyoo Mini code path (`-DMIYOO_MINI -DPOWKIDDY_X39`) with MI_SYS / MI_GFX
  done in software. The 640x480 virtual screen is rotated on the CPU and scaled to the panel by the display
  engine (DE) hardware scaler, so the same build works with other panel sizes. `X39_DE=0` falls back to a
  software scaler on `/dev/fb0`.
- Input from `/dev/input` with the X39 key codes (`x39_keys.cfg`). SELECT is the hotkey, because the keypad sends
  no other key while MENU is held. A short press on MENU alone opens the DraStic menu.
- `dsfast/`: libdsfast from [cacuracaptors/drastic-onion](https://github.com/cacuracaptors/drastic-onion) (GPLv3,
  see `dsfast/LICENSE` and `dsfast/UPSTREAM.txt`), built with `-DDSFAST_X39`. It is loaded by `launch.sh` with
  `LD_PRELOAD` and brings the frame limiter, the video thread wake-up and the NEON 3D. The X39 changes:
  - the threads are not pinned to cores;
  - the sound goes to alsa-lib through a writer thread of its own (period 768, buffer 7680);
  - none of the Miyoo-only parts (PLL registers, triple buffering, offsets in OnionOS's libSDL2).
- `assets/powkiddy_x39/`: `launch.sh`, which documents every option, `drastic.cfg` (`threaded_3d = 1`),
  `alsa.conf` (plug to the 32-bit codec) and `x39_keys.cfg`.

## Build

The build runs from the CFW tree ([powkiddy-X39-X45-X51-X70-cfw](https://github.com/scooper540/powkiddy-X39-X45-X51-X70-cfw)),
where this repository is `project/nds`. It uses the CFW's toolchain (`sysroot/`), and `project/nds-x39/` holds the
scripts and the sources of the libraries:

    project/nds-x39/build-drastic.sh

This builds the libraries (`build-deps.sh`, once), then `make -f Makefile.powkiddy_x39`, and installs the result
in `output-sd/cfw/apps/drastic`.

## Profiling

- `X39_PROFILE=1`: display timings in `debug_drastic.log`.
- `DSFAST_SAMPLE=1`: a CPU profile (`samples.bin` and `samples_maps.txt` next to `launch.sh`), read on the PC with
  `dsfast/samples_report.py samples.bin samples_maps.txt`.
- `dsfast.log` (written on exit): frames per second, sound writer statistics.
