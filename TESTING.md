# Testing LInVx

This document covers native tests, manual game checks, and automatic GTA IV benchmark runs. See [README.md](README.md) for build prerequisites and general usage.

The reference workloads are the official unmodified GTA IV releases 1.0.0.0, 1.0.4.0, and 1.0.7.0, plus vanilla Episodes from Liberty City (EFLC) 1.1.2.0.

## Build and native tests

```sh
cmake -S . -B build
cmake --build build -j
./scripts/build-dxvk-native.sh
ctest --test-dir build --output-on-failure
```

`ctest` currently runs:

- `pe32dump_help`
- `win32_smoke` (Win32 API, loader, WMI/OLEAUT32, DirectSound, heap, critical-section, and concurrency tests)

If the DXVK libraries are not under `build/dxvk-native/lib/`, point LInVx at them with `LINVX_DXVK_DIR`. The optional DXVK-Sarek backend is built with `./scripts/build-dxvk-native.sh sarek` and selected with `--dxvk-backend sarek` or `LINVX_DXVK_BACKEND=sarek`.

For freeze/hang diagnostics, configure a separate build directory so the instrumentation stays out of normal runs:

```sh
cmake -S . -B build-freeze -DLINVX_FREEZE_DIAGNOSTICS=ON
cmake --build build-freeze -j
```

## Running the game manually

Before starting a test, stop any previous `linvx` process:

```sh
pkill -9 -x linvx 2>/dev/null || true
```

Load-only sanity check (maps images and prints the import report without executing):

```sh
./build/linvx /path/to/GTAIV.exe
```

Execute the game:

```sh
DISPLAY=:0.0 ./build/linvx --execute /path/to/GTAIV.exe
```

EFLC launches the same way with `/path/to/EFLC.exe`; LInVx seeds its `InstallFolder` registry key from the executable directory.

Useful LInVx options (these go **before** the executable path):

| Option | Purpose |
|---|---|
| `--execute` | Run the title's entry point |
| `--windowed` | Use a normal resizable LInVx window instead of borderless desktop fullscreen |
| `--timeout SECONDS` | Optional execution timeout |
| `--asi` | Optionally load `*.asi` plugins from the executable directory, `scripts/`, `plugins/`, and `update/`, and serve read-only files from `<exe dir>/update` over the game tree |
| `--asi-dir DIR` | Additionally scan `DIR` for `*.asi` plugins (implies `--asi`) |
| `--help` | Show LInVx usage |

Arguments **after** the executable path are passed through to the title, for example:

```sh
DISPLAY=:0.0 ./build/linvx --execute /path/to/GTAIV.exe -benchmark
```

This distinction matters: `--windowed` is a LInVx option, while `-windowed` is a GTA IV option.

Manual checks for a release:

1. Game reaches the main menu, accepts input, and plays audio.
2. A normal game can start and render 3D gameplay without crashes or hangs.
3. The built-in benchmark completes and writes a new result file.
4. The loader reports no `missing import` / `unimplemented import called`, and the run exits without `linvx: fault`.

For gameplay correctness checks, cap the frame rate at 60 FPS. Some title behavior is
frame-rate sensitive and can be incorrect at uncapped frame rates; for example, in
GTA IV 1.0.7.0 a hot dog vendor can appear buried after the first mission when running
uncapped.

A quick loader stress check is to stand on top of a police car and run away. If the
game does not freeze, the loader is almost certainly working as intended.

A passing built-in benchmark is also a loader correctness gate: if the benchmark
completes and writes a new result file, the loader is working properly.

### DXVK frame limiting and FPS display

DXVK can cap the frame rate and display the current frame rate. For a one-run
override:

```sh
DISPLAY=:0.0 DXVK_CONFIG='dxvk.maxFrameRate = 60' DXVK_HUD=fps \
  ./build/linvx --execute /path/to/GTAIV.exe
```

The same settings can be placed in a DXVK configuration file, for example
`dxvk.conf`:

```ini
dxvk.maxFrameRate = 60
dxvk.hud = fps
```

```sh
DISPLAY=:0.0 DXVK_CONFIG_FILE=/path/to/dxvk.conf \
  ./build/linvx --execute /path/to/GTAIV.exe
```

Omit `dxvk.maxFrameRate` for uncapped runs. The FPS overlay can also be enabled
without a config file with `DXVK_HUD=fps`.

## Performance profiling

Use `perf record` with user-space callchains for loader or title-performance
investigations. If `perf_event_paranoid` rejects normal callgraphs, add
`--user-callchains`.

Capture a live gameplay session:

