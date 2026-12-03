# Playing on the Nintendo Switch

This fork's Switch build is a homebrew program (`gt3r.nro`). It draws with deko3d, the Switch's own GPU API.

## What you need

- A Switch that runs homebrew, with the Homebrew Menu.
- `gt3r-switch.zip` from this fork's [Releases](https://github.com/takamorita/GT3-revisited-plus/releases).
- A disc image (`.iso` or `.chd`) that you made from your own copy of the game.

## Installing

Unzip `gt3r-switch.zip` at the top of the SD card, and copy the disc image next to `gt3r.nro`:

```
switch/gt3r/gt3r.nro
switch/gt3r/gt3.iso      (or gt3.chd)
```

Named so, the disc opens by itself. Under another name, or somewhere else on the SD card, choose it on the first
start; the game remembers it.

## Starting

1. Open the Homebrew Menu through a game: hold R while you start any game. Starting from the Album has not been
   tested.
2. Choose **GT3 Revisited**.

## Controls

- Joy-Con (attached or in the grip) and the Pro Controller.
- In handheld mode, the touch screen's on-screen buttons. Tilt steering is not available: the build does not read
  the motion sensors.

## Quitting

Quit from the game's menu, or close it from the HOME Menu as any software: either way the game writes its settings
and saves before it ends.

## Files

Saves, settings and a log (`gt3r.log`, written again at each start) are kept in `sdmc:/switch/gt3r/`. The saves are
the same files as on the other platforms (`saves/` for the American release, `saves/jp/` and `saves/eu/` for the
others) and can be copied to a computer and continued there.

## Speed

On an original-model Switch, docked, Trial Mountain with six cars averages 60 fps; some frames take longer. In handheld
mode the GPU is slower, and the dynamic resolution lowers the 3D picture's resolution when it must. At each race's start,
where the starting grid draws the most, the GPU clock is raised for 15 seconds when it is lower (in handheld mode:
to 768 MHz on the charger, 460.8 MHz on battery) and put back afterwards. Pulling the charger out in those seconds
lowers it to the battery's clock; docking or undocking leaves the clock to the system.

## Not tested yet

- Starting from the Album.
- Online battle.

## For developers

- Building: [switch/sdl-deko3d/README.md](../switch/sdl-deko3d/README.md) (SDL with the deko3d driver, then the
  game).
- Started with `nxlink -s`, the log also comes back to the sender (`gt3r.log` is written as well).
- `DK3D_STATS=1` (passed as `nxlink ... -- --env DK3D_STATS=1`) logs the frame time and the GPU's busy time every
  300 frames.
