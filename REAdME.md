# kv-offload-nvme · `autoswap`

**Keep the app you are using fast when RAM runs out.** `autoswap` is a small
background program, written in C++ and built with clang. It watches your RAM. When RAM gets
tight, it pushes **idle background apps** out to swap on your NVMe SSD. The app
in front of you (a game, your editor, a local LLM server) keeps its memory and
does not stutter.

It started as a way to run long-context LLMs on 8–16 GB machines. The same idea
works for gaming, coding and everyday multitasking.

**Power and heat mode** does the same for the CPU. When the machine is busy,
warm or on battery, background apps that keep using CPU go into low-power mode,
and the app in use keeps the fast cores. When the machine calms down, every app
goes back to normal. It cannot add computing power, and chips already protect
themselves from heat by slowing everything down. What autoswap changes is
*who* slows down first: background work, not the app you are using.

| | Windows | Linux | macOS |
| :-- | :-- | :-- | :-- |
| Watches RAM, swap and per-app memory | ✅ | ✅ | ✅ |
| Pushes idle apps to swap / pagefile | ✅ `EmptyWorkingSet` | ✅ `process_madvise` (kernel 5.10+) | ❌ (macOS does not allow it) |
| Knows which app is in front | ✅ | ✅ X11 · sway and Hyprland written, not yet tested · ❌ GNOME/KDE on Wayland | ✅ |
| Eco: slows busy background apps | ✅ Efficiency mode | ✅ app scope / priority | ✅ background mode |
| Boost: raises the app in use | ✅ | ✅ | ➖ macOS does it itself |
| Heat guard | ✅ CPU slowing itself down | ✅ CPU temperature | ✅ thermal pressure |
| Freeze long-idle apps (off unless `--freeze`) | ✅ | ✅ apps with their own scope | ➖ App Nap does it |
| Measures watts (`autoswap power`) | ✅ on battery | ✅ on battery, CPU via RAPL as root | ✅ |
| Tested on a real machine | ❌ builds, not run yet | ✅ Ubuntu 24.04 VM (see below) | ✅ |

---

## Quick start: one command

The launcher works out which OS you have, builds `autoswap` with clang (the
first time, or after the code changes), **checks your machine**, and then
starts it:

```bash
# Linux and macOS
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
./run.sh gaming            # or: daily, coding, llm
```

```bat
:: Windows (Command Prompt or PowerShell)
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
run.cmd gaming
```

You only need clang installed; the launcher tells you how if it is missing.
Extra options go straight to `autoswap`, for example
`./run.sh coding --dry-run --protect "Antigravity*"`.

### What the check looks at

The launcher runs `autoswap check` first. You can also run it on its own.
Example output from a Linux laptop with an NVMe drive:

```text
$ ./build/autoswap check
autoswap 0.1.0 system check

System    Ubuntu 24.04.4 LTS | kernel 6.8.0-117-generic | x86_64
Hardware  ThinkPad T14 | AMD Ryzen 7 PRO 5850U | 16 CPUs
RAM       16.0 GB total, 41% used now
Swap      16.0 GB, 0 MB used
          /swapfile -> nvme0n1, NVMe

[ OK ] Trimming       Linux can push idle apps to swap (process_madvise)
[ OK ] Swap           16.0 GB of swap
[ OK ] Swap disk      swap is on NVMe (/swapfile on nvme0n1)
[WARN] Permission     not root: trimming other apps needs sudo or CAP_SYS_NICE
                      fix: run.sh grants it for you once; ...
[ OK ] Foreground app X11 (_NET_ACTIVE_WINDOW)
[ OK ] Eco            app scopes (cgroup v2) and process priority
[ OK ] Boost          raises the app in use (cgroup v2 / priority)
[ OK ] Heat sensor    CPU temperature sensor
[ OK ] Power meter    battery draw (on battery only)
[INFO] Freeze         off unless you add --freeze (pauses apps idle in the background)

Result: READY. autoswap will slow background apps when the machine is busy, hot or on battery, and push idle apps to swap when RAM runs low.
```