```sh
pkill -9 -x linvx 2>/dev/null || true
DISPLAY=:0.0 DXVK_HUD=fps ./build/linvx --execute /path/to/GTAIV.exe \
  >gtaiv-perf.log 2>&1 &
game_pid=$!

# Wait for the game to reach gameplay, then start profiling:
perf record -e task-clock:u -F 49 --call-graph dwarf,8192 --user-callchains \
  -p "$game_pid" -o perf-gameplay.data

# Press Ctrl-C to stop profiling after playing, then quit the game.
perf report -i perf-gameplay.data --stdio --no-children --sort symbol
```

Capture a benchmark run directly:

```sh
pkill -9 -x linvx 2>/dev/null || true
DISPLAY=:0.0 perf record -e task-clock:u -F 99 --call-graph dwarf,8192 \
  --user-callchains -o perf-benchmark.data -- \
  ./build/linvx --execute /path/to/GTAIV.exe -benchmark
perf report -i perf-benchmark.data --stdio --no-children --sort symbol
```

Benchmark results are written to:

```text
~/Documents/Rockstar Games/GTA IV/Benchmarks/Benchmark*.txt
~/Documents/Rockstar Games/TLaD/Benchmarks/Benchmark*.txt   # EFLC -benchmark 1
~/Documents/Rockstar Games/TBoGT/Benchmarks/Benchmark*.txt  # EFLC -benchmark 2
```

DXVK logs (`linvx_d3d9.log`, `linvx_dxgi.log`) are written in the game executable's directory.

The benchmark hardware section should reflect the host configuration and contain populated values:

- OS: host distribution/OS name
- Kernel: host kernel string
- Video adapter: host GPU / Vulkan adapter name
- Video driver version: `0.00`
- Audio adapter: host audio adapter/device name
- CPU: host processor name

### Benchmark frame-rate note

GTA IV's benchmark is paced by the game's own frame limiter. Its timing code targets a 15 ms frame interval, producing roughly **66.6 FPS**, including with `-noswapdelay` and `-frameLimit 0`. This is not a LInVx or DXVK vsync cap; treat ~66.6 FPS as expected benchmark behavior rather than a regression.

## Automatic benchmark testing

Requirements:

- A working display for DXVK/SDL2 (the examples use `DISPLAY=:0.0`).
- A built `build/linvx` and built DXVK-native libraries for the selected backend (`upstream` by default, or `sarek`).
- The three game installations at known paths.
- No other `linvx` process running.

A full automatic benchmark run takes roughly 80–90 seconds from process start through shutdown. Use a timeout of at least 180 seconds; do not use a 75-second timeout because it kills a healthy run before it finishes.

Single run:

```sh
pkill -9 -x linvx 2>/dev/null || true
DISPLAY=:0.0 timeout -s KILL 180 ./build/linvx --execute /path/to/GTAIV.exe -benchmark
```

`-benchmark` makes GTA IV run the benchmark immediately and exit after writing its result. For EFLC, pass `-benchmark 1` for The Lost and Damned or `-benchmark 2` for The Ballad of Gay Tony. A passing run exits with status `0`, contains no `linvx: fault` line, and creates a new benchmark file in the corresponding `Benchmarks/` directory.

### Loop over all three versions

Set the paths below to your installations, then run the script. It stops any stale `linvx`, records the previous newest benchmark file, runs with a 180-second timeout, fails if the process faults or no new result is created, and prints the result summary.

```sh
#!/bin/sh
set -eu

LINVX=./build/linvx
BENCH_DIR="$HOME/Documents/Rockstar Games/GTA IV/Benchmarks"
LOG_DIR="${TMPDIR:-/tmp}/linvx-tests"
mkdir -p "$LOG_DIR"

run_benchmark() {
    label=$1
    exe=$2
    pkill -9 -x linvx 2>/dev/null || true

    before=$(ls -t "$BENCH_DIR"/Benchmark*.txt 2>/dev/null | head -n 1 || true)
    log="$LOG_DIR/${label}.log"
    echo "=== $label: $exe"

    if ! DISPLAY="${DISPLAY:-:0.0}" timeout -s KILL 180 \
        "$LINVX" --execute "$exe" -benchmark >"$log" 2>&1; then
        rc=$?
        echo "$label: linvx failed with exit code $rc (log: $log)"
        return 1
    fi

    if grep -q '^linvx: fault' "$log"; then
        echo "$label: fault detected (log: $log)"
        return 1
    fi

    newest=$(ls -t "$BENCH_DIR"/Benchmark*.txt 2>/dev/null | head -n 1 || true)
    if [ -z "$newest" ] || [ "$newest" = "$before" ]; then
        echo "$label: no new benchmark result (log: $log)"
        return 1
    fi

    echo "Result: $newest"
    sed -n '1,6p' "$newest"
}

run_benchmark 1.0.0.0 "${GTAIV_100:-/path/to/GTAIV-1.0.0.0/GTAIV.exe}"
run_benchmark 1.0.4.0 "${GTAIV_104:-/path/to/GTAIV-1.0.4.0/GTAIV.exe}"
run_benchmark 1.0.7.0 "${GTAIV_107:-/path/to/GTAIV-1.0.7.0/GTAIV.exe}"
```

