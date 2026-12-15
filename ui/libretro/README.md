# xemu libretro core

Builds xemu as `xemu_libretro.{dll,so,dylib}` instead of the standalone
executable. The Windows build (cross-compiled, as CI does for xemu itself) and
the Android build have been tested; Linux and macOS have not been tried.

```bash
./build.sh -p win64-cross --libretro    # dist/xemu_libretro.dll
./build.sh --libretro                   # native; same as configure --enable-libretro
```

### Android

```bash
ANDROID_NDK_ROOT=... ANDROID_DEPS=... ./build.sh -p android   # dist/xemu_libretro_android.so
```

`ANDROID_DEPS` is a prefix with static glib (plus libffi, pcre2, intl), pixman,
libslirp, libsamplerate, libpcap and SDL3 built for `aarch64-linux-android`.
SDL is only there for its headers and platform independent helpers; none of
it that needs a Java side is called. There is no desktop GL on Android, so
this build has no GL at all (`--disable-opengl`): the Vulkan renderer is the
only one, and its display image is read back.

The DSP JIT is a Rust library that xemu downloads prebuilt, and nobody
publishes it for Android. Without it the interpreter is used. To have it,
build it from the source of the version that `subprojects/dsp56300/meson.build`
names and leave the archive where a download would have gone:

```bash
rustup target add aarch64-linux-android
git clone --branch v0.1.3 https://github.com/mborgerson/dsp56300 && cd dsp56300
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$NDK_BIN/aarch64-linux-android29-clang
export CC_aarch64_linux_android=$CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER
RUSTUP_TOOLCHAIN=stable cargo build --release --target aarch64-linux-android -p dsp56300-emu-ffi
# dsp56300-0.1.3-aarch64-linux-android/{lib/libdsp56300_emu_ffi.a,include/dsp56300.h}
# as dsp56300-0.1.3-aarch64-linux-android.tar.gz into subprojects/dsp56300/
```

Tested on a Quest 3 (Adreno 740): Halo runs at its native 30 fps. What it took
beyond building, all in `hw/xbox/nv2a/pgraph/vk/` and harmless elsewhere:

- The geometry shader stage cannot be used for ordinary draws on Adreno, see
  `avoid_geometry_shader` in `GPUProperties`. Quads, lines and the line and
  point polygon modes still go through it.
- Images are initialized when created; mobile GPUs do not hand out zeroed
  memory.
- The scratch buffers respect `maxMemoryAllocationSize` and are much smaller
  on integrated GPUs.
- Mapped memory is required to be coherent, shaders declare that they need
  infinities and NaNs preserved, and `A4R4G4B4` textures use the mandatory
  `R4G4B4A4` format with the components rotated.

Android only loads Vulkan layers for debuggable applications.
`XEMU_VK_LAYER_PATH=<libVkLayer_khronos_validation.so>` chains the validation
layer in by hand instead (`vk/layer-shim.c`), which also works for a test host
started from `adb shell`.

## Setup

Put these in `<system directory>/xemu/` (a frontend that already gives the core
a system directory named `xemu` is detected, and the files are also found
directly in the system directory):

| File | |
|---|---|
| `mcpx_1.0.bin` | MCPX boot ROM, 512 bytes |
| `Complex_4627v1.03.bin` | Flash ROM / BIOS. Any 256 KiB or 1 MiB `.bin` is accepted |
| `xbox_hdd.qcow2` | Hard disk image |
| `xbox_eeprom.bin` | Optional, generated on first start |

The machine writes to its hard disk (game saves, caches, profiles) and its
EEPROM (dashboard settings), so those are save data: on first use they are
copied to `<save directory>/xemu/`, and from then on only the copies are used
and the files in the system directory stay as they were. Delete the copies to
start over. The "Hard Disk Image" core option uses the image in the system
directory in place instead, which suits large images with installed software.
Memory units enabled through the core options are 8 MiB FATX images in the
same folder of the save directory: `memory_unit_port<N>.img` for the top slot
(A) of a controller and `memory_unit_port<N>b.img` for the bottom one (B).
The options are applied while a game runs, and a unit that is disabled has
been unplugged and its image closed by the time `retro_run()` returns, so a
frontend can swap the files. A message tells when the console has detected a
unit and when it first reads from and writes to it, since few games show
memory units and the stock hard disk image has no dashboard that would. Written images are flushed once the guest
stops writing, so that a frontend that gets killed does not take a save with
it.

