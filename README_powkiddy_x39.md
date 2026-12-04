# PCSX-ReARMed for the Powkiddy X39 / X39 Pro (and X45 / X51 / X70)

Branch `powkiddy` of this fork of [notaz/pcsx_rearmed](https://github.com/notaz/pcsx_rearmed), for the
Actions ATM7051 / ATS3605 consoles: a portrait framebuffer (480x854 on the X39), no GPU.

## What it adds (`make X39=1`)

- `frontend/plat_x39.c`: video output. The PSX frame (RGB565, native resolution) is rotated by the CPU into a page
  of the framebuffer, and the display engine (DE) scales it to the panel in 4:3. Enhanced resolution modes that do
  not fit in a page (1024x480, 1024x512) take every other column, and every other line when needed. SDL 1.2 is only
  used for the input and the sound.
- Input: the X39 SDL sends every button both as a key and as a joystick button. The buttons come from the keyboard
  and only the sticks from the joystick: an SDL event filter in `plat_sdl.c` drops the joystick buttons and hats
  (`X39_JOY_BUTTONS=1` keeps them), so `libpicofe` stays stock. The SDL joystick is
  the default left stick, and also the right stick when it has 4 axes.
- Sound: ALSA through the CFW's `/mnt/card/cfw/alsa.conf` (plug to the 32-bit codec), buffer 8192, period 2048.
  `ALSA_BUFFER`, `ALSA_PERIOD` and `ALSA_DUMP=1` are in `plugins/dfsound/alsa.c`.
- `configure`: adds `-lasound` when the SDL 1.2 build uses ALSA without linking it.

## Build (CFW toolchain)

    cd project && source set_env.sh && unset DESTDIR
    cd pcsx_rearmed
    SDL_CONFIG=$SYSROOT/usr/local/bin/sdl-config ./configure --enable-neon --enable-threads --sound-drivers="alsa sdl"
    make -j8 X39=1

## Run

    SDL_VIDEO_FBCON_ROTATION=CCW ./pcsx

Do not use `fbset`: the framebuffer must stay at the panel size. In the menu, set Port 1 device to
"Analog (SCPH-1150)" for the analog stick.

Environment: `X39_DE=0` (plain SDL output), `X39_ROTATE=0|90|180|270`, `X39_DE_FILTER=0..5` (nearest, bilinear, sharp bilinear, bicubic, catmull-rom, lanczos), `X39_STRETCH=1`,
`X39_INTEGER=1`, `X39_JOY_BUTTONS=1`.