### Result validation checklist

- Process exit status is `0`.
- Log contains no `linvx: fault`, `missing import`, or `unimplemented import called`.
- A **new** `Benchmark*.txt` file was created (do not rely on a stale file being present).
- `Average FPS` and `Duration` are present and plausible; the game-side framelock paces Average FPS near 66.6, and the scripted benchmark duration is roughly 37 seconds.
- `Video Mode` matches the host display mode selected for the run (resolution and refresh rate).
- Hardware fields are populated and reflect the host: OS, kernel, video adapter, audio adapter, CPU; `Video Driver version: 0.00` is currently expected.

## GTA IV command-line reference

These are **title arguments**, not LInVx options. Pass them after the executable path when launching through LInVx:

```sh
DISPLAY=:0.0 ./build/linvx --execute /path/to/GTAIV.exe [options...]
```

### Listing options with the game's `-help`

Each release can print its own command-line help through LInVx:

```sh
pkill -9 -x linvx 2>/dev/null || true
DISPLAY=:0.0 ./build/linvx --execute "/path/to/GTAIV.exe" -help
```

For all three test installations:

```sh
for exe in \
  "/path/to/Grand Theft Auto IV/GTAIV.exe" \
  "/path/to/Grand Theft Auto IV (1.0.4.0)/GTAIV.exe" \
  "/path/to/Grand Theft Auto IV (1.0.7.0)/GTAIV.exe"
do
    pkill -9 -x linvx 2>/dev/null || true
    echo "=== $exe"
    DISPLAY=:0.0 ./build/linvx --execute "$exe" -help
done
```

`-help` exits immediately with status `0`. In 1.0.0.0 the usage text is printed directly; in 1.0.4.0 and 1.0.7.0 the game routes it through `MessageBoxA`, which LInVx logs as `linvx: MessageBoxA: Commandline Arguments: ...`, so capture stdout and stderr together (as shown).

The availability columns below were checked by running `-help` through LInVx on the official 1.0.0.0, 1.0.4.0, and 1.0.7.0 executables. `Yes` means the option is listed by that release; `—` means it is not.

Summary of differences:

- Options listed by all three: 24.
- Added in 1.0.4.0 (also in 1.0.7.0): `-disableimposters`, `-forcehighqualitymirrors`, `-noswapdelay`, `-notimefix`, `-reserve`, `-stereo`, `-usedirectinput`.
- Added in 1.0.7.0: `-adapter`, `-autoconfig`, `-gpucount`, `-managed`, `-noBlockOnLostFocus`, `-no_3GB`, `-nominimize`, `-reservedApp`, `-shadowquality`, `-unmanaged`.
- Present in all three but not in the originally gathered list: `-percentvidmem`.
- Not listed by any of the three tested 1.0.x executables (some appear in newer/Complete Edition help listings): `-FrameQueueLimit`, `-d3dmt`, `-d3dst`, `-enableRemoteDesktop`, `-episodesFolder`, `-extravidmem`, `-lazydelete`, `-nocache`, `-rglLanguage`, `-scNoAutologin`, `-scOfflineOnly`, `-useSteam`.

### [Global] — launcher / platform

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-FrameQueueLimit` | Maximum number of frames that can be queued up | — | — | — |
| `-adapter` | Use the specified screen adapter number (zero-based) | — | — | Yes |
| `-disableimposters` | Turn off imposter rendering for vehicles | — | Yes | Yes |
| `-episodesFolder` | Sets the root folder for Episodic content | — | — | — |
| `-noBlockOnLostFocus` | Don't block the window update when it loses focus | — | — | Yes |
| `-rglLanguage` | Language set by the Rockstar Games Launcher | — | — | — |
| `-scNoAutologin` | Disable Social Club autologin | — | — | — |
| `-scOfflineOnly` | Forces the Social Club UI to load the offline website only | — | — | — |
| `-useSteam` | Activates the Steam APIs | — | — | — |

### [AUDIO]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-fullspecaudio` | Force high-end CPU audio footprint | Yes | Yes | Yes |
| `-minspecaudio` | Force low-end CPU audio footprint | Yes | Yes | Yes |

