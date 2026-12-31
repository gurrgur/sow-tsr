Shadow of War Temporal Super Resolution
========================================
A self-contained temporal super-resolution mod for Middle-earth: Shadow of War
(DirectX 11, Steam 1.21). It needs no OptiScaler, FSR runtime, ReShade or other
external dependency.

The mod is a winhttp.dll proxy (Shadow of War imports WinHttpAddRequestHeaders,
so the DLL loads at process start). It hooks the game's D3D11 renderer and runs
its own TSR compute shader at the final swapchain composite, using the game's
existing TAA jitter, motion vectors and depth buffer, while the game's UI is
still rendered and composited at native output resolution.

The game's own Display > Scaled Resolution option is used as the internal
render resolution. Example: render at 1280x720 with Scaled Resolution and let TSR
produce a 1920x1080 image.

Dynamic Resolution: the game keeps scene/depth/MV textures at Scaled Resolution
and renders into a top-left region described by swapchain cb0 TexCoordScale0.
The mod maps that region to the full output, overrides the UV transform only
for the composite, and preserves output-resolution history across scale changes.


Requirements
------------
- Middle-earth: Shadow of War version 1.21 (Steam). Other builds are untested.
- In game settings:
  * Anti-Aliasing: TAA (the mod relies on the game's TAA jitter/MV/depth path)
  * Dynamic Resolution: optional; supported (the mod tracks the active
    TexCoordScale0 sub-rect and keeps output-res history across scale changes)
  * Scaled Resolution: your desired maximum internal resolution, below display
    resolution (or equal to display resolution for Native AA)
  * SDR or HDR output. The mod follows the actual game shader, not the
    desktop session type or an environment variable.
- Linux/Steam Proton: if the installer detects the game's Proton prefix,
  it sets the Wine DLL override ("winhttp"="native,builtin") in user.reg.
  If the prefix isn't detected, set the Steam Launch Option:
      WINEDLLOVERRIDES="winhttp=n,b" %command%
  On Windows no launch option is needed.
- No other mod that replaces winhttp.dll in the game's x64 folder.


Installation
------------
Download sow-tsr.zip from https://github.com/gurrgur/sow-tsr/releases/latest
and extract it, or build the DLL from source as described below. Close the
game. On Windows, copy dist/winhttp.dll and dist/ShadowOfWar_TSR.ini next to
ShadowOfWar.exe. Do not overwrite another mod's winhttp.dll.

On Linux, from the folder containing dist/:

    bash dist/install.sh

or with an explicit path:

    bash dist/install.sh --game-dir "/path/to/ShadowOfWar/x64"

Uninstall:

    bash dist/uninstall.sh --game-dir "/path/to/ShadowOfWar/x64"

The installer copies two files into the x64 folder:
  winhttp.dll           (the mod; built from src/dllmain.cpp)
  ShadowOfWar_TSR.ini   (configuration)
and, when the Proton prefix is detected, saves the previous winhttp override
and sets the new one in user.reg. Otherwise use the launch option above.


How it works
------------
Shadow of War 1.21 (Steam) shaders are identified by CRC32 of their DXBC
bytecode:

  depth/MV compute  0x0E095BB1  CS SRV1 = main depth buffer
  TAA               0x8D06D556  PS SRV0 = motion vectors (UV space), SRV1 = scene color,
                                SRV4 alpha = render IDs
  TAA no velocity   0x75F11673  PS SRV0 = scene color
  swapchain SDR     0x09C22C0E  PS SRV0 = tonemapped scene, SRV1 = UI (display res)
  swapchain HDR     0x68EABB8D

Per frame:
1. D3D11CreateDevice is intercepted through the game's delay-import slot, and
   the D3D11 device/context vtables are hooked (shader creation, PSSetShader,
   Draw/DrawIndexed/DrawInstanced/Dispatch, UpdateSubresource/Map/Unmap).
2. The depth SRV is captured from the depth/MV compute dispatch.
3. The motion-vector SRV and jittered scene color come from the TAA draw.
   cb0[31].xy is the change between samples, NOT the current offset. The mod
   tracks the eight-sample Steam jitter cycle and converts the decoded offset
   to texture coordinates, including the vertical axis flip.
4. With BypassGameTAA=1, native TAA runs during warmup until the composite
   and resources have been validated. Unknown phases, missing inputs and
   no-velocity draws keep the game's resolve. For eligible frames the mod
   copies the raw scene to the TAA output and accumulates it at display size.
   It also snapshots the game's render IDs before the G-buffer is reused.
   The log reports "[taa] render ID snapshot t4.a" on allocation. If the ID
   view is unavailable the depth, motion and color checks still run.
5. At the SDR or HDR composite, a compute shader is dispatched at output
   resolution:
     - 4x4 Catmull-Rom bicubic upscale of the low-res scene (with jitter
       correction),
     - reprojection of last frame's output-res history using depth + active-
       normalized UV motion vectors,
     - point-sampled render ID comparison using each frame's jitter and active
       resolution. A changed ID rejects history even at similar depths. For a
       matching character ID (e.g. player 255), TSR gives the current frame at
       least the game's character weight (0.4 times the TAA blend scale).
       This avoids shortening history globally on stationary scenery,
     - sample-distance-weighted accumulation with a neighborhood clamp.
   Both game shaders sample only the RGB of SRV0. The mod substitutes the
   new FP16 history directly, preserving HDR highlights and leaving UI alpha,
   brightness, gamma and composition to the game. History resets if the
   game changes between SDR and HDR.

The compute shader is compiled at runtime with d3dcompiler_47.dll, so no shader
build step is required.

Shader pipeline (HLSL, cs_5_0):
  t0 scene (render-res SDR or HDR)
  t1 depth (render-res)
  t2 motion vectors (render-res UV)
  t3 previous history (out-res RGBA16F)
  t4/t5 current/previous render ID snapshots (render-res, alpha byte)
  u0 new history and output image (out-res RGBA16F, depth in alpha)
  b0 parameters (sizes, jitter, MV/jitter signs, blend, depth threshold, clamp)


Configuration (ShadowOfWar_TSR.ini next to winhttp.dll)
-------------------------------------------------------
[General]
Enable=1             Master switch.
BypassGameTAA=1      Use raw jittered frames. With 0, upscale already-resolved
                     native TAA without applying camera jitter again. This is
                     NOT the off switch; use Enable=0 for unmodified game TAA.
Blend=0.12           Current-frame weight in static areas (0.06 - 0.25 typical).
DepthThreshold=0.01  Reversed-Z relative depth rejection threshold (fraction of depth).
ClampExpand=0.02     Neighborhood color clamp expansion in scene color units.

[Motion]
MVSign=1.0           Set to -1.0 if motion reprojection is inverted (objects leave
                     trails in the direction of motion).
JitterSign=1.0       Set to -1.0 if edges smear due to inverted TAA jitter correction.

[Diagnostics]
LogLevel=1           0 off, 1 normal, 2 verbose per-pass logging.
Runtime log: <game>/x64/ShadowOfWar_TSR.log


Runtime toggle (gamepad, for SteamOS handhelds)
-----------------------------------------------
Hold L3 + R3 (both stick clicks) for about 0.8 seconds:
  - TSR off: game's TAA bypass is disabled and the swapchain passes through, so
    the game's built-in TAA is used (same as Enable=0, but without restarting).
  - TSR on: history resets and the first eligible frame checks the composite
    before bypassing native TAA. Release the combo before toggling again.
The change is session-only (the INI file is not modified). On supported pads,
a short pulse means off; a longer pulse confirms the first TSR frame was
presented after re-enabling. F10 toggles on a keyboard. For Steam Input,
map both stick clicks to normal gamepad L3 and R3 on the same controller. The
toggle is checked at the frame boundary and applies from the next frame. Leave
Anti-Aliasing set to TAA in the game in both modes.

To check in gameplay, look in ShadowOfWar_TSR.log:
  Off: [toggle] -> TSR DISABLED, then [taa] native TAA draw passed through
  On:  [toggle] -> TSR ENABLED, then [tsr] dispatch HDR or [tsr] dispatch SDR
Menus and videos may have no TAA pass. A shader creation message alone does
not show that the game is drawing that pass.

Start and Back are not mod controls. The first time Start is seen in a session,
"[input] Start reached XInput" is logged for troubleshooting. If missing after
pressing Start, check Steam Input's per-game layout and the OS button mapping.


Tuning guide
------------
- Ghosting on moving objects: lower DepthThreshold (e.g. 0.005), raise Blend
  (e.g. 0.18), or set MVSign=-1 if the trails point the wrong way.
- General softness: lower Blend (0.08) for longer history or try BypassGameTAA=0.
- Flicker/noise in still scenes: try a lower Blend (0.08) for longer history.
- If the game runs but the log never shows "[shader] PS 0x8D06D556 seen",
  TAA was not active or the game build differs.
- If the log never shows "[tsr] dispatch" in gameplay, look for a warning
  about the scene format or swapchain constants. Check that the game uses
  TAA and Scaled Resolution is not higher than the display resolution.


License
-------
The project's original code and documentation are licensed under the MIT
License (see LICENSE in the repository root).


Building
--------
Requires an x86_64-w64-mingw32 cross compiler:

    ./build.sh      # produces dist/winhttp.dll

Test installation and removal on Linux with a temporary mock Steam library:

    bash tests/installer.sh

Build the Windows regression tests from the repository root:

    x86_64-w64-mingw32-g++ -std=c++20 -O2 -static tests/toggle_gesture_test.cpp -o toggle-test.exe
    x86_64-w64-mingw32-g++ -std=c++20 -O2 -static tests/tsr_d3d11.cpp -o tsr-test.exe -ld3d11 -ldxgi -luser32

Run both executables in Windows or Proton. The second requires D3D11 and writes
traces and PASS or a failed check to tsr-test.log. It uses synthetic textures,
a captured Steam jitter sequence and simulated XInput; it is not a gameplay test.
It checks render ID changes, actor blending and reuse of the game's G-buffer
during dynamic resolution.