The shader cache is written to the system folder. An `xemu.toml` placed there is
read like the standalone configuration file (it is never written back), which
is the way to reach settings that have no core option; core options win where
both exist.

Content is an XISO image. Starting without content boots the dashboard.

## How it works

With **Deterministic Timing** (`xemu_deterministic`, off by default, read when
the machine is created) the machine runs in step with the frontend:

- QEMU counts instructions (`-icount shift=1,sleep=off`): the guest's clock
  is 2 ns an instruction, and idle time passes at once. Each `retro_run()`
  runs the vCPU for 16666667 ns of that clock and returns with it parked at
  the frame's end (`icount_run_until()`), so the frontend's frame rate is
  1e9 / 16666667.
- Nothing the guest can see happens at a moment of the host's choosing: the
  GPU's FIFO runs to idle after every register write of the guest's, the
  APU's frames and the vblank come from QEMU_CLOCK_VIRTUAL timers, disk
  requests finish at the instant they were made, AC'97 playback and the RTC
  run on guest time, input is read whenever the guest asks, and an EEPROM
  generated for a console is the same every time.
- The picture is the one of the frame's end, and the audio is all the APU
  made in the frame.

Disabled, it is the core as before:

- The machine free-runs in real time on QEMU's own threads, exactly as in
  standalone xemu. `retro_run()` fetches the most recent frame, takes one video
  frame worth of audio out of the APU's output queue and forwards input. The
  APU throttles on that queue, as it does on a sound card's. There are no save
  states, no rewind, no run-ahead and no fast-forward. A frontend that answers
  `GET_CAN_DUPE` is given a `NULL` frame when the picture is the one it
  already has, which is every other frame of a game that draws 30 a second.
- The guest's vblank follows `retro_run()`: each call posts one as it
  returns, and the core's own 60 Hz clock takes over only while the frontend
  is not calling (two intervals without one). A vblank of its own clock beat
  against the frontend's: a 30 fps game's flip landed now just before and now
  just after the frontend picked a frame up, a judder of a 50 ms frame and a
  17 ms one twice a second. `retro_run()` waits at most 20 ms for its frame
  (a frame takes a few) and shows the last one again rather than hold the
  frontend, its audio and its vblanks while the GPU emulation is busy.
- The OpenGL renderer's `shader_cache_list`, which names the compiled shaders
  to load at start, is rewritten 5 s after shaders were added to the cache,
  not only as the machine shuts down: a frontend that keeps the machine until
  its process exits never shut it down, so every run compiled every shader
  again, and the game stalled the first time each one was drawn.
- All calls into QEMU are made from a "core thread" that plays the part of
  the main thread of `ui/xemu.c`. The frontend's thread only talks to it
  through the mailboxes in `core.c`, `input.c` and `audio.c`.
- The machine is created by the first `retro_load_game()` and lives until the
  process exits. `retro_unload_game()` pauses it (which flushes the disk
  images) and ejects the disc; the next `retro_load_game()` inserts the new
  disc, resets and resumes. Options that are baked into the machine (renderer,
  memory, AV pack, ...) therefore need the frontend to be restarted.
- The library pins itself in memory when it is loaded. QEMU starts threads
  from constructors, so a frontend that loads the core just to query it and
  unloads it again would otherwise pull the code out from under them.