### [GLOBAL] — startup / benchmark

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-benchmark` | Determines if we run the benchmark immediately | Yes | Yes | Yes |
| `-safemode` | Sets graphics setting to lowest setting | Yes | Yes | Yes |

### [GRAPHICS]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-enableRemoteDesktop` | Enable remote desktop | — | — | — |
| `-forcehighqualitymirrors` | Enable 64-bit mirrors | — | Yes | Yes |
| `-forcer2vb` | Force r2vb | Yes | Yes | Yes |
| `-frameLimit` | Number of frames to limit game to | Yes | Yes | Yes |
| `-framelockinwindow` | Force framelock to work even in a window (works best with 60Hz monitor refresh) | Yes | Yes | Yes |
| `-fullscreen` | Force fullscreen mode | Yes | Yes | Yes |
| `-gpucount` | Lets you manually set the GPU count if query fails | — | — | Yes |
| `-height` | Set height of main render window (default is 480) | Yes | Yes | Yes |
| `-managed` | Use D3D runtime managed resources | — | — | Yes |
| `-nominimize` | Disables the ability to restore the game from minimize and changing resolutions — reduces system memory footprint | — | — | Yes |
| `-norestrictions` | Do not limit graphics settings | Yes | Yes | Yes |
| `-noswapdelay` | Disable sleep delay before Present (disable fix for hard Present stalls) | — | Yes | Yes |
| `-novblank` | Disable wait for vblank | Yes | Yes | Yes |
| `-refreshrate` | Set refresh rate of main render window | Yes | Yes | Yes |
| `-stereo` | Set game to support stereo rendering mode | — | Yes | Yes |
| `-unmanaged` | Use application managed resources | — | — | Yes |
| `-width` | Set width of main render window (default is 640) | Yes | Yes | Yes |
| `-windowed` | Force windowed mode | Yes | Yes | Yes |

### [INPUT]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-usedirectinput` | Allow DirectInput alongside XInput support | — | Yes | Yes |

### [MEMORY]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-availablevidmem` | Percentage of available video memory | Yes | Yes | Yes |
| `-extravidmem` | Set amount of extra video memory to report in MB | — | — | — |
| `-lazydelete` | Take your time deleting stuff | — | — | — |
| `-memrestrict` | Set the restriction on the amount of available memory for managed resources | Yes | Yes | Yes |
| `-no_3GB` | Disable 32-bit OS with /3GB | — | — | Yes |
| `-nocache` | Do not cache resources | — | — | — |
| `-nomemrestrict` | Do not restrict the amount of available memory for managed resources | Yes | Yes | Yes |
| `-noprecache` | Do not precache resources | Yes | Yes | Yes |
| `-percentvidmem` | Percentage of video memory to make available to GTA | Yes | Yes | Yes |
| `-reserve` | Amount of memory to set aside for other applications | — | Yes | Yes |
| `-reservedApp` | Amount of memory to leave available within application space | — | — | Yes |

### [QUALITY SETTINGS]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-autoconfig` | Automatically adjust quality setting to maintain desired frame rate (15–120) | — | — | Yes |
| `-detailquality` | Set detail distance (0–99) | Yes | Yes | Yes |
| `-renderquality` | Set anisotropic filtering (0–4) | Yes | Yes | Yes |
| `-shadowdensity` | Set the number of lights that cast shadows | Yes | Yes | Yes |
| `-shadowquality` | Set the shadow quality (0–4) | — | — | Yes |
| `-texturequality` | Set texture quality (0–2) | Yes | Yes | Yes |
| `-viewdistance` | Set LOD view distance (0–99) | Yes | Yes | Yes |

### [TIME]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-notimefix` | Disable Time Fix | — | Yes | Yes |

### [grcore]

| Option | Description | 1.0.0.0 | 1.0.4.0 | 1.0.7.0 |
|---|---|:---:|:---:|:---:|
| `-d3dmt` | Allow D3D device to be initialized in multithreaded mode (PC only) | — | — | — |
| `-d3dst` | Allow D3D device to be initialized in single-threaded mode (PC only) | — | — | — |

## EFLC command-line reference

These are **title arguments**, not LInVx options. Pass them after the executable path when launching through LInVx:

```sh
DISPLAY=:0.0 ./build/linvx --execute /path/to/EFLC.exe [options...]
```

### Listing options with `-help`

`EFLC.exe -help` exits immediately with status `0`. EFLC routes its usage text through `MessageBoxA`, which LInVx logs as `linvx: MessageBoxA: Commandline Arguments: ...`, so capture stdout and stderr together:

