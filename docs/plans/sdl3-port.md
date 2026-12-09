# Plan: moving Celeritas's SDL display and audio to SDL3

Status: plan only, nothing implemented. Written 2026-12-09 against main
(QEMU 11.0.1 base).

## Why

- The shared clipboard (`ui/sdl2-clipboard.c`, `hw/misc/celeritas_clip.c`)
  carries text only. Images and sound need a clipboard that is keyed by
  MIME type. SDL2 has text only (`SDL_SetClipboardText`); SDL3 has
  `SDL_SetClipboardData` / `SDL_GetClipboardData` with MIME types.
- On Windows (MSYS2) and macOS (Homebrew), "SDL2" is already sdl2-compat,
  which runs on SDL3 underneath (the testers report SDL 2.32.74
  (sdl2-compat)). So the testers already run SDL3 code; only Linux distros
  that ship classic SDL2 do not. The port is about reaching SDL3's newer
  functions, not about keeping SDL alive.
- SDL3 also gives exact refresh rates (numerator/denominator), a
  "display mode changed" event, real pixel sizes for high-DPI windows,
  per-window mouse modes and pen/touch events.

## What is in scope

About 2,300 lines:

| File | Lines | SDL use |
|---|---|---|
| `ui/sdl2.c` | 1,086 | window creation and flags, the event loop (keyboard, text input, mouse, wheel, window events), grab and relative mouse, cursors, full screen, the refresh-rate code (Celeritas), the window id via `SDL_GetWindowWMInfo`, hints, the window icon |
| `ui/sdl2-gl.c` | 320 | GL/GLES contexts, context sharing, swap, scanout texture and dmabuf |
| `ui/sdl2-2d.c` | 165 | SDL renderer, streaming texture, pixel formats, logical size |
| `ui/sdl2-input.c` | 65 | scancode to QEMU key code |
| `ui/sdl2-clipboard.c` | 93 | text clipboard peer (Celeritas) |
| `include/ui/sdl2.h` | 110 | `struct sdl2_console`, includes `SDL.h` and `SDL_syswm.h` |
| `audio/sdlaudio.c` | 500 | the SDL audio back end (callback model) |
| `system/main.c` | a few | includes `SDL.h` so SDL2 can wrap `main()` |
| `meson.build`, `meson_options.txt`, `ui/meson.build`, `audio/meson.build` | | `dependency('sdl2')`, `SDL2_image`, the `-Wundef` check, `x_keymap.c` |

`x_keymap.c` is built into the SDL module on X11 but the SDL code does not
use it (keys come as USB scancodes through `qemu_input_map_usb_to_qcode`).

The two `SDL_GetWindowWMInfo` uses are one call in `sdl2_display_init`: it
gives the console its native window id (HWND on Windows, X11 window on
X11) through `qemu_console_set_window_id`. The keyboard grab on Windows is
done by SDL itself (`SDL_HINT_GRAB_KEYBOARD`), not by QEMU code.

## Upstream QEMU and SDL3

- No SDL3 front end in upstream QEMU (11.x) and no SDL3 series found on
  qemu-devel as of December 2026. Upstream still builds against `sdl2`; on
  distros with sdl2-compat it runs on SDL3 that way. Check again (lore,
  patchew, GitLab "sdl3") before starting: if a series appears, follow its
  file names and structure so a later re-import costs less.
- Worth following meanwhile: "ui/sdl2: Explicitly specify EGL platform"
  (qemu-devel, June 2026; the thread says SDL3 via sdl2-compat already
  sets the platform correctly), and a reported 11.x regression where an
  SDL2 dmabuf change dropped VirGL glxgears from about 4,000 to 150 fps on
  X11 without Wayland. Both touch the code this plan rewrites.
- SDL's own help: `docs/README-migration.md` (every renamed or changed
  function, header by header) and `build-scripts/SDL_migration.cocci`
  (about 3,900 lines of Coccinelle rules: renames of functions, constants,
  event types and fields). The script does the mechanical renames. It does
  not fix the changed meaning of return values: most SDL3 functions return
  `bool` true on success where SDL2 returned 0 on success, so every
  `if (SDL_Foo(...))` must be checked by hand.

