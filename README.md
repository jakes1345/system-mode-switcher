<p align="center">
  <img src="assets/icon.png" alt="Obsidian Citadel icon" width="96">
</p>

<h1 align="center">Obsidian Citadel</h1>

<p align="center">
  Switch a Linux workstation between work modes in one click.
</p>

---

One Linux machine often does several jobs: gaming, web development, running local AI models, a security lab. Each job wants different things running and different kernel settings. Obsidian Citadel stores each job as a **profile**: which systemd services and background processes should run, and how the CPU, GPU, memory and audio should be tuned. Applying a profile makes the machine match it, and keeps it that way.

It is built for, and used daily on, my own workstation. The default service list, process list and Docker Compose paths in [`src/core/config.cpp`](src/core/config.cpp) describe that machine. To match yours, list your services and processes in `/etc/obsidian-citadel/citadel.toml` (see [Security](#security)) and edit the profiles in the dashboard or `~/obsidian-citadel.toml`.

On Windows? There is a smaller, separate version in [`windows/`](windows/).

## How it works

```
 Qt dashboard ──┐
 tray icon ─────┼── JSON over unix socket ──▶ citadel-hub (root, systemd)
 CLI ───────────┘                                │
                                                 ├─ reconciler: applies a profile once, then corrects drift every 10 s
                                                 └─ builds a bash script and runs it as root
```

Everything is C++17 and Qt 6: three small binaries in `/opt/obsidian-citadel/bin`.

- **Hub** (`citadel-hub`, [`src/hub/`](src/hub/)): a root daemon run by systemd ([`citadel-hub.service`](internal/systemd/citadel-hub.service)). It listens on the unix socket `/run/citadel/hub.sock` and speaks newline-delimited JSON: `set_profile`, `get_state` and `stream_telemetry` ([`protocol.h`](src/core/protocol.h)). `set_profile` returns once the change has run, with its real result. `get_state` names an active profile only if its last apply succeeded, and otherwise says that it is still being applied or which steps failed; the dashboard, the tray and the CLI show that instead of the mode. Telemetry comes straight from `/proc` and sysfs, and is only sampled while a client is watching.
- **Reconciler** ([`reconciler.cpp`](src/hub/reconciler.cpp)): applies a profile in full once, when you switch to it. After that it checks services and processes every 10 seconds and corrects only what has drifted, so a service you stop by hand comes back. Anything still drifting after 3 corrections is logged and left alone until the profile is applied again. Each check is one D-Bus call to systemd for all units and one scan of `/proc`, with no `systemctl` processes started per service.
- **Dashboard** (`obsidian-citadel`, [`src/gui/`](src/gui/)): an unprivileged Qt Widgets app. It edits profiles and toggles services and processes; Apply sends the switches exactly as they are set. It also shows live CPU, GPU, RAM and network usage streamed from the hub, and stops streaming while the window is hidden or minimized.
- **Tray icon**: built into the dashboard. `obsidian-citadel --tray` starts with just the tray icon. Its menu switches profiles directly through the hub, and closing the dashboard returns to the tray.
- **CLI** (`obsidian-citadel-cli`, [`src/cli/`](src/cli/)): `status`, `set` and `monitor` from a terminal.

## Profiles

Six profiles are built in. Every one can be edited, and you can add your own.

| Profile | Runs | Tuning |
|---|---|---|
| **Balanced** | Leaves services and processes as they are | Stock desktop: undoes all kernel tuning |
| **Gaming** | Only what a game needs: Docker, databases and web servers are stopped | `performance` CPU governor, CPU cores reserved for the game, swappiness 10, THP off, AMD GPU forced to its high performance level, higher PipeWire priority |
| **Programming** | Docker, PostgreSQL, MySQL, Nginx, PHP-FPM, Samba, Cloudflare Tunnel | Balanced defaults |
| **AI + Dev** | The Programming stack plus Ollama, a Qdrant vector database and a local AI assistant stack | THP `madvise` |
| **Red Team** | Fail2Ban, Snort, Tor and an OWASP Juice Shop lab | Stealth: IPv4 TCP and DNS routed through Tor, IPv6 and other UDP blocked, SSH port closed, Wi-Fi MAC randomized, Bluetooth blocked, page caches dropped and swap cycled on apply |
| **Game Dev** | MySQL, Nginx and Samba for sharing builds | Light background load |

## What a profile controls

- **Services:** start, stop or freeze (`systemctl freeze`) any systemd unit. A stopped service and its socket, path or timer triggers are masked until reboot (`systemctl mask --runtime`), so nothing can quietly start it again; switching to a profile that wants it lifts the mask.
- **Processes:** start, kill, or freeze in a cgroup v2 freezer (`/sys/fs/cgroup/citadel_cryo_*`). A frozen process keeps its memory but gets no CPU, and thaws instantly when you switch back. Docker Compose stacks are recognised by container name.
- **CPU:** scaling governor and energy-performance preference, plus reserving the last two cores for the game while system tasks are kept off them.
- **Memory:** swappiness, transparent huge pages, `vm.dirty_ratio` and `vm.dirty_background_ratio`.
- **GPU:** the vendor is detected from the card's PCI ID. Telemetry comes from sysfs on AMD and Intel and from `nvidia-smi` on NVIDIA; [LACT](https://github.com/ilya-zlobintsev/LACT) reports AMD performance mode if it is installed. On AMD, a profile can force the DPM performance level to `high`. A profile's GPU power limit is applied on switch (reset to the card default when unset), and the dashboard sets NVIDIA performance mode for your session after a successful apply.
- **Audio:** raises PipeWire and WirePlumber scheduling priority for lower latency while gaming.
- **Network:** transparent Tor routing, blocking IPv6 and UDP that Tor can't carry, SSH lockout, MAC randomization and Bluetooth blocking (Red Team).

### Tuning steps

The kernel and hardware steps of a full apply are in `appendTuning()` in [`src/core/applyscript.cpp`](src/core/applyscript.cpp). [`TODO.MD`](TODO.MD) is the roadmap for more.

## Requirements

- Linux with systemd and cgroups v2
- Qt 6.2 or later (Core, Gui, Widgets, DBus, Network). Building needs CMake 3.22+, a C++17 compiler and the Qt development files:
  ```bash
  sudo apt install cmake g++ ninja-build pkg-config qt6-base-dev
  ```
- A system tray that supports StatusNotifierItem or XEmbed, for the tray icon
- `fonts-noto-color-emoji` for the profile icons
- Optional: `nvidia-smi` or `lact` for GPU control, NetworkManager for MAC randomization, Tor for the Red Team profile (the installer opens the two local ports it needs)

## Installing

```bash
git clone https://github.com/jakes1345/system-mode-switcher.git
cd system-mode-switcher
sudo ./install.sh
```

`install.sh` builds the binaries (as your user) and installs them to `/opt/obsidian-citadel/bin`, owned by root, with `obsidian-citadel` and `obsidian-citadel-cli` linked into `/usr/local/bin`. It removes what the Python version installed there, installs the desktop entry, icons and PolicyKit policy, fills in your user name in [`citadel-hub.service`](internal/systemd/citadel-hub.service), and enables and starts the hub. Launch **Obsidian Citadel** from your app menu.

If Tor is installed, the installer adds `TransPort 127.0.0.1:9040` and `DNSPort 127.0.0.1:5353` to `/etc/tor/torrc` for Red Team, unless they are already there; it changes nothing else in that file and stops if Tor would reject the result. Installed Tor later? Run `sudo /opt/obsidian-citadel/bin/citadel-tor-setup`.

The hub runs that copy, not your checkout: re-run `sudo ./install.sh` after changing the source. Hub logs go to `/var/log/obsidian-citadel/citadel.log` and the journal (`journalctl -u citadel-hub`).

For Debian and Ubuntu, `./build_deb.sh` builds a `.deb` package instead.

### Running from source

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
sudo CITADEL_USER=$USER CITADEL_CONFIG=$HOME/obsidian-citadel.toml ./build/citadel-hub
./build/obsidian-citadel              # the dashboard, in another terminal
```

To try a build next to an installed hub, point both at a scratch socket (unix socket paths are limited to 108 bytes): `CITADEL_HUB_SOCKET=$XDG_RUNTIME_DIR/citadel-dev.sock`. A hub not running as root applies changes through `pkexec`.

`CITADEL_USER` decides who may connect to the hub's socket; without it only root can.

## Command line

```bash
obsidian-citadel-cli status           # active profile, whether it really applied, and system state
obsidian-citadel-cli set Gaming       # switch profile
obsidian-citadel-cli monitor          # live telemetry
```

## Security

- **Red Team only counts as on when none of its essential steps failed**, Tor routing and the random MAC included. Otherwise the dashboard, the tray and `obsidian-citadel-cli status` say `ASSUME NO TOR`. When the hub restores Red Team after a reboot and that fails, it tries again after 5 s, then less and less often (at most every 5 minutes), until it works or you switch mode. Until Tor routing is in place, traffic goes out directly: Citadel does not block it.
- **What Red Team covers.** New IPv4 TCP connections and DNS from this machine go through Tor. IPv6 and all other UDP are refused, so QUIC, voice and video calls, UDP VPNs and network time sync don't work in this mode; DHCP still does. Not covered: IPv4 ping, connections that were already open when you switched, replies to machines that connect to this one, and traffic from Docker containers.
- **Leaving Red Team undoes it, even after a reboot.** Your original MAC settings and whether Bluetooth was on are kept in `/var/lib/obsidian-citadel/prev-state` until they have been put back.
- **The hub listens only on a unix socket**, `/run/citadel/hub.sock`, owned by the user named in `CITADEL_USER` with mode `0600`, and also checks each connecting process's uid (`SO_PEERCRED`). There is no TCP port: other machines and other local users can't reach it. Requests over 1 MiB are dropped.
- **Commands come only from root-owned config.** The services and processes a profile may manage, including every `start_cmd` and `stop_cmd`, come from `/etc/obsidian-citadel/citadel.toml` (same TOML format, `[[service]]` and `[[process]]` tables) or the built-in defaults. That file and its directories must be owned by root and not group- or world-writable, or the hub refuses it. Your `~/obsidian-citadel.toml` and the dashboard only supply profile values: on/off for known services and processes, and checked tweak values.
- **Processes and Docker Compose stacks run as you, not as root.** So `${HOME}` in a compose file is your home folder, and a changed compose file gains nothing from root. Your user has to be allowed to use Docker (the `docker` group on most systems); without that, the stack is reported as failed.
- **The hub runs root-owned code.** It is a compiled binary in `/opt/obsidian-citadel/bin`, owned by root and not writable by your user. It reads your config file but parses it as untrusted data, with nesting depth and value ranges bounded.
- **Applying changes as root outside the hub needs your password.** When the hub isn't running as root (from source, say), it applies changes through `pkexec /usr/local/bin/citadel-apply`. The PolicyKit policy ([`com.obsidian.citadel.policy`](internal/security/com.obsidian.citadel.policy)) requires an administrator password for that, cached for a few minutes (`auth_admin_keep`), and the wrapper only runs a private root-owned copy of a script owned by the user who authenticated.

## Tests

```bash
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build --output-on-failure
```

The tests never change the system: apply scripts run against fake `systemctl`/`docker` commands, and the hub socket tests use a fake script runner.