```sh
DISPLAY=:0.0 ./build/linvx --execute /path/to/EFLC.exe -help >eflc-help.log 2>&1
```

The categories and descriptions below match EFLC 1.1.2.0's `-help` output. `-benchmark` accepts an episode number: `-benchmark 1` runs The Lost and Damned and `-benchmark 2` runs The Ballad of Gay Tony.

### [ Global ]

| Option | Description |
|---|---|
| `-adapter` | Use the specified screen adapter number (zero-based) |
| `-disableimposters` | Turn off imposter rendering for vehicles |
| `-noBlockOnLostFocus` | Don't block the window update when it loses focus |

### [AUDIO]

| Option | Description |
|---|---|
| `-fullspecaudio` | Force high-end CPU audio footprint |
| `-minspecaudio` | Force low-end CPU audio footprint |

### [GLOBAL]

| Option | Description |
|---|---|
| `-benchmark` | Determines if we run the benchmark immediately |
| `-safemode` | Sets graphics setting to lowest setting |

### [GRAPHICS]

| Option | Description |
|---|---|
| `-forcehighqualitymirrors` | Enable 64-bit mirrors |
| `-forcer2vb` | Force r2vb |
| `-frameLimit` | Number of frames to limit game to |
| `-framelockinwindow` | Force framelock to work even in a window (works best with 60Hz monitor refresh) |
| `-fullscreen` | Force fullscreen mode |
| `-gpucount` | Lets you manually set the GPU count if query fails |
| `-height` | Set height of main render window (default is 480) |
| `-managed` | Use D3D runtime managed resources |
| `-nominimize` | Disables the ability to restore the game from minimize and changing resolutions — reduces system memory footprint |
| `-norestrictions` | Do not limit graphics settings |
| `-noswapdelay` | Disable sleep delay before Present (disable fix for hard Present stalls) |
| `-novblank` | Disable wait for vblank |
| `-refreshrate` | Set refresh rate of main render window |
| `-stereo` | Set game to support stereo rendering mode |
| `-unmanaged` | Use application managed resources |
| `-width` | Set width of main render window (default is 640) |
| `-windowed` | Force windowed mode |

### [INPUT]

| Option | Description |
|---|---|
| `-usedirectinput` | Allow DirectInput alongside XInput support |

### [MEMORY]

| Option | Description |
|---|---|
| `-availablevidmem` | Percentage of available video memory |
| `-memrestrict` | Set the restriction on the amount of available memory for managed resources |
| `-no_3GB` | Disable 32-bit OS with /3GB |
| `-nomemrestrict` | Do not restrict the amount of available memory for managed resources |
| `-noprecache` | Do not precache resources |
| `-percentvidmem` | Percentage of video memory to make available to GTA |
| `-reserve` | Amount of memory to set aside for other applications |
| `-reservedApp` | Amount of memory to leave available within application space |

### [QUALITY SETTINGS]

| Option | Description |
|---|---|
| `-autoconfig` | Automatically adjust quality setting to maintain desired frame rate (15–120) |
| `-detailquality` | Set detail distance (0–99) |
| `-renderquality` | Set anisotropic filtering (0–4) |
| `-shadowdensity` | Set the number of lights that cast shadows |
| `-shadowquality` | Set the shadow quality (0–4) |
| `-texturequality` | Set texture quality (0–2) |
| `-viewdistance` | Set LOD view distance (0–99) |

### [TIME]

| Option | Description |
|---|---|
| `-notimefix` | Disable Time Fix |

## Failure diagnostics

- **Crash / exit 139:** save the full stderr. A native fault prints `linvx: fault addr=... eip=... esp=... ebp=...` plus stack words and frame returns. Also check for `missing import` or `unimplemented import called` earlier in the log.
- **API tracing:** `LINVX_TRACE=1` logs Win32 API calls to stderr; it is verbose, so redirect it to a file. DirectSound has its own `LINVX_TRACE_DSOUND`, `LINVX_TRACE_AUDIO_ALL`, and `LINVX_AUDIO_DUMP` variables; see [README.md](README.md).
- **Hang/freeze:** use the `build-freeze` build with `LINVX_FREEZE_DIAGNOSTICS=ON`; it adds `SIGUSR1` thread dumps, guest frame snapshots, and critical-section tracking/event rings.
- **Run the full test gate for loader/Win32 changes:** normal build, `ctest`, then at least one complete automatic benchmark on each affected release (ideally all three: 1.0.0.0, 1.0.4.0, 1.0.7.0).