## SDL3 availability (December 2026)

| Platform | SDL3 | Note |
|---|---|---|
| Ubuntu 26.04 LTS | 3.4.2 (`libsdl3-dev`) | the development VM has it installed next to classic SDL2 2.32.10 |
| Ubuntu 25.04, 25.10 | 3.2.x | |
| Ubuntu 24.04 LTS, 22.04 LTS | none | build SDL3 from source, or use the SDL2 build |
| Debian 13 (trixie) | 3.2.x | |
| Debian 12 (bookworm) | none | |
| Fedora 42 and later, Arch, openSUSE Tumbleweed | yes | their SDL2 is sdl2-compat |
| MSYS2 (MINGW64, UCRT64) | `mingw-w64-*-sdl3` 3.2.x and later | SDL2 there is sdl2-compat |
| Homebrew | `sdl3` | `sdl2` there is sdl2-compat |

Minimum version for this plan: SDL 3.2.0 (the first stable SDL3 ABI, which
already has the MIME clipboard). Newer functions used only when present
(`SDL_VERSION_ATLEAST`).

## Options

**(A) Replace the SDL2 front end.** Rewrite `ui/sdl2*.c` and
`audio/sdlaudio.c` for SDL3 and drop SDL2.
- For: one code base, every later feature written once.
- Against: no SDL build at all on Ubuntu 22.04/24.04 and Debian 12 without
  building SDL3 by hand; every upstream change to `ui/sdl2*.c` (bug fixes
  like the EGL platform patch above) has to be ported by hand at each
  re-import, because the files no longer match.

**(B) A second front end next to SDL2.** New files for SDL3; SDL2 files stay.
- As literally asked (`-display sdl3` next to `-display sdl2` in one
  binary) it does not work well: SDL2 and SDL3 export hundreds of
  functions with the same names (`SDL_Init`, `SDL_CreateWindow`, ...), and
  their headers cannot meet in one file. Both in one binary only works as
  separate loadable modules (Linux module builds), not in the static
  Windows and macOS builds the testers use. Two copies of SDL also mean two
  event loops and two video subsystems in one process.
- Workable form: **one or the other per build**. The SDL3 files are built
  when SDL3 is found, otherwise the SDL2 files; `-display sdl` keeps its
  name, so no command line changes for anybody.

**(C) Keep SDL2, call only the SDL3 clipboard functions.**
- On sdl2-compat one could look up `SDL_SetClipboardData` in the SDL3
  library underneath. But the clipboard belongs to SDL3's video subsystem
  and its windows (on X11 the selection is owned by a window), and SDL3's
  clipboard events are swallowed or translated by sdl2-compat. On classic
  SDL2 (Ubuntu here) there is no SDL3 underneath at all. Fragile, and it
  only gets the clipboard.

**Recommendation: (B) in the "one or the other per build" form.**
- No platform loses its SDL display: old LTS distros keep building the SDL2
  files unchanged.
- The SDL2 files stay identical to upstream apart from the existing marked
  Celeritas changes, so re-imports stay cheap.
- Testers get SDL3 as soon as the build picks it, and image/audio
  clipboard, HiDPI and the better refresh rate are written once, for SDL3.
- The cost is two copies of about 1,800 lines of UI code for a while.
  Rule while both exist: a Celeritas fix in shared behaviour (refresh rate,
  clipboard, EGL guard) goes into both; new features go into SDL3 only.
- Later, when the SDL2 builds are no longer wanted (for example once
  Ubuntu 24.04 is out of scope, or if upstream gets its own SDL3 front
  end), delete the SDL2 files; that is option (A) then, at no extra cost.

Separate files rather than `#if SDL_MAJOR_VERSION` inside the SDL2 files:
the SDL3 differences touch almost every function (event types, float
coordinates, bool returns, window flags, renderer calls), so mixed files
would be unreadable and would not merge with upstream either.

## Work list

Each step builds and can be tested on its own. Sizes are lines changed or
written, and working time for one session.

### Step 1: build selection (about 60 lines, 0.5 day)

- `meson_options.txt`: new `sdl_api` option, `auto` (SDL3 if found, else
  SDL2), `2`, `3`. `sdl` and `sdl_image` keep their meaning.
