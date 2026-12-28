# Citadel for Windows

A small native Windows 10/11 version of Obsidian Citadel: one `.exe`, no installer, no runtime.

- **Gaming mode** closes the background apps you ticked, switches to the High performance power plan and, if you opt in, pauses a few Windows services. **Back to normal** undoes all of it.
- **Meters** for CPU, RAM, GPU and video memory with peaks, and a plain-language line saying which kind of memory ran out.

## Code

| File | What |
|---|---|
| [`src/core.cpp`](src/core.cpp) | Mode logic, undo file, rules for what may be closed, memory diagnosis. No direct system changes: those go through the `Os` interface |
| [`src/os_windows.cpp`](src/os_windows.cpp) | Power plans, processes, services, meters (PDH and DXGI) |
| [`src/main.cpp`](src/main.cpp) | Window, tray icon, sampling thread |

Rules worth keeping:

- Every change is written to `%APPDATA%\ObsidianCitadel\gaming-state.ini` before it is made, so a crash can be undone on the next start.
- Apps are asked to close first. One that still shows a window is left alone; only apps without a visible window are ended.
- The app runs without admin rights. Services are changed by a second, elevated copy that only accepts the names in `knownServices()` and never changes their startup type.

## Build and test (on Linux)

```bash
sudo apt install g++-mingw-w64-x86-64-posix zip wine xvfb
./build.sh        # build/Citadel.exe and build/Citadel-for-Windows.zip
./build.sh test   # also runs the tests under Wine
```

Wine has no power plans, GPU counters, UAC prompts or Store apps, so those need a check on real Windows.
