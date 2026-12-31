# Shadow of War TSR

A temporal super-resolution mod for **Middle-earth: Shadow of War** (Steam 1.21, DirectX 11). Render the game at a lower resolution and reconstruct the scene at display resolution while keeping the HUD and menus at native resolution.

For example, on a 1080p display, set **Scaled Resolution** to **1280×720**. The mod combines samples from successive frames to produce a 1920×1080 image. It supports dynamic resolution, SDR and HDR without requiring OptiScaler, ReShade or a separate upscaler runtime.

**Hold L3 + R3 for 0.8 seconds** or press **F10** to compare TSR with the game's built-in TAA during gameplay. Leave TAA enabled in the game for both modes.

## Installation

Download **`sow-tsr.zip`** from the [latest release](https://github.com/gurrgur/sow-tsr/releases/latest) and extract it. The **Source code** archives omit the DLL; if you're using one or a Git checkout, [build it first](#building-and-testing).

Launch the game once, then close it before installing, updating or uninstalling.

> If another mod already uses `ShadowOfWar/x64/winhttp.dll`, don't overwrite it. Both mods need the same filename.

### SteamOS / Linux with Proton

In Desktop Mode, open a terminal in the extracted folder containing `dist/` and run:

```sh
bash dist/install.sh
```

If the installer can't find the game, point it to the folder containing `ShadowOfWar.exe`:

```sh
bash dist/install.sh --game-dir "/path/to/steamapps/common/ShadowOfWar/x64"
```

Keep `x64/.sow_tsr_state/` intact. It stores the original backups across updates. To update, run the new installer again; it keeps your INI. `--force` replaces your INI with the defaults and can overwrite an existing DLL on first install.

The installer uses Python 3 to set the `winhttp` DLL override when it finds the game's Proton prefix. If the prefix isn't detected, set this in **Steam → Properties → Launch Options**:

```text
WINEDLLOVERRIDES="winhttp=n,b" %command%
```

### Windows

In Steam, right-click the game and select **Manage → Browse local files**. Open `x64` and copy these two files next to `ShadowOfWar.exe`:

- `dist/winhttp.dll`
- `dist/ShadowOfWar_TSR.ini`

No Steam launch option is needed on Windows.

## Game settings

| Setting | Recommended value |
| --- | --- |
| Anti-Aliasing | **TAA** — required for the game's jitter and motion vectors |
| Scaled Resolution | Below display resolution for upscaling, or equal for native-resolution AA |
| Dynamic Resolution | Optional. Scaled Resolution sets the maximum internal resolution. |
| HDR | On or off. The mod follows the game's output mode. |

## Switching between TSR and native TAA

TSR starts enabled by default. Hold both stick clicks on the same controller, then release them before toggling again. On controllers with rumble, a **short pulse** means native TAA is active. A **longer pulse** confirms the first TSR frame was presented after switching back on.

The toggle lasts for the current session. To change the startup mode, edit `ShadowOfWar_TSR.ini` in the game's `x64` folder:

- `Enable=1` starts with TSR. `Enable=0` starts with the game's unmodified TAA.
- `BypassGameTAA=1` lets TSR accumulate raw frames. Setting it to `0` keeps TSR running **after** the game's TAA; it does not turn the mod off.

## Troubleshooting

Check `ShadowOfWar/x64/ShadowOfWar_TSR.log` after loading into gameplay. Menus and videos may not run the TAA pass.

| What you see | What to check |
| --- | --- |
| No log file | Check that `winhttp.dll` is beside the executable, `LogLevel=1`, and the Proton override is set if needed. |
| Both modes look identical | Look for `[tsr] dispatch HDR` or `[tsr] dispatch SDR` with the render and output sizes. A shader being detected doesn't mean TSR ran. |
| Unsure whether TSR is off | Look for `[taa] native TAA draw passed through` after toggling off. |
| L3 + R3 doesn't toggle | Check that Steam Input maps both stick clicks to gamepad L3 and R3. Try F10 to isolate a controller mapping issue. |

## Uninstall

Close the game. If you used the installer, run `bash dist/uninstall.sh` from the extracted folder. It accepts the same `--game-dir` option and restores the original files and Proton override. If you edited the installed INI, save a copy before using `--force` to discard your edits. The uninstaller refuses to remove a changed DLL or use legacy `.sow_tsr_backup_*` backups. For older installs, inspect and restore those backups manually.

For a manual install, remove the mod's `winhttp.dll` and `ShadowOfWar_TSR.ini` from `x64`. Remove any Steam launch option you added for the mod.

## How it works

The `winhttp.dll` proxy hooks the game's D3D11 renderer. It uses camera jitter, depth, motion vectors and per-pixel render IDs to decide which parts of the previous frame to reuse. The game then composites its own UI over the reconstructed scene. The hooks identify shaders from the Steam 1.21 build; other versions are untested.

## Building and testing

With Bash and a C++20-capable MinGW-w64 cross-compiler (`x86_64-w64-mingw32-g++`), run:

```sh
./build.sh
```

This produces `dist/winhttp.dll`. The compute shader is embedded in [`src/dllmain.cpp`](src/dllmain.cpp) and compiled at runtime with `d3dcompiler_47.dll`.

See the [technical guide](dist/README.txt) for shader bindings, tuning and instructions for running the [controller](tests/toggle_gesture_test.cpp) and [D3D11](tests/tsr_d3d11.cpp) regression tests.

## License

The project's original code and documentation are licensed under the [MIT License](LICENSE).
