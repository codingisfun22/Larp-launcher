# Larp Launcher

A liquid-glass launcher for [larp](https://github.com/gamingwithhomie/larp), the
Xbox Series compatibility layer that runs GTA VI's Scarlett build on Windows.

It finds larp and the game by itself, starts the game exactly the way larp's own
`series-x.cmd` / `series-s.cmd` do, and puts every larp option behind a button with
a tooltip, so nobody has to edit `.ini` files or type environment variables.

One `.exe`, nothing to install. Works with NVIDIA, AMD and Intel cards, and with
larp's NVIDIA and AMD packages.

## Features

- **Finds everything on its own:** `bin\larp.exe` and the game folder
  (`game_scarlett_master.exe`) are found in the background, added automatically and
  remembered. Scan / Add Game / Change are there if it ever misses.
- **Play does exactly what larp's launcher does.** It mirrors `bin\launch.ps1` line
  by line: it clears stray `LARP_*` variables, sets the same baseline ones, runs
  `larp.exe run "<game>" --execute [--console series-s] [--stream-budget N] -- -skipToIIS`
  from the Larp folder, and writes `logs\play.log` with the exit code at the end.
  Fixes → *What Play runs* shows the exact command.
- **Uses larp's own files.** Frame rate and the streaming budget go to `options.ini`,
  mouse settings to `controls.ini`, and graphics to `data\7952987A\settings.ini`,
  the same file the F10 menu writes. Every comment in those files is kept, so larp's
  `.cmd` files, the F10 menu and the launcher always agree.
- **Graphics tab:** output size (4K, 3440x1440, 1440p, 1080p, 936p, 720p),
  DLSS / FSR / DittoSR and their quality, sharpening, frame generation 2x-4x
  (DLSS / FSR / MVFG), Reflex, brightness, HUD, and per-feature quality with a
  one-click *Set all*.
- **While the game runs:** a timer, whether it's still building shaders or has its
  window open, larp's latest log line, *Stop game* and *Open log*. When larp reports
  the NVIDIA shader heap is at its default, a *Run NVIDIA fix* button appears.
  Exit codes are explained in plain words with the fix.
- **Fixes tab:** NVIDIA shader-heap fix (`larp.exe nv-profile`), rebuild shader
  cache, wrong-graphics-chip fix, `zip-logs` bundle, the Defender exclusion for
  a faster first launch, and where everything lives.
- **One-click larp updates:** extract a new larp zip next to the old one and the
  launcher spots it. *Update to larp x.y.z* moves your saves (`data\`), shader
  cache, game folder, `controls.ini` and `options.ini` values across, as larp's
  README says to do, and switches to it.
- **Kerosene mod menu (optional):** one switch for the story-mode mod menu
  [Kerosene](https://github.com/ACDevkit/Kerosene) (Game tab, or the pill on the
  Library). Download its `-larp.zip`, flip the switch on, and the launcher finds
  the zip in Downloads, checks it holds only Kerosene's own files (anything else
  that could run is refused), installs it and switches it on. After that it
  just turns on and off. F5 opens it in game.
- **Tooltips on everything.** Hover over any tab, button, badge or setting.
- **Any screen:** it zooms itself to fit small laptops and fills big or ultrawide
  monitors in fullscreen, without stretching. Esc, F11 or a double-click on the bar
  leaves fullscreen.
- **Glass UI:** a frosted, refracting glass look drawn with Direct2D, a font picker
  with every installed font, text size and interface size. The blur is built from
  plain bitmap draws, so it looks the same on every GPU, including the software
  renderer.

Only switches documented in larp's
[environment variables reference](https://github.com/gamingwithhomie/larp/blob/main/docs/environment-variables.md)
are used, and only the ones you change are set. Everything else stays at larp's
defaults, so new larp versions keep working.

## Using it

1. Get larp (run its `configure.cmd` once, or let the launcher find the game).
2. Run `LarpLauncher.exe` from anywhere. It finds larp and the game.
3. When the badge says **READY**, press **Play**.

The first launch builds shaders for several minutes before any picture appears.
That's normal; later launches are much faster.

> Windows may show *"Windows protected your PC"* because the exe isn't code-signed.
> Click **More info**, then **Run anyway**.

### Keys

| Key | Does |
|---|---|
| Enter | Play |
| Tab | Next tab |
| F11 / Alt+Enter / double-click the bar | Fullscreen on and off |
| Esc | Leave fullscreen, or close |
| F5 | Scan again |

In the game: **F10** larp's settings menu, **F9** performance panel, **F7** first person.

## Building

Visual Studio 2022 or newer with the *Desktop development with C++* workload.

1. Open `LarpLauncher.sln`
2. Pick **Release** / **x64**
3. Build (Ctrl+Shift+B), and the exe is in `x64\Release\`

There are no dependencies beyond the Windows SDK. Every library is named in
`main.cpp`, and the few GUIDs it needs are spelled out in the source.

### Your own logo and background (optional)

The repository ships no artwork. With none, the launcher draws its own animated
background and shows the game's name as text. To add your own:

- **Built into the exe:** put `logo.png` (transparent PNG) and/or `backdrop.mp4`
  (H.264) in `LarpLauncher\art\` and rebuild. The project picks them up
  automatically, and git ignores them.
- **Without rebuilding:** put `logo.png` / `backdrop.mp4` next to `LarpLauncher.exe`.

## Where it keeps things

- Its own settings: `%APPDATA%\LarpLauncher\launcher.ini`
- Everything about the game stays in larp's folder, written to the same files larp
  uses: `game-dir.txt`, `options.ini`, `controls.ini`, `data\...\settings.ini`,
  `logs\play.log`.

## Credits

- [larp](https://github.com/gamingwithhomie/larp) by gamingwithhomie and
  contributors (GPL-3.0). This launcher only starts `larp.exe` and contains none of
  its code.
- Not affiliated with larp's authors, Rockstar Games or Take-Two Interactive.
  You need your own copy of the game.

## License

MIT. See [LICENSE](LICENSE).
