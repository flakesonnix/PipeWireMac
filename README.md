# PipeWireMac

PipeWire, running natively on macOS — no Linux VM, no container.

A local PipeWire daemon plus WirePlumber provide the graph, default-device
routing and linking policy, while a small CoreAudio bridge exposes the Mac's
default input and output devices as PipeWire nodes
(`coreaudio.output` / `coreaudio.input`). Native PipeWire clients, `pw-play`,
`pw-record` and friends then work exactly like on Linux, against the real
Mac hardware.

## Quick start

Requirements: macOS (built and tested on macOS 15, Intel x86_64), Xcode
Command Line Tools. **glib/gettext are not compiled** — they are downloaded
as prebuilt conda-forge binaries via micromamba. Only PipeWire, WirePlumber
and the bridge are compiled from source.

```sh
./build.sh          # first build: downloads pinned tarballs, applies port/
./pw-mac start      # daemon + WirePlumber + CoreAudio bridge
```

In another terminal:

```sh
./pw-mac pw-play song.wav
./pw-mac pw-record out.wav
./pw-mac wpctl status
./pw-mac pw-dump | less
```

Stop with `Ctrl-C` in the `pw-mac start` terminal.

For the microphone, start with `./pw-mac start --input` and allow
**PipeWireCoreAudio** under *System Settings → Privacy & Security →
Microphone* when macOS asks (or toggle it there manually). Playback-only
needs no permission.

## Usage

```
pw-mac start [--input | --input-only]   # run daemon + session manager + bridge
pw-mac pw-play|pw-record|pw-link|pw-dump|wpctl [ARGS...]
pw-mac run COMMAND [ARGS...]            # run any command inside the session
```

`pw-mac` sets up the private runtime directory and all `PIPEWIRE_*` /
`SPA_PLUGIN_DIR` / `WIREPLUMBER_*` variables, so every subcommand talks to
this project's daemon regardless of your shell environment. The socket
lives in `$PW_MAC_RUNTIME_DIR` or `$DARWIN_USER_TEMP_DIR/pw-mac`
(default: `~/Library/Caches`-free per-user temp dir).

### Explicit devices

By default the bridge follows the current macOS default input/output
devices. To bind specific devices instead (by Core Audio device UID), pass
`--input-device=UID` / `--output-device=UID`, optionally with
`--input-name=` / `--output-name=` and `--input-description=` /
`--output-description=` to control the PipeWire node names. Naming an input
device implies `--input`. Example — capture a BlackHole loopback as
`bh.capture` and play to a specific hardware output as `hw.playback`:

```
./pw-mac start --input-device=<BlackHole-UID> --input-name=bh.capture \
               --input-description="BlackHole Capture" \
               --output-device=<hardware-UID> --output-name=hw.playback \
               --output-description="Hardware Playback"
```

This is the building block for putting a DSP chain (e.g. EasyEffects)
between system audio (routed to BlackHole as the macOS default output) and
the real speakers. Note the bridge binds its device at startup; changing
the macOS default device mid-session requires a restart for
default-bound endpoints.

## How it works

```
pw-play ─┐                                ┌─ pw-coreaudio (CoreAudio)
pw-record┤  PipeWire socket (unix)        │    default output @ 48 kHz
clients ─┼────────────► pipewire daemon ──┼─► WirePlumber: defaults,
             ▲                            │    format negotiation, linking
             └──── pw-dump / pw-link / pw-metadata / wpctl
```

- **PipeWire 1.6.12** is patched for Darwin (`port/pipewire-macos.patch`):
  epoll/eventfd/timerfd/signalfd via
  [epoll-shim](https://github.com/jiixyj/epoll-shim) (kqueue), a socket-based
  eventfd that survives `SCM_RIGHTS` fd passing, `SO_NOSIGPIPE`/`accept4`/
  `pipe2`/`clock_nanosleep` fallbacks (`port/darwin-compat.h`), macOS peer
  credentials (`getpeereid`/`LOCAL_PEERPID`), tmpfile-backed mempools
  instead of memfd, `.dylib` module loading, and Mach-O-safe log-topic
  registration.
- **WirePlumber 0.5.12** gets a small `macos` profile
  (`port/10-macos-wireplumber.conf`): the standard linking policy against
  the bridge nodes, with D-Bus/portal/logind features disabled.
- **pw-coreaudio** (`coreaudio.c`) is a PipeWire client that owns two
  AudioQueue endpoints (default output, and default input with `--input`)
  and shuttles float32 samples through ring buffers at a fixed 48 kHz /
  512-frame quantum. It ships inside `PipeWireCoreAudio.app` so macOS TCC
  attributes microphone access to the bundle (`port/microphone.plist`).

## Layout

```
build.sh                 # pinned downloads + patches + build + app bundle
pw-mac                   # launcher/session front-end (python3)
coreaudio.c              # CoreAudio <-> PipeWire bridge
port/
  darwin-compat.h        # forced-include compatibility shim for PipeWire
  pipewire-macos.patch   # PipeWire 1.6.12 Darwin port
  wireplumber-macos.patch
  10-macos.conf          # daemon: 48 kHz, no module-rt, no pipewire-pulse exec
  10-macos-wireplumber.conf
  microphone.plist       # bridge app bundle Info.plist
build/                   # everything generated (gitignored)
```

## Limitations

- Fixed 48 kHz / stereo (mono sources are upmixed by the graph); output and
  input follow the *current macOS default device*, unless specific devices
  are bound with `--input-device=` / `--output-device=`.
- No ALSA, V4L2, Bluetooth, JACK or D-Bus backends — PipeWire's portable
  core plus the non-Pulse client protocol only.
- PulseAudio-protocol `load-module` builtins are unavailable on Mach-O
  (ELF section registry); `pipewire-pulse` basics still work.
- Per-plugin log-topic filtering is unavailable on Mach-O; logging works.
- macOS has no realtime scheduling for the graph threads; the bridge keeps
  queue latency at ~512 frames to compensate.

## License

MIT/Expat for the project code in this repository (`coreaudio.c`, `pw-mac`,
`build.sh`, configs). Upstream PipeWire/WirePlumber/epoll-shim keep their
own licenses — see `COPYING` in each release tarball fetched by `build.sh`.
