# Qt Demo Launcher(QT-Launcher Backend)

A configurable Qt-based application launcher designed for touch interfaces and embedded systems. Features both touch-based GUI interaction and network API control for automated testing and remote management, as shown below, based on json config file, different buttons of different colors can be placed as app-launcher buttons - following launcher-home-screen is rendered by [this config file.](src/qt-demo-launcher.json).
![Qt-Launcher-Home-Screen.](images/launcher-home.png "QT-Launcher-Home-Screen.")

## Features

- **JSON-configurable interface** - Flexible layout and button configuration
- **Touch-optimized UI** - Full-screen interface designed for touch displays
- **Network API** - TCP-based remote control for automation
- **Process management** - Proper application lifecycle handling
- **Cross-compilation ready** - Built for embedded Linux systems

## Table of Contents

- [Installation](#installation)
- [Configuration](#configuration)
- [Usage](#usage)
- [Network API](#network-api)
- [JSON Configuration Reference](#json-configuration-reference)
- [Building](#building)
- [Examples](#examples)
- [Troubleshooting](#troubleshooting)

## Installation

### Build and deploy from Source
```bash
# Clone, build and run
git clone -b pi4-983-interrupt-touch https://github.com/hackboxguy/br-wrapper.git
cd br-wrapper/package/qt-demo-launcher/src/
sed -i 's|^\([[:space:]]*\)#include "NetworkInterface\.moc"|\1//#include "NetworkInterface.moc"|' NetworkInterface.cpp
qmake qt-demo-launcher.pro
make
./qt-demo-launcher --config qt-demo-launcher.json --port=8081
```

## Configuration

The launcher uses JSON configuration files to define the interface layout and available applications.

### Configuration File Priority
1. Command line argument (`--config /path/to/config.json`)
2. `/etc/launcher.json` (system default)
3. `./launcher.json` (current directory)
4. Built-in defaults (if no config found)

### Minimal Configuration Example
```json
{
  "launcher": {
    "title": {
      "text": "My Applications"
    },
    "buttons": [
      {
        "id": "gallery",
        "enabled": true,
        "text": "Photo Gallery",
        "program": "/usr/bin/touch-gallery",
        "arguments": ["/Pictures"]
      }
    ]
  }
}
```

## Usage

### Command Line Options
```bash
qt-demo-launcher [OPTIONS] [CONFIG_FILE]

Options:
  -c, --config FILE    Use specified JSON configuration file
  -p, --port PORT      Network interface port (default: 8081)
  -h, --help           Show help message

Examples:
  qt-demo-launcher                              # Use defaults
  qt-demo-launcher --port 8090                 # Custom port
  qt-demo-launcher --config /tmp/my-config.json # Custom config
  qt-demo-launcher /path/to/config.json --port 9000 # Both options
```

### Touch Interface

- **Tap buttons** to launch applications
- **Full-screen mode** - Applications take over entire display
- **Auto-return** - Launcher reappears when applications exit
- **Touch-optimized** - Large buttons with hover effects

### Application Lifecycle

1. **Launch** - Application starts and launcher hides
2. **Running** - Application has full screen control
3. **Exit** - Application closes and launcher reappears automatically

## Network API

The launcher provides a TCP-based API for remote control and automation.

### Connection
```bash
# Default connection
nc 192.168.1.100 8081

# Send single command
echo "command" | nc -q 0 192.168.1.100 8081
```

One command per connection, one reply line. Clients are served one at a
time, in order: a connection that arrives while another is served waits its
turn (a `stop-app` keeps the launcher busy for up to 5 s). A client that hangs
up while it waits has given up, and its command is dropped rather than run
late. So `nc -q 0` (hangs up at once) works while the launcher is idle, but
for scripts use `launcher-client`, which waits for the reply (6 s by default,
`--timeoutsec=N`). A connection that sends no command within 5 s is closed.
Host test: `sh tests/test-network-interface.sh`.

### Available Commands

#### `list-apps`
Lists all enabled applications from configuration.

```bash
echo "list-apps" | nc -q 0 192.168.1.100 8081
# Returns: gallery,slideshow,drawing,system,exit
```

#### `start-app <app-id>`
Launches the specified application by ID.

```bash
echo "start-app gallery" | nc -q 0 192.168.1.100 8081
# Returns: OK (on success)
# Returns: ERROR: invalid-app-name (if app doesn't exist)
# Returns: ERROR: app-already-running (if another app is running)
# Returns: ERROR: program-not-found (if executable missing)
```

#### `stop-app`
Stops the currently running application.

```bash
echo "stop-app" | nc -q 0 192.168.1.100 8081
# Returns: OK (if app was stopped)
# Returns: ERROR: no-app-running (if no app was running)
```

#### `get-running-app`
Returns the ID of the currently running application.

```bash
echo "get-running-app" | nc -q 0 192.168.1.100 8081
# Returns: gallery (if gallery is running)
# Returns: none (if no app is running)
```

#### `warp on|off|toggle|status`, `warp mirror [x|y on|off|toggle]`, `warp mirror off`
Passed to the 3x QVue realtime warp daemon (`qvue-warpd`, br-wrapper package `qvue-warp`)
over its socket `/run/qvue-warp/ctl.sock`; the daemon's reply line is returned. Without the
daemon (every display type but 3x QVue): `ERROR warp daemon not running`. `mirror` mirrors the
warped picture left-right (`x`) or top-bottom (`y`); the daemon saves it like the on/off setting.

```bash
launcher-client --command=warp --command-arg=toggle
# Returns: OK state=off enabled=0
launcher-client --command=warp --command-arg="mirror x toggle"
# Returns: OK mirror_x=1 mirror_y=0
```

#### `get-screen`, `screen <n>`, `next-screen`, `prev-screen`
A grid page with more buttons than `rows` × `columns` is split into screens (see
[Screens](#screens-more-buttons-than-the-grid-holds)). These show or change the current page's screen;
numbers are 1-based.

```bash
echo "get-screen" | nc -q 0 192.168.1.100 8081    # Returns: 1/2
echo "screen 2" | nc -q 0 192.168.1.100 8081      # Returns: OK
echo "next-screen" | nc -q 0 192.168.1.100 8081   # Returns: OK, or ERROR: screen-out-of-range at the end
```

### Error Responses

| Error | Description |
|-------|-------------|
| `ERROR: invalid-app-name` | App ID not found in configuration |
| `ERROR: app-already-running` | Cannot start - another app is running |
| `ERROR: program-not-found` | Executable file doesn't exist |
| `ERROR: no-app-running` | Cannot stop - no app is currently running |
| `ERROR: Unknown command` | Command not recognized |

### Process Management

- **Graceful termination** - Apps receive SIGTERM first (3-second timeout)
- **Force kill** - SIGKILL used if graceful termination fails
- **State tracking** - Proper cleanup when applications exit
- **Single app limit** - Only one application can run at a time

## JSON Configuration Reference

### Root Structure
```json
{
  "launcher": {
    "title": { ... },
    "window": { ... },
    "layout": { ... },
    "buttons": [ ... ]
  }
}
```

### Title Configuration
```json
"title": {
  "text": "Display Demonstrator",           // Title text
  "subtitle": "Test suite",            // Second line (tiles theme only)
  "logo": "/path/to/logo.png",         // Optional logo image
  "logo_size": {
    "width": 200,
    "height": 80
  },
  "layout": "text_only",               // text_only, logo_left, logo_right, logo_top, logo_only
  "font_size": 32,                     // Title font size
  "color": "#ffffff"                   // Title text color
}
```

### Window Configuration
```json
"window": {
  "width": 2560,                       // Window width
  "height": 1440                       // Window height
}
```

### Layout Configuration
```json
"layout": {
  "type": "grid",                      // grid, vertical, horizontal
  "columns": 2,                        // Grid columns (if type=grid)
  "rows": 3,                           // Grid rows (if type=grid)
  "spacing": 30,                       // Space between buttons
  "margins": {
    "top": 100,
    "bottom": 100,
    "left": 150,
    "right": 150
  }
}
```

### Screens: more buttons than the grid holds
A grid page shows `rows` × `columns` buttons at a time. When a page has more, it is split into
screens: the grid shrinks slightly to make room for a pager under it (a dot per screen with
previous/next arrows), and the user changes screen by swiping left/right anywhere on the page,
tapping an arrow or a dot, the Left/Right or PageUp/PageDown keys, or the network commands above.
Pages that fit on one screen look and behave exactly as before.

Where a button goes:
- `"position": {"screen": 1, "row": 0, "column": 0}` puts it on a given screen (0-based).
- Without `screen`, a `row` past the last grid row continues on the next screen: with `"rows": 3`,
  row 3 is the first row of the second screen.
- A button with no `position`, or whose cell is taken or outside the grid, fills the first free cell
  in reading order (a warning is logged for a taken cell).

This applies to every page, including sub-pages opened by a `navigate` button; navigating always
starts on the first screen. On a page with several screens a button launches 150 ms after it is
pressed, and a horizontal swipe that starts on it cancels the launch.

### Button Configuration
```json
{
  "id": "gallery",                     // Unique identifier (required)
  "enabled": true,                     // Show button (required)
  "text": "Photo Gallery",             // Button text
  "icon": "/path/to/icon.png",         // Optional icon
  "program": "/usr/bin/touch-gallery", // Executable path
  "arguments": ["/Pictures"],          // Command line arguments
  "working_directory": "/Pictures",    // Working directory
  "action": "quit",                    // Special action (quit for exit button)
  
  "position": {                        // Grid position (if layout=grid)
    "row": 0,
    "column": 0,
    "row_span": 1,
    "column_span": 1
  },
  
  "size": {                           // Button dimensions
    "width": 640,
    "height": 200
  },
  
  "icon_size": {                      // Icon dimensions
    "width": 100,
    "height": 100
  },
  
  "icon_layout": "icon_top",          // icon_left, icon_right, icon_top, icon_only, text_only
  "font_size": 30,                    // Button font size
  "background_color": "#34495E",      // Button background
  "hover_color": "#2C3E50",           // Hover state color
  "border_radius": 20                 // Corner radius
}
```

### Theme Configuration (optional)

Without a `theme` block the launcher keeps the classic flat stylesheet buttons.
`"style": "tiles"` switches to painted cards: an icon badge and accent stripe per
button, a header with logo, breadcrumb, status chips (resolution, IP, API port)
and a seconds clock, plus a SMPTE colour-bar strip. [qt-demo-launcher-pios.json](src/qt-demo-launcher-pios.json)
uses it.

```json
"theme": {
  "style": "tiles",                   // classic (default), tiles
  "font_family": "Roboto",            // Optional; falls back to the default font
  "animations": true,                 // Tile entrance wave, touch ripple, scanline, live pulse
  "color_bars": true,                 // SMPTE 75% bar strip under the header
  "corner_marks": true,               // Registration marks on the outermost pixels (crop check)
  "grid_spacing": 48,                 // Background grid pitch, 0 disables
  "show_clock": true,                 // HH:mm:ss clock with live pulse (frozen-frame check)
  "show_ip": true,                    // IP and API port chips
  "show_image_version": true,         // "SW-VER 2.06" chip: IMAGE_VERSION of the running SD-card image
  "image_manifest": "",               // Optional: manifest path; default <prefix>/share/micropanel/image-manifest.env,
                                      //   then /usr/lib/pi-ab-update/image-manifest.env; no manifest, no chip
  "show_resolution": true,            // Screen resolution chip
  "background_color": "#080C18",      // Colours below are the defaults; they are
  "grid_color": "#101828",            // multiples of the RGB565 steps so 16bpp
  "card_color": "#182030",            // framebuffers show them without dithering
  "card_hover_color": "#202C40",
  "card_border_color": "#283450",
  "text_color": "#F0F4F8",
  "subtext_color": "#8894A8",
  "notice_file": "/tmp/micropanel-notice" // Optional: its first line is shown as an amber header chip
}
```

With the tiles style, `title.subtitle` adds a second header line (sub-pages show
a breadcrumb instead), and each button accepts:

```json
"subtitle": "Solid, ramp & geometry patterns",  // Second line on the tile
"accent_color": "#38BDF8",                      // Badge, stripe and icon tint (default: background_color)
"badge_command": "/usr/bin/system-update-check.sh"  // Optional: first output line shown as a tile badge
```

`badge_command` runs through `/bin/sh -c` about 20 s after the launcher starts and again whenever
a launched app exits — never while an app is running. An empty output clears the badge. The
System Manager button uses it for "Update available" (see `package/system-manager-app`).

```json
"available_command": "/usr/share/qt-apps/dual-video.sh --check"  // Optional: dim the tile while it fails
```

`available_command` also runs through `/bin/sh -c`: at start, whenever the launcher is shown again
after an app, and 2.5 s after a disk appears or goes (`/dev/disk/by-id`, i.e. a USB stick is
plugged or pulled) — never while an app is running. Exit 0 = available. Any other exit dims the
tile like a missing program, ignores taps, and shows the command's first output line as the
subtitle ("Not available" if it printed nothing). The Dual Video button uses it to stay dimmed
until a USB stick carries `dual-player-video-1.mp4` and `-2.mp4`.
`notice_file` is read once a second; the System Manager writes `Power cycle required` there after
a firmware update, and `/tmp` clears it on the next boot.

```json
"display": "drm"  // Optional: the app takes the display itself (DRM master)
```

`display: "drm"` marks an app that becomes DRM master (Kodi, `dual-video-player`, the eglfs
cluster, `disp-tester`, which moves itself from linuxfb to eglfs). On the 3x QVue the realtime warp
daemon `qvue-warpd` covers fb0 with its own planes; before starting such an app the launcher
sends it `suspend` over `/run/qvue-warp/ctl.sock` (and waits up to 3 s for the reply), and after
**any** app exits it sends `resume` (asynchronously; a no-op when nothing is suspended, and it
also covers `usb-media.sh`, which suspends the warp around its own player child). A starting
launcher sends `resume` too, in case its predecessor died while the warp was suspended. Without
the daemon the socket is absent: nothing is sent, nothing waits, and one line is logged per
launcher start. Apps that draw into fb0 (linuxfb: gallery, settings, network, usb-media's
editor, ...) need no flag and stay warped.

Icons may be PNG or SVG. In the tiles style they are recoloured with the accent colour,
so white line-art icons work best. The bundled set lives in [icons/](icons/) and is
installed to `<prefix>/share/qt-apps/icons/`. A button whose `program` does not exist is
drawn dimmed and labelled "Not installed". In the tiles style, a button fires 160 ms after
it is pressed (0 ms with animations off), so the ripple is visible before the launcher hides.

### Special Button Types

#### Exit Button
```json
{
  "id": "exit",
  "text": "Exit",
  "action": "quit",                   // Special action to quit launcher
  "background_color": "#8E4000"
}
```

#### Program Button
```json
{
  "id": "drawing",
  "text": "Drawing App",
  "program": "/usr/bin/drawing-app",
  "arguments": ["--fullscreen"],
  "working_directory": "/tmp"
}
```

### Cluster Demo V2 (`cluster-v2.sh`)

On the micropanel image, screen 1 carries **Cluster Demo** (id `cluster-v2`,
`"action": "navigate"`, page `cluster-v2`; until 2.09 "Cluster Demo V2" on screen 2). Its page has one tile per theme of the modern cluster
from the separate `qt-cluster-demo` repository — analog (needle dials), ev (EV bar gauges),
harman (eco coach), tiles (one card per capability), fable1 (the Horizon), atelier (a
watchmaker's chronograph), neo (a cinematic EV scene), harman2026 (the Harman-2026 Figma
design) — and **Auto** (the theme from the
vehicle's drivetrain). Each tile runs `share/qt-apps/cluster-v2.sh --theme=<name>`. The old
**Cluster Demo** tile (id `cluster-demo`, this repository's `package/qt-cluster-demo` through
`cluster-launcher.sh`) is disabled: it is not shown and `start-app cluster-demo` answers
`ERROR: invalid-app-name`. Its binary is still in the package.

`cluster-v2.sh` does what the repository's `qt-cluster-demo.service` does around the app:
it reads `systemd/qt-cluster-demo.env` of the install (`CLUSTER_ARGS`, `EXTRA_ARGS`,
`DMS_ENABLED`, `SOMEIP_IFACE`), sets the eglfs environment and vsomeip's library path, adds
the SOME/IP multicast route (`sudo -n ip route replace 224.0.0.0/4 dev $SOMEIP_IFACE`), runs
the SOME/IP preflight, passes `--dms-advertise-ip=` with the SOME/IP port's own address and
the tile's `--theme=` (over the file's), and execs the app from the install directory. A
missing address, route or preflight is logged, never fatal: the cluster starts and its DMS
panel waits. Log: `/tmp/cluster-v2.log`.

- Install: `$CLUSTER_V2_HOME`, else `/home/pi/qt-cluster-demo`, else a `qt-cluster-demo`
  beside the script's prefix; the binary is the unit's (`build-pi-agx/src/qt-cluster-demo`).
- `cluster-v2.sh --check` (the tiles' `available_command`): exit 0 when the binary is there
  and `can-proxyd.service` is active, else "Cluster V2 not installed" or "CAN proxy not
  running".
- Exit: tap the screen; the cluster's buttons appear top right for 3 s; **X** quits back to
  the launcher. The launcher's `stop-app` (SIGTERM) ends it as well.
- The same row's **DMS** button cycles the driver-monitoring panel: on (camera box, vitals,
  bars; filled green) → camera off (green outline) → off (grey: no panel, the theme uses the
  middle). The NCAP icons stay in every state. Where `/data/cluster` is writable (the A/B
  image), the choice is kept in `/data/cluster/dms-video-view.state` (`on`/`off`/`none`) and the
  next start begins that way; a factory reset forgets it.
- The **MAP** button switches the map behind every theme (lit while it shows); kept the same
  way in `/data/cluster/map-backdrop.state` (`on`/`off`), with or without the DMS. So are
  **T** (`telltale-min-dark-level.state`) and **B** (the info bar, `info-bar.state`). The
  original Cluster Demo's T and B are kept by `cluster-launcher.sh` in
  `classic-telltale-min-dark-level.state` and `classic-info-bar.state`. **LD/PC** is kept by
  the apps themselves in `fpga-ldpc-state.json` (shared by every app with LD/PC buttons) and
  written into the FPGA at each start. A factory reset forgets all of them.
- Two displays (both HDMI outputs connected): the second shows the same cluster, as a second
  window of the app on that output (`--mirror-screen=HDMI2`; `KMS_MIRROR=auto`, the default).
  Qt's own output cloning froze the second output on every start on the Pi (a GBM buffer
  leaked whenever the clone's page flip ended after the next frame); it is kept only as
  `KMS_MIRROR=clone`, watched: when "Could not lock GBM surface front buffer" repeats, the
  script restarts the cluster on one display and logs one line. `KMS_MIRROR=off` (or `0`): one
  display. Set in `/data/cluster/qt-cluster-demo.env`. Touch and the control row are the
  first display's. An older cluster without `--mirror-screen` gets one display.
- Host test: `sh tests/test-cluster-v2-state.sh` (the remembered states - DMS, MAP, T, B -
  and the mirror, against a fake install).

### HDR Display Profile (`hdr-profile-start-child.sh`, `hdr-profile-worker.sh`)

Calibration Tools → **HDR Display Profile** measures a display profile for the HDR processor (the
sdr-hdr-shootout-demo generator's `display-profile/1`) with one button, the colorimeter on the screen
centre. The page has two buttons:

- **Measure Display Profile** — disp-tester with the gate `hdr-profile-start-child.sh`. Under the i1
  Display Pro's outline drawn at true size (see *Placement* below) it shows what will be measured: the display model and serial, the type and local-dimming state
  (detected, not chosen), the brightness (Full-Brightness = 100 %, or the Current-Brightness option as
  Analyze Color Gamut has it) and the expected time. **Start** first runs the sensor locator
  (display-test-framework `tests/02-validation/test-sensor-locate.sh`, 2-4 min): when the meter is more
  than 25 px off the centre the screen says which way and how far ("move the sensor 7 mm up") and waits
  for Start again; after three rounds it refuses. On target it starts `hdr-profile-worker.sh` and the
  button turns into **Measuring... (cancel)**: a tap cancels (the runner restores the display state).
- **View Profiles** — touch-gallery over `/home/pi/display-profiles` with USB copy, as View Reports:
  the card's PNG and its `-data` folder (the profile JSON) go to the stick, for the HDR processor's
  profile upload.

**Detection** (`hdr-profile-common.sh`, shared by gate and worker): the display-test-framework model
(`display-analysis-common.sh`, shared with the gamut and APL flows). An HDMI monitor is identified by
its EDID first: a framework config whose `edid` block has the connected monitor's manufacturer and
product code (and model name) is the model (`lib/edid_identify.py`). Otherwise the resolution and
pi-config-txt.sh's display type decide (the FPGA panels have no EDID that names them; 2560x1440 +
`oled-ib-17` is the 17" OLED-IB). The config then decides the type:
`display_type: hdmi-ddc` → `edgelit` (below); a `17-oled-*` model → `oled` (subpixel layout from the config's `panel.subpixel`); an FPGA →
`localdimming`, profiled in the local-dimming state read back through `disptool --device=fpganew`
(dimming off is a localdimming profile with state off, rendered as edge-lit by the generator).

**HDMI monitors (type `edgelit`, e.g. `rtk-14-fhd-touch` on .237).** What is read, over DDC/CI
(`lib/ddc_state.py`, ddcutil):
- the VCPs: brightness 0x10, contrast 0x12, colour preset 0x14 (its name is the profile's
  `picture_mode`), R/G/B gains 0x16/0x18/0x1A, sharpness 0x87 and input 0x60;
- the EDID synopsis, including what it claims (e.g. PQ, ~417 nits).

These go into the session's `--display-settings` and the profile's `state.display_settings`. The
prompt names the model, the serial, the EDID serial and these settings.

The serial is the EDID's unless the config gives `hdr_profile.serial_label`. Use that when the EDID
serial is a stub repeated on every unit (`demoset-1` on the RTK); the profile then says it is a type
label, and `DISPLAY_SERIAL` in `hdr-profile.conf` overrides it.

What must be set by hand: anything the monitor does not expose as a VCP. This includes picture modes
beyond the colour preset, dynamic contrast, eco or ambient modes, and HDR mode in its OSD. The
profile is of the monitor at the settings it has; the prompt says so. Set them before you measure,
and keep them for playback.

Brightness is VCP 0x10: Full-Brightness writes 100, and Current-Brightness reads 0x10. The runner
records every VCP before, at the start and at the end (a change is a warning) and writes them back
on exit.

**als-dimmer:**
- An HDMI rig (pi-config-txt.sh type `edid`) runs als-dimmer only with an OPT4001 ambient sensor on
  the head unit (0x44 on i2c-1). It then uses the ddcutil config; without a sensor it runs no daemon
  (`als-dimmer-select-config.sh`).
- The default config would drive a phantom I2C dimmer at 0x1d ("Brightness 0 %").
- Only one process may own the DDC bus, so the runner stops a running als-dimmer for the session and
  restarts it after.

Tests: gamut, the full-field grey ramp (its code 0 is the full-screen black), the same 33 codes on
each channel alone (`gamma-r`, `gamma-g`, `gamma-b`: `code,0,0` ..., ~8 min each) and the window
sweep (flat on a monitor without dynamic contrast; it is kept as the peak table). The channel sweeps
give the profile its measured per-channel ramps (`tone_response.per_channel.source: measured`,
anchored to the grey ramp) and its primaries at the drive levels content uses: on the RTK monitor
blue's chromaticity at code 255 differs from mid codes, and the saturated blues read +5 % without them.
The runner adds them itself for edgelit. Warm-up is 20 min by time, settled on the i1's white (no
bltemp), about 70 min in all.

**The worker** runs `run-display-profile.sh` as root (`systemd-run --unit=display-profile`) with the
options of the two real profiles: OLED `--display-type=oled --backlight=100 --warmup-min=20`; dimming
on `--backlight=100 --local-dimming=on --warmup-min=20 --warmup-pattern=grey:124` (tests gamut,
gamma-window, gamma-window-small, abl, gamma, apl and the in-scene black, a 3x3 checkerboard read
last at the session's temperature); dimming off `--local-dimming=off`; an HDMI monitor
`--display-type=edgelit --backlight=100 --warmup-min=20 --display-settings=<its VCPs>`. Progress (warm-up minute,
test i of n) goes to the overlay. Then `make-display-profile.py` (found in
`$MICROPANEL_HOME/share/display-profile/`, `/data/display-profile-tools/` or `HDR_PROFILE_CREATOR`)
with the image's **player code offset**, and the card through `disp-report-card --display-profile`.

**Constants of the image**: the signal path (`pi4-dvp-8bit-bt709-limited`: dual-video-player, 8-bit
BT.709 limited) and its code offset are data in each model's framework config:
`hdr_profile.signal_path` and `hdr_profile.player_code_offset`. A new model needs no code change. The
offsets are measured with sdr-hdr-shootout-demo `tools/player-offset.py` (22 grey windows played in
dual-video-player against disp-tester's ramp; measure them, do not assume):
- `14.6-fhd-spartan7` −0.5
- `17-oled-ib` −0.68
- `rtk-14-fhd-touch`: see its config.

`PLAYER_CODE_OFFSET` and `HDR_PROFILE_SIGNAL_PATH` in `hdr-profile.conf` override them. A model
without a value is refused. A new dual-video-player build or decode path needs new values.

**Files** (serial first, as the reports): `/home/pi/display-profiles/<serial>_profile-<date>-<time>.png`
and `…-data/` with `<model>-<serial>-b<backlight>[-ld<on|off>]-<date>.json`, `session/` (the runner's
folder, with the sensor location in `session.json`), `make-display-profile.txt`, `validate.txt` and
`hdr-profile.log`. When the runner exits 1, the card names each test that exited non-zero and why
(a failed check with its value, failed i1 reads in the abl table), from the session's own files. `/home/pi/display-profiles` is bound from `/data/display-profiles` (misc-tools
micropanel image). Gate log `/tmp/hdr-profile-start-child.log`, state and lock in `/tmp/hdr-profile/`.
Site overrides go in `/home/pi/system-settings/hdr-profile.conf` (sourced by both scripts), e.g.
`export SENSOR_LOCATE_TOLERANCE_PX=40` where the meter's holder cannot sit closer to the centre.

Times measured on the rigs (2026-10-28): see sdr-hdr-shootout-demo plan section "Measuring a profile
from the launcher".

### Placement: the sensor outline, landed and verified (all three measurement gates)

HDR Display Profile, Analyze Color Gamut and Analyze Local-Dimming APL start disp-tester with
`--initial-pattern black` and "Starting..." at the bottom centre, so the first frame is never
disp-tester's default grey ramp. The gate then shows disp-tester's `sensor-outline`: the i1 Display
Pro (body 37 x 65 mm, lens 20 mm, cable up) at true size, the active area from the model's framework
config (`physical.active_*_mm`). When the config has no size, the gate shows a white box of 10 % of the
screen area (`box 10`). It is not `whitebox percent 10`: that box is 10 % of the shorter side (108 px
on 1080p), smaller than the i1's footprint, and read 202 instead of 295 nits. The prompt text sits below
it (`set-metadata-position bottom-center`). The operator lays the sensor on the drawing. On the OLED-IB
that put it 0.7 mm from the centre, inside the locator's tolerance with no guidance round. After a
locator round the gate returns to the outline. While a measurement runs, the status text goes back to
the bottom right.

`land_pattern` (`display-analysis-common.sh`) does not trust one command:
1. `get-pid` must be the gate's parent disp-tester (`$PPID`).
2. `pattern …`, then `get-pattern` until it names the pattern (10 tries, 0.3 s apart).
3. Every attempt goes to the gate log with disp-tester's answers ("landing sensor-outline: attempt 1:
   pattern -> OK; get-pattern -> sensor-outline").

A pattern that does not land, or a `disp_cmd` that fails after its retries, is logged and shown in red
on the screen (`da_alert`), never silent.

**Why the flows stayed on the grey ramp (2.31, prompt v9):**
1. The gates built the prompt with `echo "…\\n…"`. dash's echo turns `\n` into newlines, so one
   `set-metadata-text` went to disp-tester as seven commands, each answered.
2. launcher-client reads one answer and closes, so a later answer hit a reset socket. The SIGPIPE
   killed disp-tester (exit status 141), timing-dependent.
3. The gate and its launcher-client had inherited disp-tester's listening socket (no close-on-exec), so
   port 8082 stayed open with nobody serving it: launcher-client rc=4, "Timeout waiting for response".
4. Entering again before that orphaned gate ended (up to 25 s), the new disp-tester could not bind the
   port ("Address already in use"). It sat on its first pattern, and the gate's commands went to the
   orphan's socket.

Fixed:
- disp-tester and the launcher use close-on-exec sockets, `send(MSG_NOSIGNAL)` and ignore SIGPIPE.
- `disp_cmd` sends one line per command (real newlines become `\n`).
- disp-tester shows an unbindable port in red.

Measured on .167: 3 × 20 entries landed, every verification at attempt 1. Warm and re-entry took
0.8–1.2 s; cold took 3.0–3.4 s, of which disp-tester's own start from the SD card is ~2.5 s
(sdr-hdr-shootout-demo plan section 14).

The launcher's control port (8081) serves one client at a time and resets the others, and
streamdeck-ctrl polls `get-running-app` every ~1.1 s. A scripted `start-app` / `stop-app` can be
turned away ("Connection reset by peer"), so retry it. The touch path is not affected.

## Building

### Prerequisites
- Qt5 development libraries
- C++11 compatible compiler
- Cross-compilation toolchain (for embedded targets)

### Build Configuration
The Makefile is configured for buildroot cross-compilation:

```makefile
# Key variables
STAGING_DIR     # Buildroot sysroot path
QT5_INCDIR     # Qt5 include directory
QT5_LIBDIR     # Qt5 library directory
MOC            # Meta Object Compiler path
```

### Build Commands
```bash
# git clone the sources
git clone -b pi4-983-interrupt-touch https://github.com/hackboxguy/br-wrapper.git

# cd into the sources and comment-out NetworkInterface.moc include line which is needed when building from buildroot as a package
cd br-wrapper/package/qt-demo-launcher/src/
sed -i 's|^\([[:space:]]*\)#include "NetworkInterface\.moc"|\1//#include "NetworkInterface.moc"|' NetworkInterface.cpp

# make
qmake qt-demo-launcher.pro;make

# deploy
./qt-demo-launcher --config qt-demo-launcher.json --port=8081
```

### Build Dependencies
```bash
# Ubuntu/Debian
sudo apt-get install qtbase5-dev qtbase5-dev-tools

# Buildroot (add to config)
BR2_PACKAGE_QT5=y
BR2_PACKAGE_QT5BASE=y
BR2_PACKAGE_QT5BASE_WIDGETS=y
```

## Examples

### Basic Automation Script
```bash
#!/bin/bash
HOST="192.168.1.100"
PORT="8081"

# Function to send command
send_command() {
    echo "$1" | nc -q 0 $HOST $PORT
}

# Start gallery app
echo "Starting gallery..."
send_command "start-app gallery"

# Wait 10 seconds
sleep 10

# Check if still running
STATUS=$(send_command "get-running-app")
echo "Running app: $STATUS"

# Stop the app
echo "Stopping app..."
send_command "stop-app"
```

### Configuration for Kiosk Mode
```json
{
  "launcher": {
    "title": {
      "text": "Information Kiosk",
      "font_size": 48
    },
    "window": {
      "width": 1920,
      "height": 1080
    },
    "layout": {
      "type": "vertical",
      "spacing": 50
    },
    "buttons": [
      {
        "id": "info",
        "enabled": true,
        "text": "Information Center",
        "program": "/usr/bin/info-app",
        "size": {
          "width": 800,
          "height": 200
        },
        "font_size": 36
      }
    ]
  }
}
```

### Multi-App Demo Configuration
```json
{
  "launcher": {
    "title": {
      "text": "Touch Demo Suite"
    },
    "layout": {
      "type": "grid",
      "columns": 2,
      "rows": 2,
      "spacing": 20
    },
    "buttons": [
      {
        "id": "gallery",
        "text": "Photo Gallery",
        "program": "/usr/bin/touch-gallery",
        "arguments": ["/Pictures"],
        "position": { "row": 0, "column": 0 }
      },
      {
        "id": "drawing",
        "text": "Drawing App",
        "program": "/usr/bin/drawing-app",
        "position": { "row": 0, "column": 1 }
      },
      {
        "id": "browser",
        "text": "Web Browser",
        "program": "/usr/bin/qtwebkit-browser",
        "arguments": ["--fullscreen", "http://example.com"],
        "position": { "row": 1, "column": 0 }
      },
      {
        "id": "exit",
        "text": "Exit",
        "action": "quit",
        "background_color": "#8E4000",
        "position": { "row": 1, "column": 1 }
      }
    ]
  }
}
```

## Troubleshooting

### Common Issues

#### Application Won't Start
```bash
# Check if program exists
ls -la /usr/bin/your-app

# Check permissions
chmod +x /usr/bin/your-app

# Test manually
/usr/bin/your-app

# Check launcher logs
journalctl -f | grep qt_demo_launcher
```

#### Network API Not Working
```bash
# Check if port is open
netstat -ln | grep 8081

# Test connection
telnet 192.168.1.100 8081

# Check firewall
sudo ufw status
```

#### Touch Events Not Working
```bash
# Check input devices
ls /dev/input/event*

# Verify Qt environment
export QT_QPA_PLATFORM=linuxfb
export QT_QPA_EVDEV_TOUCHSCREEN_PARAMETERS=/dev/input/event0
```

#### JSON Configuration Errors
- Validate JSON syntax using `jq` or online validator
- Check file permissions and encoding (UTF-8)
- Verify all required fields are present
- Use debug output to see config loading messages

### Debug Mode
```bash
# Enable Qt debug output
export QT_LOGGING_RULES="*.debug=true"
qt-demo-launcher --config debug-config.json

# Check debug messages
qt-demo-launcher 2>&1 | grep -E "(Config|Network|App)"
```

### Performance Issues
- Reduce button count or image sizes
- Use simpler layouts (vertical instead of grid)
- Optimize icon file sizes and formats
- Check system resources (memory, CPU)

### File System Issues
```bash
# Check disk space
df -h

# Verify directories exist
mkdir -p /Pictures /tmp/runtime-root

# Check Qt font directory
ls -la /usr/share/fonts/
```

## Environment Variables

The launcher sets up the following environment for launched applications:

```bash
QT_QPA_PLATFORM=linuxfb
QT_QPA_FB_HIDECURSOR=1
QT_QPA_EVDEV_TOUCHSCREEN_PARAMETERS=/dev/input/event0
QT_QPA_FONTDIR=/usr/share/fonts/dejavu/
XDG_RUNTIME_DIR=/tmp/runtime-root
```

## Version History

- **v2.0** - Added network API, async app launching, improved configuration
- **v1.0** - Initial release with touch interface and JSON configuration

## USB video for the Demo Video tile (and the Stream Deck's Default Ref Video key)

`kodi-video.sh` (the Demo Video tile) plays, in this order: the first video in a USB stick's
`Videos/` folder; else the first video at the stick's top level (e.g. `sample-video.mp4`);
else the image's `ref-video.mp4`; else `flower.mkv`. "First" follows the extension order mkv,
mp4, avi, mov, wmv, flv, webm, m4v, ts - keep one video per place. The rule is
`find_usb_video` in `kodi-usb-common.sh`, which the Stream Deck's Default Ref Video key
(streamdeck-ctrl, `launch-default-ref-video.sh`) sources too, so the two never differ.
Host test: `sh tests/test-kodi-usb-video.sh`.

## Quick Video (`quick-video.sh`, the Stream Deck's Quick Video key)

A hidden entry (`quick-video`, page `_internal`): a video from the USB stick straight into
`dual-video-player`, without Kodi. It plays about half a second after `start-app` (Kodi's Demo
Video takes 7-8 s), the same picture on every HDMI output, looping. Video only: the player has
no sound.

- **Which video**: the stick's `Videos/` folder, then its top level, each sorted by name; the
  Dual Video pair (`dual-player-video-1/2.mp4`) and dotfiles are left out. The player's own
  `--probe` decides what plays (H.264/H.265 up to 2560x1600 on the Pi 4); anything else is
  skipped. The image's `ref-video.mp4` (3840x1440) is too large for this player, so there is no
  fallback: without a playable video on a stick the entry fails (the Demo Video tile and the
  Default Ref Video key still play it through Kodi).
- **Next video**: candidate N is played, N from `/tmp/quick-video.next` (read once, wraps
  around, default 0); `/tmp/quick-video.current` holds `N<TAB>path<TAB>count` while it plays.
  The Stream Deck key writes N+1 there and starts the entry again to step through the stick.
- `quick-video.sh --check` (the `available_command`): exit 0 when the stick holds a video file
  (no probe, cheap enough for a 3 s poll), else the reason. `--list`: the playable candidates.
- The player gets a one-item playlist (`/tmp/quick-video-playlist.json`, `"loop": true`) with
  `--root` set to the video's folder, so Pause, Seek, Loop and Stop work as for USB Media.

Host test: `sh tests/test-quick-video.sh`.