- `meson.build`: `dependency('sdl3', version: '>=3.2.0')` when the option
  allows, else `dependency('sdl2')`; `SDL3_image` the same way. The
  `-Wundef` check only for SDL2. New `CONFIG_SDL3` next to `CONFIG_SDL`
  (`CONFIG_SDL` stays set for both, since `ui/console.c` and `system/vl.c`
  only care that an SDL display exists). Configure summary shows which.
- `ui/meson.build`: SDL3 build uses `sdl3.c`, `sdl3-2d.c`, `sdl3-gl.c`,
  `sdl3-input.c`, `sdl3-clipboard.c`; no `x_keymap.c`.
- `audio/meson.build`: `sdl3audio.c` for SDL3.
- `system/main.c`: include `SDL.h` only for SDL2. SDL3 does not replace
  `main()` unless `SDL3/SDL_main.h` is included, and QEMU does not need it
  (the display already runs on the main thread: `qemu_main = NULL`).
- Test: both `-Dsdl_api=2` and `=3` configure; the SDL2 build is unchanged.

### Step 2: SDL3 front end, 2D path (about 900 lines, 1.5 days)

Copy `ui/sdl2*.c` and `include/ui/sdl2.h` to `sdl3*` names (function
prefix `sdl3_`), run `SDL_migration.cocci` on them, then fix by hand:

- Headers: `<SDL3/SDL.h>`; `SDL_syswm.h` is gone.
- Window: `SDL_CreateWindow(title, w, h, flags)` (no position);
  `SDL_WINDOW_FULLSCREEN_DESKTOP` becomes `SDL_WINDOW_FULLSCREEN` (desktop
  mode is the default; exclusive modes need `SDL_SetWindowFullscreenMode`);
  `SDL_SetWindowFullscreen(win, bool)`.
- Events: `SDL_WINDOWEVENT` with sub-events becomes separate event types
  (`SDL_EVENT_WINDOW_RESIZED`, `_EXPOSED`, `_FOCUS_GAINED`,
  `_MOUSE_ENTER`, `_FOCUS_LOST`, `_RESTORED`, `_MINIMIZED`,
  `_CLOSE_REQUESTED`, `_SHOWN`, `_HIDDEN`, `_MOVED`, `_DISPLAY_CHANGED`),
  so `handle_windowevent` becomes cases in the main switch.
  `SDL_KEYDOWN` becomes `SDL_EVENT_KEY_DOWN`, `ev->key.keysym.scancode`
  becomes `ev->key.scancode`; `SDL_QUIT` becomes `SDL_EVENT_QUIT`;
  `SDL_CLIPBOARDUPDATE` becomes `SDL_EVENT_CLIPBOARD_UPDATE`.
- Text input is off by default in SDL3: call `SDL_StartTextInput(window)`
  for text-console windows only (graphic consoles must not get an input
  method popping up).
- Mouse: event coordinates and `xrel`/`yrel` are `float`; keep the integer
  scaling as now, rounding once. `SDL_GetMouseState(float *, float *)`;
  `SDL_WarpMouseInWindow` takes floats. Wheel `y` is a float: keep "sign
  only" as now. `SDL_SetRelativeMouseMode` becomes
  `SDL_SetWindowRelativeMouseMode(window, bool)`.
- Grab: `SDL_SetWindowGrab` becomes `SDL_SetWindowMouseGrab` plus
  `SDL_SetWindowKeyboardGrab`; `SDL_HINT_GRAB_KEYBOARD` is gone, the
  keyboard grab is now the explicit call (this is what keeps Alt-Tab and
  the Windows key going to the guest on Windows).
- Cursor: `SDL_ShowCursor(SDL_DISABLE)` becomes `SDL_HideCursor()`;
  `SDL_FreeCursor` becomes `SDL_DestroyCursor`;
  `SDL_CreateRGBSurfaceFrom(...)` becomes
  `SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_ARGB8888, data, pitch)`;
  `SDL_FreeSurface` becomes `SDL_DestroySurface`.
