# InlongSlicer MCP client

`orca_mcp.py` launches InlongSlicer with its MCP server and talks to it, from a shell or from
Python. It uses only the standard library. `docs/HLSD/mcp-server.md` covers the server, and
`docs/HLSD/mcp-tools.md` its commands.

## Commands

| Command | What it does |
|---|---|
| `launch [--headless [kwin\|gnome-shell] \| --xvfb] [--cad] [--unrestricted-scripts] [--printer "<model>@<nozzle>"] [--vendor V] [--filament F] [--datadir DIR] [--port N] [--bin PATH] [--print-config] [-- app args]` | Start InlongSlicer with `--mcp`, wait until it is ready, print the session |
| `call TOOL ['<json args>'] [--wait]` | Call a tool and print its JSON result; `--wait` follows a returned job to its result |
| `tools` | List the tools, with the first line of each description |
| `widgets ['<json args>']` | Print the `widget_list` tree |
| `screenshot OUT [--target main\|canvas\|dialog]` | Save a full-size PNG, replacing `OUT` if it exists |
| `run-replay FILE [--out DIR]` | Run a replay in the launched instance and print the result; exit 0 when it passes |
| `stop` | Stop the app and its private display, and remove the session |

`launch` creates a fresh temporary datadir unless you pass `--datadir`. It seeds the datadir with
an `InlongSlicer.conf` that has a finished setup wizard and one printer and filament (by default the
Custom vendor's Generic Klipper Printer 0.4 nozzle with Generic PLA, so a first start copies no other vendor's
profiles; `--vendor V --printer "<model>@<nozzle>"` seeds another, its preset named as the vendor's profiles name
it, with `--filament` or the model's first default filament), with update checks and daily tips turned off, and with the Inlong Cloud login kept
in a token file in the datadir (`use_encrypted_token_file`) instead of the system's secret store, so the
instance starts signed out and never reads your login: on macOS that read would stop a newly built app at
a keychain prompt. A seeded datadir's main window opens 1600×900 at the top left of the screen's work area
(on macOS below the menu bar), so it fits on a 1920×1080 screen, instances started side by side stay on
screen, and the tests' views and screenshots all have one size; the tests that size the window ask for
the same 1600×900. `--cad` starts the app with
`--cad`, which turns the Design (CAD) tab on for that run, and with it its commands, and
`--unrestricted-scripts` starts it with `--unrestricted-scripts`, which lets Python scripts
(`script_run`) run unrestricted for that run. Neither writes the datadir's `InlongSlicer.conf`, and a later
launch without them has the settings the datadir holds. The token comes from
`ORCA_MCP_TOKEN` or is generated, and it reaches the app through the environment, not the command
line. On Linux, `launch` also sets `SSL_CERT_FILE`, so a fresh datadir doesn't prompt for a CA
bundle, and if that prompt does come up anyway, as when the file it names is gone, `launch` answers it
with Yes, as it waits for the app to be ready: an unattended launch has no person to answer it. It answers No
to the prompt to restore unsaved items, which opens when the last app on the datadir was ended with a project
unsaved, so a launch always starts on an empty project. On
Windows, it gives the instance its own WebView2 profile in the datadir, apart from the one
your own InlongSlicer uses, and finds `build-clang\src\Release\inlong-slicer.exe` as well; run the
commands as `python tools/mcp/orca_mcp.py …`. On macOS, it finds the app bundle's binary under
`build/arm64`, `build/x86_64`, `build/universal` or `build`: the bundle the CMake target builds in
`src/Release`, or the one `build_release_macos.sh` assembles in `InlongSlicer`. The app opens on the
desktop and takes focus while it starts, and needs no CA-bundle setting.

On Linux, `--headless` and `--xvfb` keep the app off your desktop, on a private screen of
`--width`×`--height` (default 1600×1000), and run it as an X11 client (`GDK_BACKEND=x11`). Use
`--headless` on a machine with a desktop. It starts a headless Wayland compositor on a session bus of
its own and runs the app on that compositor's XWayland. The app draws with the GPU's OpenGL driver,
as on your desktop, and the compositor is a window manager, so focus, stacking and popup lists
behave as they do there; dialogs show in screenshots and recordings, and the private bus keeps the
D-Bus services the app starts, such as the desktop portals, out of your session. It takes KWin
(`kwin_wayland --virtual`), else GNOME Shell (`gnome-shell --headless`, which every GNOME desktop
has); `--headless kwin` or `--headless gnome-shell` names one. On another desktop, such as Xfce or
LXQt, install KWin to draw with the GPU. GNOME Shell starts a whole session's services on its bus,
so it runs on a directory of its own in your runtime directory, as its runtime, configuration,
data, cache and state directories, and its services never touch your session's files or mounts;
stopping it removes the directory. It starts on the desktop, without the overview or the welcome
tour, and your other processes open its display by name, as they open Xvfb's. Unlike KWin, it
keeps windows below its top bar, and it brings a minimized window back only when the app activates
it, so `window_set` restores one there as on Wayland, which also raises it. The
compositor's output goes to `<datadir>/mcp-display.log`. When neither is installed or starts,
`--headless` says so and falls back to Xvfb. `--xvfb` is for a machine without a desktop, such as a
CI runner or a server. It
starts Xvfb on a free display between `:90` and `:119`, one of its own even when other launches
start at the same moment, as a sweep's jobs do. Xvfb draws OpenGL in software, and runs Openbox
as its window manager when Openbox is installed, as Chromium's tests do under Xvfb. Without a window
manager, a popup list, such as a combo box's drop-down or the Print button's menu, closes as soon as
it opens, and `launch` says so. Xvfb runs with `-noreset`, and its pointer is parked in the bottom-right
corner. In the middle of the screen, the pointer would raise tooltips over whatever opens there, and
they would show in screenshots. The app's output goes to `<datadir>/mcp-launch.log`. `--timeout`
(default 120 s) limits how long `launch` waits for `ready`.

## Session file

`launch` writes `{port, token, pid, datadir, display_server, display_server_pid, display_env,
display}` to `$ORCA_MCP_SESSION`, or to `~/.cache/inlong-mcp/session.json` if that is unset.
`display_server` is `kwin`, `gnome-shell`, `xvfb` or null (your desktop), and `display_env` holds the
variables the app was started with to reach it (null for one removed), which `app_env()` applies to
another process. The file is mode 0600, and every other command
reads it. To run several instances at once, give each its own `ORCA_MCP_SESSION` and `--port`.

## From Python

```python
import os, sys
sys.path.insert(0, "tools/mcp")
from orca_mcp import OrcaMcp, McpError

orca = OrcaMcp(port=13619, token=os.environ["ORCA_MCP_TOKEN"])
orca.call("project_import", paths=["/abs/path/part.stl"])
result = orca.await_job(orca.call("plate_slice"))    # follows a job envelope to the end
orca.call("app_wait", **{"for": "idle"})             # "for" is a Python keyword
info, pngs = orca.images("window_screenshot", target="canvas")
```

`call()` returns the tool's JSON result and raises `McpError` when the tool reports an error. The server
rounds a reply's numbers for an agent to read (4 decimals, or 3 significant digits where that keeps more);
`orca.exact_numbers = True` asks every later call for them whole, for a check that computes with them.
`call_with_text()` also returns the text blocks after the JSON one, such as `widget_list`'s tree.
`images()` also returns the PNG bytes of the image blocks. `call_raw()` returns the MCP result
unchanged. With `ORCA_MCP_CALL_LOG` set to a file, every call appends a JSON line with its tool, its
time in milliseconds and whether it succeeded, which shows where a test spends its time.

To drive an InlongSlicer that is already running with the MCP server on (`--mcp`, or "MCP server"
under AI features in Preferences), attach to it through its datadir instead of a port and token:

```python
orca = OrcaMcp.from_datadir()                        # the datadir the app uses without --datadir
orca = OrcaMcp.from_datadir("/abs/datadir")          # an app started with --datadir /abs/datadir
design = orca.call_command("design_describe")             # a Design command (the Design tab on)
orca.call_command("construct_helix", radius=10, pitch=3, height=30)
```

`from_datadir()` reads the port and token from `<datadir>/mcp/server.json`, which the server writes
when it starts. Without a datadir it takes `default_datadir()`: `%APPDATA%\InlongSlicer` on Windows,
`~/Library/Application Support/InlongSlicer` on macOS, `$XDG_CONFIG_HOME/InlongSlicer` (or
`~/.config/InlongSlicer`) on Linux. A portable install keeps its datadir in `data_dir` beside the
binary (beside the `.app` on macOS) and is found only when that datadir is given, or the binary as
`from_datadir(exe=...)`; a symlink to the binary is resolved on Linux, as the app resolves its own,
and taken as it is on Windows, as the app takes it. On macOS it is taken as it is, as the stdio
bridge (`McpStdioBridge.cpp`) takes it; whether the app itself resolves a symlinked binary there is
unverified, which matters only for a symlinked binary. When the file is missing, or a ping to the
port it names fails (nothing listens there, or another server answers), `from_datadir()` raises
`McpError` saying so, with the failure as its cause.

`call_command(tool, **args)` calls `tool_call {tool, args}`, follows a running job to its end and
returns the command's reply. A call whose first
reply says a dialog blocks it fails at once, naming the dialog, rather than waiting on it. A call that
first replied `running` and opens a dialog later is waited on up to the timeout (600 s), since `app_wait`
reports only that its job is still running. Every `McpError` it raises starts with the command's name
(`"solid_extrude: ..."`) and has the original error as its cause. `tool_list {group: "Design"}` lists the
Design commands with what each does, and `tool_describe {tool}` gives one's manual, its arguments and examples among it.
