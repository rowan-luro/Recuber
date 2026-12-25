# Recuber

A [D2RLoader](https://d2rloader.net) plugin for Diablo II: Resurrected that refills the Horadric Cube with the ingredients of your last transmute.

Transmute once by hand, then press the recall button. Recuber takes the same gems, runes and materials out of the Advanced Stash and puts them in the cube, ready to transmute again.

## What it does

- Adds a recall button to the cube panel, and to the gems, runes and materials tabs of the stash. The stash button appears only while the cube is in your inventory.
- Remembers the ingredients of the last **successful** transmute. A failed transmute changes nothing.
- Moves only items that the Advanced Stash can hold. A charm you are rerolling or a jewel you are crafting with stays where it is, and you put the next one in yourself.
- Moves leftover gems, runes and materials, such as the result of the last transmute, from the cube to the stash. Ones that the recipe needs stay in the cube.
- Moves nothing if the stash does not have every missing ingredient, or if the cube has no space.

Recall works only in town, but you do not need to stand near the stash. When a recall is not possible, a click moves nothing and the button's tooltip says why.

The ingredients are forgotten when you leave the game.

## Limits

- It works in single player and is written to work for the host of a multiplayer game, though that has not been tested. It cannot work for a player who joins someone else's game.
- Controller buttons exist, but have not been tested yet.

## Install

You need D2RLoader 1.4.2 or newer.

1. Back up your saves.
2. Copy `d2rl-recuber.dll` to `d2rloader/plugins/` in the game folder.
3. Start the game through D2RLoader.

To uninstall, delete the DLL.

## Settings

The first start creates `d2rloader/config/recuber.toml`. Restart the game after a change.

| Setting | Default | Meaning |
|---|---|---|
| `enabled` | `true` | `false` turns the plugin off without removing it. |
| `debug` | `false` | `true` writes extra details to the log. |
| `cube_x`, `cube_y` | 648, 986 | Button position in the cube panel. |
| `stash_x`, `stash_y` | 648, 1256 | Button position in the stash. |
| `cube_pad_x`, `cube_pad_y` | 717, 899 | The same for the cube panel with a controller. |
| `stash_pad_x`, `stash_pad_y` | 648, 1256 | The same for the stash with a controller. |

Change the positions if a mod moves these panels and the button is in the wrong place.

## If something goes wrong

- Type `recuber` in the D2RLoader console to see which ingredients are saved.
- The log is `d2rloader/logs/recuber.log`.
- For a bug report, set `debug = true`, repeat the problem and attach the log.
- If the log says `COUNT MISMATCH`, stop using the plugin and report it. It means that the number of items changed during a recall, which must never happen.

## Build

The plugin is a Windows x64 DLL. It is built on Linux with MinGW-w64 (tested with GCC 16.2), CMake 3.29 or newer and Ninja. CMake downloads the D2RLoader PluginSDK.

```sh
cmake --preset mingw-release
cmake --build build/mingw-release
```

The result is `build/mingw-release/d2rl-recuber.dll`.

The unit tests are Windows programs, so they need Wine:

```sh
ctest --test-dir build/mingw-release --output-on-failure
```

## Licence

[MIT](LICENSE)