- Modifiers: `KMOD_*` become `SDL_KMOD_*`.
- Hints: `SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4 "1"` becomes
  `SDL_HINT_WINDOWS_CLOSE_ON_ALT_F4 "0"`; the X11 EGL hint becomes
  `SDL_HINT_VIDEO_FORCE_EGL`; check every other hint name in
  `SDL_hints.h` (the cocci script renames some, not all).
- Window id: `SDL_GetPointerProperty(SDL_GetWindowProperties(w),
  SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL)` on Windows,
  `SDL_GetNumberProperty(..., SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)` on X11
  (chosen at run time with `SDL_GetCurrentVideoDriver()`, since one SDL3
  build can run on X11 or Wayland).
- Icon: `SDL_MapRGB(icon->format, ...)` becomes `SDL_MapSurfaceRGB(icon,
  ...)`; with SDL3_image `IMG_Load` stays (check whether SDL 3.4's own
  PNG loading makes SDL3_image unnecessary).
- 2D renderer (`sdl3-2d.c`): `SDL_CreateRenderer(window, NULL)`;
  `SDL_RenderSetLogicalSize` becomes `SDL_SetRenderLogicalPresentation(r,
  w, h, SDL_LOGICAL_PRESENTATION_STRETCH)`; `SDL_RenderCopy` becomes
  `SDL_RenderTexture` with `SDL_FRect`; set
  `SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_NEAREST)` to keep SDL2's
  sharp pixels (SDL3 defaults to linear). Pixel format names: check each
  in `SDL_pixels.h`.
- Return values: every `if (SDL_Init(...))`-style test flips meaning.
- Test: `-display sdl` without GL on Linux X11: boot, keyboard incl.
  hot keys (Ctrl-Alt-G/F/0/2-9), relative mouse with grab, absolute
  mouse (tablet), full screen, window close, monitor console (text input).

### Step 3: GL path (about 250 lines, 1 day)

- `SDL_GL_DeleteContext` becomes `SDL_GL_DestroyContext`.
  `SDL_GL_MakeCurrent` returns `bool`: `sdl3_gl_make_context_current`
  must return `SDL_GL_MakeCurrent(...) ? 0 : -1` (QEMU expects 0 on
  success). `SDL_GLContext` is now a pointer to an opaque struct (still
  fits `QEMUGLContext`).
- Context attributes, sharing, the gl=on to ES fallback, swap interval:
  same calls.
- Viewport sizes: keep `SDL_GetWindowSize` in this step (the window is not
  high-DPI yet, see step 8), so behaviour matches SDL2.
- Keep the Celeritas EGL guard (`epoxy_has_egl()` before
  `eglGetCurrentDisplay()`), the dmabuf pre-check with the hidden dummy
  window, and the "rate only, size 0x0" first UI info.
- Wayland: SDL3 prefers Wayland over X11 when both exist (SDL2 preferred
  X11). With EGL on Wayland dmabuf works; X11-only details (window id)
  just stay unset. `SDL_VIDEO_DRIVER=x11` gives the old behaviour.
- Test: `-display sdl,gl=on` and `gl=es` with `virtio-gpu-gl-pci` and
  Vividus (see the test plan); dmabuf on/off; glmark2 numbers compared
  with the SDL2 build (the upstream glxgears regression above as a
  warning sign).

### Step 4: refresh rate and display changes (about 40 lines, 0.5 day)

- `SDL_GetWindowDisplayIndex` + `SDL_GetCurrentDisplayMode(idx, &mode)`
  become `SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win))`, which
  returns a pointer. Use `refresh_rate_numerator` /
  `refresh_rate_denominator` for exact mHz (59.94 Hz becomes 59940, not
  60000); fall back to `refresh_rate` (float) when the numerator is 0.