- Frontends also load copies of the core file, one per instance they create
  (libretro-godot does). Every copy is a module with its own QEMU, and any of
  them can run a machine, but a machine holds its disk images open and cannot
  be torn down. So there is one machine per *console*, the "Console" option
  (`xemu_console`, 1-8, read at load): a module loading content drives the
  machine of that console wherever it runs, parked since an earlier game, and
  creates one only when the console has none. The registry of machines lives
  in the module loaded first, which leaves its address in the
  `XEMU_LIBRETRO_MACHINES` environment variable; a module forwards the calls
  of its frontend instance to the machine it is bound to. Several consoles run
  at once, each with its own hard disk, EEPROM and memory units; loading a
  console that is already running fails with a message.
- Video is a software framebuffer, which makes the core independent of the
  frontend's video driver at the cost of a readback per frame. The Vulkan
  renderer reads its display image back itself and needs no GL. The OpenGL
  renderer presents through a texture in a context group owned by the core,
  which is drawn into an FBO on a hidden SDL window's context and read back;
  that one needs an OpenGL 4.0 driver.

## Frontend facing features

- Controller ports 1-4: `Xbox Controller` (Duke), `Xbox Controller S`, `None`;
  analog triggers, both sticks, rumble. RetroPad B/A/Y/X are A/B/X/Y, L/R are
  White/Black, L2/R2 the triggers, Select is Back.
- Core options (v2 with categories, v1 fallback): memory, AV pack, boot
  animation, hard FPU, hard disk location, renderer, internal resolution scale,
  aspect ratio, output filtering, shader cache, DSP and its engine (JIT or
  interpreter), HRTF, voice resampler
  (linear by default on Android, sinc elsewhere), and a memory unit
  for each of the two expansion slots of every port.
- Consoles 2-8 keep their files in `<save directory>/xemu/console<N>/`: a hard
  disk copied from the system directory (never used in place) and an EEPROM
  generated for them, never copied, so each has a MAC address of its own.
- The Ethernet port, on a frontend that offers link interface v1
  (`RETRO_ENVIRONMENT_GET_LINK_INTERFACE`, `libretro.h`) and with
  Deterministic Timing: link port 0, protocol `ethernet` on a shared medium (a
  hub every console in the session is on), clock 1 GHz (the guest's ns), one
  message per Ethernet II frame, broadcast to every console on the bus, which
  is the wire the frontend's Dolphin and PCSX2 cores speak too. `net.c` puts a
  client on the NIC's hub. Each `retro_run()` advances at its start, at every
  grant it stops the vCPU at, and publishes its end; it promises 2 ms ahead,
  so what the NIC sends is stamped at that promise, and what arrives is handed
  to the NIC at its landing tick. The link is up while another console is on
  the hub, so games find each other the way two consoles on a crossover cable
  did (system link needs no DHCP server).
- Save states, with Deterministic Timing: the machine as QEMU migrates it
  (RAM, devices, the guest's clock), what the guest has written to its hard
  disk (kept in memory, see `block/xemu-cow.c`, and never written to the
  image, so nothing the guest saves there outlives the session but in a save
  state), and the link's state. A save is loaded straight back, so the machine
  runs on from it as it does from the save loaded. Rewind works; a state is
  about 30 MB.
- `xemu_libretro.info` in this directory is the matching core info file.

Set `XEMU_LIBRETRO_LOG=<file>` to send the core's stdout/stderr (QEMU's own
messages do not go through the frontend's log interface) to a file, and
`XEMU_LIBRETRO_DEBUG=1` for periodic notes about the video path and the
renderer's counters. `XEMU_LIBRETRO_PACE=1` logs, every 10 s at WARN, how
evenly the game presents: the intervals between the guest's flips, between new
frames reaching the frontend and between `retro_run()` calls, and how long
each call waited for its frame (median, p99, max, and hitches over half as
long again as the median), with the shader compiles in the window and in the
frames that came over 50 ms late, and how many vblanks the core's own clock
gave. `XEMU_LIBRETRO_TRACE=<pattern>[,<pattern>...]` enables
QEMU trace events, e.g. `usb_msd_*,usb_desc_*` to watch a memory unit. Use
patterns with a wildcard, the name of a single event has been seen to enable
nothing, and set `XEMU_LIBRETRO_LOG` as well where the frontend has no console.