| Check | What it means |
| :-- | :-- |
| **System** | OS and version, kernel, CPU type (x86_64 / arm64), model, CPU count |
| **Trimming** | Can this OS move another app's memory? Windows: yes. Linux: kernel 5.10+. macOS: no (monitor only) |
| **Swap** | Is there swap or a pagefile, and is it big enough (8–16 GB recommended)? No swap = **FAIL** |
| **Swap disk** | Which disk holds swap: NVMe, SSD, hard disk, or zram (compressed RAM). Works through partitions, LVM and LUKS |
| **Permission** | Linux: root or `CAP_SYS_NICE`. Windows: Administrator (optional; without it, admin apps are skipped) |
| **Foreground app** | Can autoswap see which app you are using? Without it, eco, boost and freeze stay off |
| **Eco / Boost / Freeze** | Which power features work here, and how (see [Power and heat mode](#power-and-heat-mode)) |
| **Heat sensor** | CPU temperature (Linux), thermal pressure (macOS), or the CPU slowing itself down (Windows) |
| **Power meter** | Whether `autoswap power` can read watts here |

The result is one of three:

* **READY**: everything autoswap can do here is set up. The launcher starts it
  (on Linux it grants `CAP_SYS_NICE` once, or falls back to `sudo`).
* **NOT READY YET**: something marked `[FAIL]` (usually no swap) needs fixing;
  the check prints the exact fix. The launcher still starts the features that
  already work, for example eco mode without swap.
* **MONITOR ONLY**: it can neither trim nor slow apps here (for example Linux
  older than 5.10 with no way to see the app in front). autoswap still starts
  and reports memory pressure and the apps worth closing.

`autoswap check` exits with code 0 (ready), 1 (not ready) or 3 (monitor
only), so other scripts can use it too.

---

## How it avoids lag

Pushing the *wrong* app to disk causes the very stutter we want to prevent, so
`autoswap` is careful about what it touches:

* **Only acts under pressure.** Nothing happens until RAM use reaches the *high*
  mark (for example 85%). Then it frees memory until RAM is back at the *low* mark
  (for example 75%) and stops. The gap between the two marks stops it from switching
  on and off over and over.
* **Never touches the app you are using.** It skips the app in front (Windows,
  macOS, and Linux on X11, sway or Hyprland), any app that used CPU recently,
  the OS itself (window manager, audio, shell), and every app on your
  protected list.
* **Only idle apps.** An app must be idle for a while (15–60 s depending on the
  profile) before it counts as idle. A newly started app is never trimmed
  straight away.
* **A few apps at a time.** The biggest idle apps go first, at most 2–4 per check.
  An app it just trimmed is left alone for a while.
* **Light itself.** It runs at low CPU and disk priority. It checks every 1–2 s and
  uses about 2 MB of RAM and roughly 0.1% of one CPU core (measured on a Mac
  with about 500 processes running).

A trimmed app is not closed. Its memory goes to swap, and it reloads on its own
when you switch back to it. That takes a moment, which is why only idle apps are
chosen.

```mermaid
graph LR
    A[Check RAM every 1-2 s] -->|RAM >= high mark| B[List apps]
    B --> C{Foreground, protected,<br/>system, busy or small?}
    C -->|yes| D[Leave in RAM]
    C -->|no, idle| E[Biggest idle apps first]
    E --> F[(Swap / pagefile on NVMe)]
    F -->|RAM <= low mark| A
```

## Power and heat mode

Swapping memory alone cannot save power or add speed; how the CPU is shared
can. Background apps that keep using CPU (browser tabs, chat apps, updaters,
indexers) make heat even when you are not looking at them. Power and heat mode
slows them first, so the app you are using keeps its speed.

**It acts only when your resources call for it.** Every check reviews CPU use,
heat and the power source:

* CPU at 70% or more for two checks in a row, the machine warm or hot, or
  running on battery: power mode switches on.
* After 30 s of calm (CPU under 50%, normal heat, on the charger) it switches
  off and **every app goes back to normal**.
* While it is off, autoswap changes nothing.

**What it does while on:**

| | Windows | Linux | macOS |
| :-- | :-- | :-- | :-- |
| **Eco**: a background app using CPU | Efficiency mode (EcoQoS) + below-normal priority | its own systemd scope gets `cpu.weight` 10; otherwise nice 19, lowest disk priority, efficiency cores on hybrid CPUs | background mode (lowest CPU priority, slower disk) |
| **Heat guard**: when warm | eco for almost every background app (from 0.5% CPU) | same | same |
| **Heat guard**: when hot | background apps only run when the CPU is otherwise idle | scope capped at 25% of a core; otherwise idle scheduling | background mode is already the strongest |
| **Boost**: the app in use | above-normal priority | `cpu.weight` 300, or nice -5 | macOS does this itself |
| **Freeze** (only with `--freeze`): idle 10 min in the background | suspended | its scope is frozen | not offered: App Nap already pauses hidden apps |

**Switching back is instant.** autoswap looks at the app in front four times a
second; the moment you switch to a slowed or frozen app it gets full speed
back. Its helper processes (browser tabs, Electron helpers) count as the same
app, and so do the programs that started it.

**Never slowed or frozen:**

* the app in use and its helpers
* apps making sound, using the microphone or camera, or downloading (more than
  1 MB/s), and for 30 s after (so a call or a song in a browser tab is safe)
* calls, music and recording apps (Zoom, Teams, Discord, Slack, Skype, OBS,
  Spotify, Music, VLC, mpv, IINA, foobar2000)
* the OS's own programs, other users' programs, and your `--protect` list
* an app that already put itself in background mode is left as it is

**Freeze is off by default for a reason:** a frozen app does nothing at all
until you switch to it. A chat app misses messages, a sync app stops syncing,
and an app that only lives in the tray or menu bar has no window to switch
to. Turn it on only if you know which apps you leave idle.

**If autoswap stops or crashes,** nothing stays slowed: every change is written
to a small state file, and a guard process that waits next to `autoswap run`
puts every app back the moment it ends, even after `kill -9`. Programs that a
slowed app started meanwhile (they inherit the slowdown from the OS) are put
back too. If autoswap and its guard are killed at the same moment, the next
start does it, or run `autoswap reset` as the same user that ran autoswap.

Only one copy of `autoswap run` works at a time; a second one says so and
exits.

**Limits, honestly:**

* It cannot add computing power or stop heat physics; chips already protect
  themselves at their limit. It decides who slows down first.
* If the one app you are using is heavier than the machine, that app will
  still lag.
* Linux without efficiency cores: eco changes priority, not clock speed; the
  energy saving there comes from the heat cap and freeze.
* Linux on GNOME or KDE Wayland: autoswap cannot see the app in front, so power
  mode stays off there (see the Linux section).
* Windows: built and type-checked, not yet run on a real Windows PC.

**What has been tested, and where:**

* macOS 26 on an Intel MacBook Pro: eco on real apps and on test loads,
  restore on Ctrl+C and after `kill -9`, children started by a slowed app,
  the single-copy lock, `power`, `status`, `check`, `run.sh`.
* Ubuntu 24.04 in a virtual machine (X11 with Xvfb and openbox): eco through
  process priority, freeze through an app scope, switching to a slowed app
  (full speed within 0.4 s), restore on Ctrl+C and after `kill -9`, the
  `run.sh` permission flow.
* Not tested yet: Windows at all; on Linux, sway and Hyprland, sound and
  camera detection (`pactl`), heat sensors and battery watts (the VM has
  none), and the `cpu.weight` path (the VM's app scopes had no CPU
  controller, so the priority fallback was used).

### Measure it yourself

`autoswap power` reads whole-machine watts (macOS: from the battery controller,
also on the charger; Windows and Linux: battery draw while on battery; Linux
CPU package watts with RAPL as root) and the heat level:

```bash
./build/autoswap power 60                    # 60 s, one reading a second
```

To compare, run the same workload twice, once with `autoswap run --no-eco`
and once with `autoswap run`, and measure each with `autoswap power 60`.

**Measured on one machine** (MacBook Pro 16" 2019, Intel Core i9-9980HK,
macOS 26.7, on the charger, already at "hot" thermal pressure), with 4
background CPU loads (`yes`) and 4 alternating rounds of 40 s each:

| Round | Eco off: machine | Eco off: background loads' CPU | Eco on: machine | Eco on: background loads' CPU |
| :-- | --: | --: | --: | --: |
| 1 | 44.2 W | 333% | 38.6 W | 82% |
| 2 | 73.8 W | 396% | 51.3 W | 100% |
| 3 | 46.9 W | 361% | 48.9 W | 102% |
| 4 | 73.2 W | 397% | 46.6 W | 103% |
| **Average** | **59.5 W** | **372%** | **46.4 W** | **97%** |

What this shows: eco cut the background loads' CPU time about 4× in every
round. The whole machine averaged 13 W less, but single rounds varied a lot
(the third round used 2 W *more* with eco), so treat the watt figure as rough.
The heat level stayed "hot" in both cases during these short rounds. Your
numbers will differ; measure your own workload as shown above.

## Profiles

Pick the one that matches what you are doing: `--profile gaming`, etc.

| Profile | Starts at | Stops at | Idle needed | Always protected |
| :-- | :-- | :-- | :-- | :-- |
| `daily` (default) | 85% | 75% | 30 s | — |
| `gaming` | 75% | 65% | 15 s | Discord, OBS, TeamSpeak |
| `coding` | 85% | 75% | 60 s | VS Code, Cursor, IntelliJ / PyCharm / CLion, Visual Studio, Xcode, clang/clangd, gcc, ld/lld, make/ninja/cmake, rustc/cargo/rust-analyzer, go/gopls, node, java, Docker, QEMU/WSL (`vmmem`), PostgreSQL, MySQL, Redis, MongoDB |
| `llm` | 80% | 70% | 30 s | Ollama, llama.cpp (`llama-server`, `llama-cli`), LM Studio, KoboldCpp, vLLM, Python |

Every setting can be overridden. For example, to protect your game and your
browser:

```bash
autoswap run --profile gaming --protect "eldenring,firefox"
autoswap run --profile coding --protect "Antigravity*"   # trailing * = any name that starts with it
```

---

## Build and run

The [one-command launcher](#quick-start-one-command) does all of this for you.
The steps below are for building and running by hand.

You need **clang** (C++17) and, optionally, **CMake**. There are no other
dependencies. Each OS section has two ways to build: with CMake (also builds
the tests) or with a single `clang++` command.

### Windows 10 / 11

**1. Install the tools** (PowerShell):

```powershell
winget install LLVM.LLVM
winget install Kitware.CMake
winget install Ninja-build.Ninja
winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
```

The Visual Studio Build Tools provide the Windows SDK libraries that clang links
against. Close and reopen the terminal afterwards. Then open **"Developer
PowerShell for VS 2022"** from the Start menu.

> Prefer MSYS2? In the **MSYS2 CLANG64** shell run
> `pacman -S --needed git mingw-w64-clang-x86_64-clang mingw-w64-clang-x86_64-cmake mingw-w64-clang-x86_64-ninja`
> and use the same commands below.

**2. Build:**

```powershell
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```powershell
clang++ -std=c++17 -O2 -Iinclude (Get-ChildItem src\*.cpp) src\platform\windows.cpp -lpsapi -luser32 -ladvapi32 -lpowrprof -lole32 -o autoswap.exe
```

**3. Put the pagefile on your NVMe drive.** Press `Win + R`, type `sysdm.cpl`,
then go to **Advanced → Performance Settings → Advanced → Virtual memory →
Change**. Select your NVMe drive and choose **System managed size**. To check it:
`Get-CimInstance Win32_PageFileUsage`.

**4. Run.** Use an **Administrator** terminal so it can also trim apps that run
as Administrator:

```powershell
.\build\autoswap.exe check                       # will it work here? what to fix
.\build\autoswap.exe status                      # RAM, pagefile, biggest apps
.\build\autoswap.exe run --profile gaming --dry-run   # show what it would do
.\build\autoswap.exe run --profile gaming        # start it; Ctrl+C stops
```

**Start automatically at login (optional; restarts it if it ever stops):**

```powershell
copy .\build\autoswap.exe C:\Tools\autoswap.exe
$action   = New-ScheduledTaskAction -Execute 'C:\Tools\autoswap.exe' -Argument 'run --profile daily'
$trigger  = New-ScheduledTaskTrigger -AtLogOn
$settings = New-ScheduledTaskSettingsSet -RestartCount 99 -RestartInterval (New-TimeSpan -Minutes 1) -ExecutionTimeLimit 0
Register-ScheduledTask -TaskName autoswap -Action $action -Trigger $trigger -Settings $settings -RunLevel Highest
```

**Desktop shortcut (optional):** Right-click on your desktop → **New → Shortcut** → browse to `C:\Tools\autoswap.exe` → add `--profile daily` → name it "autoswap". Right-click the shortcut → **Properties → Advanced** → check **"Run as administrator"**. Double-click it to start autoswap.

### Linux

Trimming needs **kernel 5.10 or newer** (check with `uname -r`). Older kernels
run in monitor-only mode.

**1. Install the tools:**

```bash
sudo apt install clang cmake ninja-build git        # Ubuntu / Debian / Mint
sudo dnf install clang cmake ninja-build git        # Fedora
sudo pacman -S clang cmake ninja git                # Arch / Manjaro
```

**2. Build:**

```bash
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```bash
clang++ -std=c++17 -O2 -Iinclude src/*.cpp src/platform/linux.cpp -ldl -o autoswap
```

**3. Make sure you have swap on your NVMe drive.** Without swap, trimmed memory
has nowhere to go. Check with `swapon --show`. If it lists nothing, create a
swap file on a filesystem on the NVMe drive:

```bash
sudo fallocate -l 16G /swapfile      # on btrfs use: sudo btrfs filesystem mkswapfile --size 16g /swapfile
sudo chmod 600 /swapfile
sudo mkswap /swapfile
sudo swapon /swapfile
echo '/swapfile none swap sw 0 0' | sudo tee -a /etc/fstab   # keep it after reboot
```

**4. Run.** Moving another app's memory, and undoing priority changes, need
the `CAP_SYS_NICE` capability. Give it to the program once (`run.sh` does this
for you); then autoswap runs as you and can see which app is in front:

```bash
sudo setcap cap_sys_nice,cap_sys_ptrace+ep ./build/autoswap   # again after each rebuild
./build/autoswap check                          # will it work here? what to fix
./build/autoswap status                         # RAM, swap, CPU users, biggest apps
./build/autoswap run --profile coding --dry-run # show what it would do
./build/autoswap run --profile coding           # start it; Ctrl+C stops
```

`sudo ./build/autoswap run` also works; it borrows your desktop's settings to
find the app in front.

On a shared machine, keep the `setcap` copy where only you can run it (for
example in your home folder): the capability lets whoever runs it raise their
own apps' priority.

**Which app is in front:** autoswap asks Hyprland or sway over their sockets,
or X11 (`_NET_ACTIVE_WINDOW`). GNOME and KDE on Wayland (Ubuntu's default)
offer no public way to ask, so there eco, boost and freeze stay off and
trimming relies on CPU activity; `check` says so. Log in to an "X11" session
to get them.

**Start automatically when you log in (optional; restarts it if it stops):**

```bash
sudo cp build/autoswap /usr/local/bin/
sudo setcap cap_sys_nice,cap_sys_ptrace+ep /usr/local/bin/autoswap
mkdir -p ~/.config/systemd/user
tee ~/.config/systemd/user/autoswap.service >/dev/null <<'EOF'
[Unit]
Description=autoswap: keep the app in use fast (RAM, CPU and heat)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
ExecStart=/usr/local/bin/autoswap run --profile daily
Restart=on-failure

[Install]
WantedBy=graphical-session.target
EOF
systemctl --user daemon-reload
systemctl --user enable --now autoswap
journalctl --user -u autoswap -f      # watch what it does
```

On sway or Hyprland, also add `exec systemctl --user import-environment
SWAYSOCK HYPRLAND_INSTANCE_SIGNATURE WAYLAND_DISPLAY DISPLAY` to your config so
the service can see the app in front.

**Desktop icon (optional):** Run the installer script to put an `autoswap`
icon on your desktop and in your app menu:

```bash
./packaging/linux/install-desktop.sh
```

This creates `~/Desktop/autoswap.desktop` — double-click it to start autoswap
in a terminal window. To uninstall, delete
`~/Desktop/autoswap.desktop` and
`~/.local/share/applications/autoswap.desktop`.

### macOS

**1. Install the tools:**

```bash
xcode-select --install          # Apple clang
brew install cmake ninja        # optional, only for the CMake build
```

**2. Build:**

```bash
git clone https://github.com/RahulGowda19/kv-offload-nvme.git
cd kv-offload-nvme
cmake -S . -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

Without CMake, use one command:

```bash
clang++ -std=c++17 -O2 -Iinclude src/*.cpp src/platform/macos.cpp -framework CoreFoundation -framework CoreGraphics -framework IOKit -framework CoreAudio -o autoswap
```

**3. Run:**

```bash
./build/autoswap check           # what this Mac is and which features work
./build/autoswap status          # RAM, swap, CPU users and the biggest apps
./build/autoswap power 60        # whole-machine watts and heat for 60 s
./build/autoswap run             # eco and heat guard; Ctrl+C stops
```

macOS keeps swap on the internal SSD (NVMe on every recent Mac) and manages it
by itself, so there is nothing to set up. Trimming is not available on macOS;
power and heat mode is.

**Start automatically when you log in (optional; restarts it if it stops):**

```bash
sudo cp build/autoswap /usr/local/bin/
tee ~/Library/LaunchAgents/local.autoswap.plist >/dev/null <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>local.autoswap</string>
  <key>ProgramArguments</key>
  <array><string>/usr/local/bin/autoswap</string><string>run</string><string>--profile</string><string>daily</string></array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
</dict></plist>
EOF
launchctl load ~/Library/LaunchAgents/local.autoswap.plist
```

**Desktop icon (optional):** Open **Automator** → create a new **Application** → add a **Run Shell Script** action with:

```bash
/usr/local/bin/autoswap run --profile daily
```

Save it as "autoswap.app" to your Desktop. Double-click it to start autoswap.

---

## Installers

You can build installers so other people can install autoswap like a normal app:

```bash
cmake --build build --target package
```

This produces:

| Platform | Installer file | Location |
|----------|---------------|----------|
| Linux | `autoswap-0.1.0.deb` | `build/` |
| Linux | `autoswap-0.1.0.tar.gz` | `build/` |
| Windows | `autoswap-0.1.0-setup.exe` (needs NSIS) | `build/` |
| macOS | `autoswap-0.1.0.dmg` / `.pkg` | `build/` |

**Linux (Debian/Ubuntu/Mint):**

```bash
sudo apt install ./build/autoswap-0.1.0.deb
autoswap check
```

The DEB installer copies `autoswap` to `/usr/bin/`, grants it `CAP_SYS_NICE`
so it can trim other apps, and optionally installs a systemd user service for
auto-start at login.

**Windows:** Build on Windows with NSIS installed:

```powershell
winget install NSIS
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++
cmake --build build --target package
```

This produces `build\autoswap-0.1.0-setup.exe` — a standard Windows installer
that puts `autoswap.exe` in `C:\Program Files\autoswap\` and adds a Start menu
entry.

**macOS:** Build on a Mac:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target package
```

This produces `build/autoswap-0.1.0.dmg` — drag `autoswap` into `/Applications`
to install.

---

## Commands and options

```text
autoswap check  [options]     check this machine: will autoswap work here?
autoswap status [options]     show RAM, swap, CPU users and what could be trimmed
autoswap run    [options]     keep watching and act when needed (Ctrl+C stops)
autoswap trim <pid>           push one process to swap now
autoswap power [SECONDS]      measure watts and heat (default 30 s)
autoswap reset                put every app autoswap slowed or froze back to normal
autoswap help | version

--profile NAME        daily (default), gaming, coding, llm
--high PCT            start trimming when RAM use reaches PCT
--low PCT             stop trimming when RAM use drops to PCT
--interval SEC        seconds between checks
--idle SEC            an app must be idle this long before it is trimmed
--cooldown SEC        wait this long before trimming the same app again
--max-per-cycle N     trim at most N apps per check
--min-rss MB          ignore apps using less than MB of RAM (default 50)
--protect a,b,c       never slow, freeze or trim these apps (adds to the profile's list; "name*" matches a prefix)
--no-eco              do not slow background apps
--no-boost            do not raise the app in use
--freeze              pause apps idle in the background (off by default)
--freeze-after SEC    idle this long before freezing (default 600)
--always              act even when the machine is calm (for testing and measuring)
--dry-run             only print what would be trimmed or slowed
-v, --verbose         print RAM use on every check
```

What `run` prints when it trims (example):

```text
[21:04:11] RAM at 88%: freeing about 2.0 GB from idle apps
[21:04:11] trimmed chrome.exe (pid 9120): 1.3 GB moved out of RAM
[21:04:11] trimmed Teams.exe (pid 4412): 610 MB moved out of RAM
[21:04:15] RAM back to 74%: idle
```

## Good to know

* **It is not extra RAM.** Swap on NVMe is far slower than RAM. `autoswap`
  decides *what* goes to swap (idle apps, not the one you use), so the slowdown
  lands where you won't notice it.
* **Switching back to a trimmed app** takes a moment while its memory loads
  back from the SSD.
* **SSD writes:** trimming writes to the SSD only when RAM is actually tight,
  and only for idle apps; the rest of the time `autoswap` writes nothing.
* **Swap is required** on Windows and Linux. With no swap or pagefile,
  `autoswap status` and `run` print a warning.

## Project layout

```text
include/autoswap/   headers: types, config, policy, engine, platform interface
src/policy.cpp      which apps to trim (pure logic, fully unit-tested)
src/engine.cpp      one check: read memory -> learn idle times -> trim
src/gate.cpp        resource gate and heat levels: when power mode acts
src/group.cpp       the app in front and its helper processes
src/power.cpp       who may be slowed: verdicts, busy apps (sound, camera, downloads)
src/power_manager.cpp  eco, boost, heat guard and freeze, and undoing them
src/state.cpp       crash safety: every change saved, restored by the guard or `reset`
src/linux_parse.cpp, src/win_parse.cpp   pure parsers for the OS backends
src/config.cpp      command line and profiles
src/sysinfo.cpp     `check`: rules that decide READY / NOT READY / MONITOR ONLY
src/main.cpp        check / status / run / trim / power / reset commands
src/platform/       windows.cpp, linux.cpp, macos.cpp (each builds only on its OS)
tests/              unit tests + a smoke test against the real OS
run.sh              one-command launcher for Linux and macOS
run.cmd, run.ps1    one-command launcher for Windows
```

## License

MIT License
