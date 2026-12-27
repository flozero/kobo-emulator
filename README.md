# kobo-emulator

A Kobo Libra Colour in a window on your Linux PC: its e-ink screen, its touch, its buttons.

Your app runs unchanged. It opens `/dev/fb0` and `/dev/input/event1` and sends its `ioctl`s as on the reader;
the emulator answers in place of the kernel (seccomp), in any language.

## Try it

You need Linux on x86-64, a C compiler, `pkg-config` and SDL3. `emuctl` also needs ImageMagick 7 for PNG screenshots.

```sh
git clone https://github.com/flozero/kobo-emulator
cd kobo-emulator
make
./kobo-emu -- ./my-app
```

`./my-app` is your app, compiled for the PC, not the ARM build of the reader.

| Option | |
|---|---|
| `--watch FOLDER` | restart the app on every save in the folder |
| `--scale 0.75` | size of the window |
| `--ideal` | a perfect screen: no delay, no ghosting, pure colours |
| `-v` | print every call that is answered |

| Input | |
|---|---|
| Mouse | the finger |
| `P` | switch to the pen: the left button touches, the wheel changes the pressure, the right and middle buttons are the pen's |
| `↓` `→` / `↑` `←` | next / previous page button |
| `End` | power button |

## Use it in a script

```sh
SDL_VIDEODRIVER=dummy ./kobo-emu -- ./my-app &   # no window
./emuctl wait                                    # until the screen is still
./emuctl tap 600 800
./emuctl wait
./emuctl screenshot --clean page.png
./emuctl stop
```

`./emuctl` alone lists everything: gestures, pen, buttons, Wi-Fi, battery, charger, Bluetooth headset.
To run several emulators at once, give each one its own `XDG_RUNTIME_DIR`.

## What is emulated

- The screen: 1264 × 1680, 16 greys, the colour filter, and the speed and ghosting of each refresh mode, measured on a
  real reader. The tint of the paper and the ghosting of A2 are estimates.
- The touch panel, the pen, the page and power buttons.
- `rootfs/`: the other files an app may read (battery, front light, Wi-Fi…). Each run works on its own copy;
  only `rootfs/mnt/`, the storage, is kept. Add the files your app needs: the ones that are missing are logged.
- `rootfs/bin/`: a fake `wpa_cli` and a fake Bluetooth headset.

## Limitations

- Only the Libra Colour, only on Linux x86-64.
- The app is built for the PC: ARM binaries, KoboRoot packages and Kobo's own software (Nickel) do not run.
- The app runs at the speed of the PC, so a real reader is slower. Only the refreshes take their real time.
- The screen stays at 32 bits per pixel and in its first rotation: a change is ignored.
- Colours, paper tint and ghosting are close, not exact. Night mode is not specially drawn.
- Files in `rootfs/` are found when the app opens them. `stat`, `access` and folder listings see the PC's files.
- Sound is not played, the front light does not change the window, and the reader never really sleeps.

It was made for a home-made system, kobo-os. That is why a few names and defaults come from there, and why the comments
are in French.

## Credits

The values of the screen driver and of the buttons come from [KOReader](https://github.com/koreader/koreader), and the
behaviour of the refresh modes from [FBInk](https://github.com/NiLuJe/FBInk).

Not affiliated with Rakuten Kobo. MIT licence.