- Also react to `SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED` (the user changes
  the monitor's rate without moving the window), not only to
  moved/display-changed.
- Test: the guest sees the rate in the EDID (vividusprobe / chip debug
  output); 60 and 144 Hz monitors; moving between two monitors.

### Step 5: text clipboard on SDL3 (about 30 lines, 0.25 day)

- `sdl3-clipboard.c`: same peer, `SDL_GetClipboardText` /
  `SDL_SetClipboardText` / `SDL_HasClipboardText` (unchanged in SDL3),
  `SDL_EVENT_CLIPBOARD_UPDATE`. `SDL_EVENT_CLIPBOARD_UPDATE` now also says
  whether we own the clipboard (`event.clipboard.owner`, SDL 3.2.0 and later), which can replace
  the "last text" echo check. Image and sound come later (below).
- Test: host to guest and guest to host, with celclip, on X11 and
  Wayland; `CELERITAS_CLIPBOARD=0`.

### Step 6: SDL3 audio back end (about 300 lines, 1 to 1.5 days)

`audio/sdl3audio.c` (new file, `-audio sdl` keeps its name):
- SDL3 has no `SDL_AudioSpec.callback/samples`. Open with
  `SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
  get_callback, sdl)` (recording: `..._DEFAULT_RECORDING` with a put
  callback). The playback callback gets "how many bytes are wanted",
  fills a temporary buffer with the same ring-buffer copy as
  `sdl_callback_out` now, and hands it over with `SDL_PutAudioStreamData`.
  Recording reads with `SDL_GetAudioStreamData`.
- Locks: `SDL_LockAudioDevice` becomes `SDL_LockAudioStream`.
  Pause/resume: `SDL_PauseAudioStreamDevice` /
  `SDL_ResumeAudioStreamDevice` (streams start paused). Close:
  `SDL_DestroyAudioStream` (also closes the device).
- Formats: the stream converts, so the obtained format is the requested
  one. SDL3 has no unsigned 16-bit format: open as S16 and tell mixeng the
  voice is S16 (it converts). Big-endian formats exist (`SDL_AUDIO_S16BE`
  and so on), but there is no need to ask for them.
- Buffer size: no `samples` field; set `SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES`
  from the `buffer-length` option before opening, read back the real
  size with `SDL_GetAudioDeviceFormat`, and compute `hw->samples` from it
  as now.
- Keep the signal mask around opening (SDL3 still starts its own threads).
- SDL audio is not the default anywhere (Linux: PipeWire/PulseAudio/ALSA
  first; Windows: DirectSound; macOS: CoreAudio), so a regression here
  hits only users who chose `-audio sdl`.
- Test: AHI playback (Workbench sounds, a MOD player), recording if a
  guest program uses it, underruns at 1/2/4 buffers, start/stop many times.

### Step 7: Windows and macOS builds (about 30 lines, 1 day + tester time)

- Windows: add `mingw-w64-x86_64-sdl3` (and SDL3_image) to the MinGW
  cross sysroot used for the tester builds and to `docs/setup.md`
  (MSYS2 package list). Ship `SDL3.dll` next to `qemu-system-ppc.exe`
  instead of `SDL2.dll`. Check: keyboard grab (Alt-Tab, Windows key,
  Alt-F4 kept from Windows), the window id, `gl=on` with WGL (no EGL: the
  EGL guard must hold), the Windows timer patch untouched.
- macOS: `brew install sdl3` in the tester instructions; check `gl=core`
  (Apple OpenGL 4.1) and `gl=es` through ANGLE on Metal (SDL3 creates
  GLES contexts with EGL when `SDL_GL_CONTEXT_PROFILE_ES` is asked for
  and ANGLE's `libEGL.dylib`/`libGLESv2.dylib` are found;
  `SDL_HINT_EGL_LIBRARY` / `SDL_HINT_OPENGL_LIBRARY` point at them if
  needed), the Cmd key and the grab hot keys (⌃⌥G).

### Step 8: high-DPI (about 80 lines, 0.5 to 1 day)

- Opt in with `SDL_WINDOW_HIGH_PIXEL_DENSITY`. GL viewport and blit sizes
  from `SDL_GetWindowSizeInPixels`, mouse scaling stays in window
  coordinates, and `SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED` triggers a
  redraw. Whether the guest gets the pixel size (a sharp 2x Workbench) or
  the point size (as now) is a user choice (see questions); a display
  option `-display sdl,hidpi=on|off` is the likely form.
- Test: macOS Retina (tester), Windows at 150 % scaling, Linux Wayland
  with fractional scaling.

### Step 9: switch the default and documentation (0.5 day)

- `sdl_api=auto` already prefers SDL3; README build line, `docs/setup.md`
  package lists (Debian/Ubuntu `libsdl3-dev`, Fedora `SDL3-devel`, MSYS2,
  Homebrew), `docs/reference.md` (what `-display sdl` does on SDL3),
  `docs/development.md` (files table, the "fix both" rule).

## What could be lost or regress, and how it is handled

| Risk | Handling |
|---|---|
| Linux without SDL3 (Ubuntu 22.04/24.04, Debian 12) | The SDL2 files stay and are built there (`sdl_api=auto`). Image/audio clipboard and HiDPI are SDL3-only and say so in the docs. Building SDL3 from source (CMake, a few minutes) is documented as the way to get them there. |
| Upstream re-import cost | SDL2 files stay upstream-identical apart from the marked Celeritas changes; SDL3 files are ours. At each re-import, look at upstream's `ui/sdl2*.c` diff and port real bug fixes to the SDL3 files (a short checklist item in `docs/development.md`). |
| SDL audio back end | New file, same `-audio sdl` name; not a default anywhere. Tested on its own (step 6). |
| High-DPI | Step 2-7 keep SDL2's point-size behaviour exactly; HiDPI comes as its own step with an option. |
| ANGLE / GLES on macOS | Same mechanism as SDL2 (EGL on Cocoa). If SDL3 does not find ANGLE by itself, the library hints point at it. The tester checks `gl=es` before the SDL3 build becomes the default there; until then the macOS build can use `-Dsdl_api=2`. |
| Windows keyboard grab | SDL3 keeps the low-level keyboard hook; it is now asked for with `SDL_SetWindowKeyboardGrab` instead of a hint. Tester check: Alt-Tab and the Windows key reach the guest while grabbed, not before. |
| Refresh-rate code | Ported in step 4, more exact than before; the "rate only, size 0x0" first message kept. Checked with the guest's EDID. |
| Wayland becomes the default on Linux | Grab and window id differ on Wayland (no X11 window id; keyboard grab needs compositor support). Documented; `SDL_VIDEO_DRIVER=x11` as the way back. |
| Text input behaviour | SDL3 needs `SDL_StartTextInput` per window: only text consoles get it, so the guest's keyboard path (scancodes) is unchanged. |
| Bool return values | Checked by hand in every converted function (the cocci script does not do it). |
| Pixel scaling in the 2D path | Nearest-neighbour set explicitly. |
| Performance | glmark2 and the Vividus test set compared between the SDL2 and SDL3 builds on the same machine before switching the default. |

## Test plan

Linux (here):
- Build both `sdl_api=2` and `sdl_api=3`; the SDL2 build must be
  byte-for-byte the same objects as before for the SDL2 files.
- X11 (Xvfb `:99` for automated runs, plus the real desktop for interactive
  checks) and Wayland (weston): boot to Workbench with `-display sdl`
  (2D), `-display sdl,gl=on`, `-display sdl,gl=es`.
- Input: hot keys, grab/ungrab, relative and absolute mouse, wheel,
  full screen on/off, window close and `window-close=off`, monitor console.
- Vividus GL with `virtio-gpu-gl-pci`, `gl=on` and `gl=es`: the Vividus
  test archive's `vividustest tri` (PASSED), `vividustest caps`, the GL
  demos used before (Seascape, Chaos Theory), glmark2-style numbers
  against the SDL2 build; refresh rate in the EDID (vividusprobe).
- Clipboard: text both ways with celclip, on X11 and Wayland, plus a VNC
  client at the same time (three peers).
- Audio: `-audio sdl` playback and recording as in step 6.
- Guest use follows the usual rules for the host guest (prepare and check
  it first, stop it after).

Windows:
- MinGW cross build here with SDL3 from the MSYS2 packages; it must link,
  and start under Wine as a smoke test if Wine is available.
- Tester build (windows-test-N): GL on with WGL (and `gl=es` if their
  driver offers it), keyboard grab, Alt-F4, clipboard both ways, refresh
  rate on their monitor, `-audio sdl` if they can.

macOS (tester only, no Apple toolchain here):
- Homebrew SDL3; `gl=core` and `gl=es` (ANGLE); Retina with HiDPI off and
  on; clipboard; Cmd and grab hot keys; `-audio sdl`.

## What SDL3 enables afterwards

**Image clipboard.** QEMU's clipboard (`ui/clipboard.h`) has one type,
`QEMU_CLIPBOARD_TYPE_TEXT`. Add `QEMU_CLIPBOARD_TYPE_IMAGE_PNG` (the
VNC peer ignores types it does not know). The SDL3 peer offers PNG with
`SDL_SetClipboardData` (data on request, which fits QEMU's
request/update model) and reads host images with
`SDL_GetClipboardMimeTypes` / `SDL_GetClipboardData("image/png")` (X11, Wayland and macOS usually offer PNG directly; check what SDL3
offers for the Windows bitmap formats, CF_DIB). The guest side (celclip and the
`celeritas_clip` device) needs a type field and conversion between IFF
ILBM (what AmigaOS clipboard units hold, `FORM ILBM`) and PNG. Best place
for the conversion: on the host in QEMU (libpng is available through
a new optional dependency, or SDL 3.4's own PNG functions if they are enough), so the guest only
moves IFF bytes, and the 1 MB limit gets raised for images. Size: 3 to 5
days including the guest part.

**Audio clipboard.** Same path with `audio/wav` (`audio/x-wav` on some
desktops) on the host and IFF 8SVX in the guest. Few host programs put
sound on the clipboard (audio editors do), so this is lower value; 2 to
3 days once the image work has added types.

**Other things SDL3 gives:**
- Exact refresh rates and mode-change events (step 4).
- HiDPI with real pixel sizes, and `SDL_GetWindowDisplayScale` to pick a
  sensible guest screen size (step 8).
- Pen and touch events (`SDL_EVENT_PEN_*`, `SDL_EVENT_FINGER_*`): a
  graphics tablet could drive the guest's tablet device with pressure.
- File drop with MIME info (`SDL_EVENT_DROP_FILE`): drop a host file on
  the window to copy it into the guest through celfs.
- `SDL_SetWindowsMessageHook` / X11 event hook replacing the removed
  `SDL_syswm` if we ever need native events.
- SDL3's GPU API (Vulkan/Metal/D3D12) as a possible future path for the
  2D display on macOS without OpenGL; not for virgl, which needs GL.

## Effort

| Part | Session time |
|---|---|
| Steps 1-5 (build, 2D, GL, refresh, text clipboard) | 3.5 to 4 days |
| Step 6 (audio) | 1 to 1.5 days |
| Step 7 (Windows/macOS builds) | 1 day, plus 1 to 2 weeks of tester round trips |
| Step 8 (HiDPI) | 0.5 to 1 day |
| Step 9 (default and docs) | 0.5 day |
| **SDL3 port total** | **about 7 to 8 days**, 2 to 3 weeks wall-clock with testers |
| Image clipboard (afterwards) | 3 to 5 days |
| Audio clipboard (afterwards) | 2 to 3 days |

## Open questions for the user

1. Is option (B), "SDL3 or SDL2 chosen at build time, `-display sdl`
   unchanged", fine, or do you want SDL2 dropped at once (option A) and
   older distros left without the SDL display?
2. Which Linux releases must keep building with an SDL display? If Ubuntu
   24.04 and Debian 12 do not matter, the SDL2 copy can go sooner.
3. Wayland: SDL3 picks Wayland first on Linux desktops. Keep that, or
   force X11 by default as SDL2 effectively did?
4. HiDPI: should a Retina/150 % window give the guest the real pixel size
   (sharper, larger guest screen) or stay at the point size as now? Or an
   option, default off?
5. Image clipboard: convert IFF ILBM to/from PNG on the host (in QEMU) or
   in the guest (celclip with datatypes)? The plan assumes the host.
6. Is the SDL audio back end worth porting at all, given that no platform
   uses it by default? It could be left out of SDL3 builds instead (saves
   1 to 1.5 days).
7. Should the Windows tester builds switch to SDL3 as soon as step 7
   passes, or only after a parallel SDL2/SDL3 comparison round?
