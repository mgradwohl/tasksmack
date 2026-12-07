# FAQ & Troubleshooting

---

## "Illegal instruction" error on launch

**Cause:** You built TaskSmack yourself with the `optimized`, `pgo-use` or `pgo-baseline` preset (or their `win-` twins), which target the x86-64-v3 microarchitecture (AVX2). Intel processors before Haswell (2013) and AMD processors before Excavator (2015) do not support these instructions. The packages published on the [releases page](https://github.com/mgradwohl/tasksmack/releases/latest) use the `release`/`win-release` preset instead (default compiler optimizations, no AVX2 requirement), so this should not happen with an official download — if it does, please [file a bug](https://github.com/mgradwohl/tasksmack/issues/new).

**Fix:** Rebuild with a preset that doesn't require AVX2:

```bash
cmake --preset release-compatible      # Linux, x86-64-v2: needs SSSE3, SSE4.1/4.2 and POPCNT
cmake --preset win-release-compatible  # Windows, x86-64-v2: needs SSSE3, SSE4.1/4.2 and POPCNT
cmake --preset release                 # Linux, baseline x86-64: runs on any x86-64 CPU
cmake --preset win-release             # Windows, baseline x86-64: runs on any x86-64 CPU
```

The `release-compatible` presets need an x86-64-v2 CPU: Intel Nehalem (first-generation Core i3/i5/i7) or later, or AMD Bulldozer (FX) or later, or a Jaguar-based chip. Older CPUs, including Intel Core 2 and AMD Athlon II / Phenom II, lack some of those instructions and crash the same way on a `release-compatible` build; use the plain `release` / `win-release` preset there. If a `release-compatible` build is the one that crashes, switch to the plain preset too.

---

## How do I check that a download is genuine?

From v0.10.0, every release file (the `.deb`, `.tar.gz`, `.zip` and Windows installer for each architecture, the Windows build-inputs manifests and the source SBOM) can be checked against TaskSmack's release workflow in either of two ways. Releases from v0.9.1 carry a GitHub build-provenance attestation for each file; with the [GitHub CLI](https://cli.github.com/) installed and signed in, run:

```bash
gh attestation verify <asset> --repo mgradwohl/tasksmack
```

From v0.10.0, every release also has a `SHA256SUMS` listing each file's SHA-256, signed with Sigstore in `SHA256SUMS.bundle`. v0.9.0 and v0.9.1 have a `<asset>.bundle` beside each file instead, and no `SHA256SUMS`; releases before v0.9.0 aren't signed. Download both next to your files, then check them with [cosign](https://github.com/sigstore/cosign), which needs no GitHub account:

```bash
cosign verify-blob \
  --bundle SHA256SUMS.bundle \
  --certificate-identity-regexp '^https://github\.com/mgradwohl/tasksmack/\.github/workflows/release\.yml@refs/tags/.+$' \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com \
  SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
```

If either check fails, don't use the file. See the user guide's [Verifying a Release](user-guide.md#verifying-a-release) for what each check proves and what to do next.

---

## "Process I/O, FDs or network show N/A" on Linux

**Cause:** Per-process I/O counters come from `/proc/[pid]/io`, and FD counts from `/proc/[pid]/fd`, which are readable only by the process owner or root. Network rates are attributed to a process through its `/proc/[pid]/fd` too. For other users' processes these values show as a dimmed **—** in the Processes table and N/A in Process Details (not 0), and the system FD and network totals leave them out.

**Fix (option 1 — start TaskSmack as administrator):** choose **TaskSmack (Administrator)** in your applications menu (the `.deb` installs it; so does an `.rpm` you build yourself with `rpmbuild`, since none is published), which starts TaskSmack as root through `pkexec` after one administrator's password, or run it with `sudo` (from the extracted `.tar.gz`, `sudo ./bin/TaskSmack`):

```bash
sudo ./bin/TaskSmack
```

Run this way, links, **Open folder**, and Settings' **Edit Config File** and **Open Themes Folder** still open as you, in your desktop session: TaskSmack starts the browser or file manager as the user sudo (or pkexec) names, not as root. A folder only root can open, such as root's own dump folder (`TaskSmack-dumps` in root's home), isn't handed to your file manager, which couldn't open it: the dump's result names it, with **Copy**, for you to open as root (#4765).

**Fix (option 2 — grant capabilities):**

```bash
sudo setcap cap_dac_read_search,cap_sys_ptrace,cap_kill,cap_sys_nice+ep /path/to/TaskSmack
```

Each value needs a different kernel check, so one capability alone doesn't restore all of them:

| Value | Kernel check for another user's process | Capability needed |
|-------|------------------------------------------|-------------------|
| FD count | Listing `/proc/[pid]/fd` (a directory only its owner can read) | `CAP_DAC_READ_SEARCH` |
| I/O | Opening `/proc/[pid]/io` (owner-only) **and** ptrace read access to the process | `CAP_DAC_READ_SEARCH` + `CAP_SYS_PTRACE` |
| Network | Reading the `/proc/[pid]/fd/*` links, which needs ptrace read access to the process | `CAP_DAC_READ_SEARCH` + `CAP_SYS_PTRACE` |
| End, suspend or resume another user's process | Sending it a signal | `CAP_KILL` |
| Raise a priority (nice below 0, the Realtime I/O class, a real-time FIFO or RR scheduling policy past your `RLIMIT_RTPRIO`, leaving the Idle scheduling policy); another user's priority, CPU affinity or scheduling policy | `setpriority`, `ioprio_set`, `sched_setaffinity`, `sched_setscheduler` | `CAP_SYS_NICE` |

Run with these capabilities, TaskSmack ignores the loader and GTK module variables in its environment, never loads libdecor, so no GTK runs inside it, and turns off Mesa's shader disk cache. GTK loads the modules your environment and your GTK settings (`gtk-modules=`) name, and llvmpipe runs the machine code it finds in the cache under your home; either would get these capabilities (#4254, #4285). On Wayland it draws its own title bar.

Your settings stay your own in such a session (#4802). `config.toml` and your themes come from your home's `.config/tasksmack`, by your passwd entry, or from `XDG_CONFIG_HOME` only when it's inside your home. TaskSmack opens them with your own file permissions, not the capabilities, so neither a variable nor a symlink can point it at another user's settings.

With these capabilities the window also reads **TaskSmack (Administrator)**, as it can see and act on every process, but services and other systemd actions still need root: systemd decides them by user, not capability, so they say so, and the status bar's **Administrator** chip's tooltip says it too (#4766). With `CAP_DAC_READ_SEARCH` alone, only FD counts come back. The last two only matter for acting on processes: without them those actions are refused, and the startup notice's **What does Administrator add?** table lists them. `CAP_SYS_PTRACE` lets TaskSmack inspect any process on the system, and `CAP_KILL` lets it end any process, so grant them only if you are comfortable with that; running as root (with its normal capabilities) is the alternative, but root alone isn't enough in a container or hardened service that drops capabilities — allow them there. Re-apply the capabilities after each update.

**Standard or Administrator:** on Linux a session is one or the other for its whole life (#3580). Started normally, TaskSmack is Standard and never asks for a password after it starts; the startup note says so, and how to start an Administrator session. Started as root (option 1), it is Administrator: the window title (and the taskbar entry) reads **TaskSmack (Administrator)**, and the status bar shows **Administrator** with a shield. **What does Administrator add?** lists what each session gets. **Don't show this again** hides the note; the status bar's **Standard** chip shows it again.

On Windows, see [Acting as an administrator on Windows](#acting-as-an-administrator-on-windows).

If `/proc` is mounted with `hidepid` (`noaccess`/`1`, `invisible`/`2` or `ptraceable`), other users' processes aren't listed: `noaccess` still shows their PIDs to `ls /proc` but refuses everything else about them. The notice says so. Membership of the mount's `gid=` group, or `CAP_SYS_PTRACE`, shows them. So does starting TaskSmack as administrator, which hidepid hides nothing from.

> On Windows, I/O counters and handle counts are always available — they come from the bulk `SystemProcessInformation` snapshot, so no elevated privileges are needed. Network rates need administrator rights; without them every process's network rates read N/A (see *Why are per-process network rates missing?* below).

---

## Acting as an administrator on Windows

To see and act on everything, choose **Restart as administrator...** in the notice TaskSmack shows at startup, or
in the one the status bar's **Standard** chip opens: TaskSmack restarts elevated after Windows' UAC prompt, with
your settings, and nothing is limited in that session. It always starts as Standard again next time.

Without restarting, TaskSmack itself never runs elevated for this. An action Windows refuses for want of rights, such as
ending, suspending, re-prioritizing or re-pinning an elevated or another account's process, offers **Retry as
administrator** beside its error. If your account is an administrator, Process Details' **Modules**,
**Open files**, **Connections** and **Memory map** sections also offer **Read as administrator** when such a
process refuses to be read. Either button starts `TaskSmackHelper.exe`, TaskSmack's administrator helper,
through Windows' own UAC prompt, in front of TaskSmack's window:

- **If your account is an administrator,** the prompt asks you to approve. For a few minutes afterwards,
  refused actions and reads are retried through the helper without asking again. The helper exits when
  TaskSmack does, or after 5 minutes without an action.
- **If your account is a standard user,** only **Retry as administrator** is offered. The prompt asks for
  an administrator's name and password, and the helper then runs as that administrator. It does that one
  action and exits, so the next one asks again. It wouldn't read another account's process for you,
  which is why no **Read as administrator** is offered.
- **With Windows 11's Administrator Protection on,** every elevation runs as a separate,
  system-managed administrator account, never as you. So even an administrator gets the standard user's
  session: one action per prompt, and reads of your own processes only. **Read as administrator** is
  still offered once, since only the helper can tell for sure: the first read then says "Administrator
  Protection runs the administrator helper as a separate administrator account, never as yours, so it
  can't read other users' processes for you", and the button isn't offered again until TaskSmack is
  restarted.
- **If an administrator's prompt asks for a password and is answered with another administrator's
  account,** the same happens to that helper: its first read says "The administrator account that
  approved the prompt isn't yours", and **Read as administrator** isn't offered again until another
  prompt, such as one for **Retry as administrator**, starts a new helper. That prompt is answered
  afresh: answered with your own account, the button is back.

The prompt is waited for two minutes. If it isn't answered by then, the action fails with "the
administrator's consent wasn't given in time", and consent given after that isn't acted on: the helper it
starts exits at once, and the action has to be chosen again. Windows doesn't let TaskSmack take the
prompt down, so until it is answered a retry says the prompt is still up.

Nothing else runs with elevated rights. The helper never ends a critical system process (one whose end
would stop Windows), and it acts only on the process you chose, checked by its start time as well as
its PID.

**Where TaskSmack must be installed.** The helper works only for a TaskSmack installed where only an
administrator can change it, such as `C:\Program Files\TaskSmack`, where the installer
(`TaskSmack-<version>-win64.exe` or `-windows-arm64.exe`, from v0.9.1) puts it. That covers `TaskSmack.exe`,
`TaskSmackHelper.exe`, their folder, and every folder above it. If your account could replace either
file or move the folder, any program you run could put itself in TaskSmack's place, and the helper's
signed UAC prompt would then hand it administrator rights. So a portable copy unpacked from the `.zip`
into your Downloads, Desktop or another folder you own, or an install under your user profile, can't use
the helper: TaskSmack then doesn't offer the buttons. In their place, a refused action or read offers
**Restart as administrator...**, which opens the Standard notice and its own **Restart as administrator...**:
the whole of TaskSmack restarts elevated, which doesn't need the helper. Every refusal offers it: Process
Details' actions, reads, Priority and I/O priority, and thread actions; the Processes toolbar; **Close
connection**; the session actions under Processes › Group: User; the Services tab; Find handles; and System Information. Everything else works as before.

The helper ships only in the Authenticode-signed installers and `.zip`s, x64 and ARM64, from v0.9.1
([#2302](https://github.com/mgradwohl/tasksmack/issues/2302)), so that its UAC prompt names TaskSmack's
publisher, **Matt Gradwohl**. No earlier release includes it, nor does any unsigned build; without
it, TaskSmack offers neither button, and a refusal offers **Restart as administrator...** instead. If
TaskSmack is already running as administrator, it needs no helper and offers neither.

**Links and folders from an elevated TaskSmack.** Restarted as administrator, TaskSmack still opens links
(About, Help, **Search online**, the update notice) and folders and files (a dump's **Open folder**,
Settings' **Edit Config File** and **Open Themes Folder**, **Open file location**) as you: it asks Explorer to open them, so the
browser, editor or Explorer window isn't elevated. When Explorer isn't running or can't open it,
TaskSmack never opens it as administrator instead; it shows the link or path, with a **Copy** button,
for you to open.

---

## GPU section doesn't appear

**Cause:** No available backend discovered a usable GPU. TaskSmack combines operating-system APIs with optional vendor libraries (see the user guide's [GPU Monitoring](user-guide.md#gpu-monitoring) table) and hides GPU sections when none can provide data.

**Checklist:**

1. Confirm the driver is installed: run `nvidia-smi` for NVIDIA, or `rocm-smi` for AMD on Linux with ROCm. On Linux an AMD GPU needs only the `amdgpu` kernel driver: without ROCm SMI, TaskSmack reads it from sysfs (`/sys/class/drm/card*/device`).
2. For NVML or ROCm, check that the shared library is discoverable through the normal loader path. For AMD, ROCm SMI is optional, and the runtime package is enough: TaskSmack loads `librocm_smi64.so.7`, `.so.6`, `.so.5` or `.so.1` (Ubuntu's and Debian's `librocm-smi64-1`), the unversioned `librocm_smi64.so`, or `/opt/rocm/lib/librocm_smi64.so`, and its log names the one it loaded.
3. Restart TaskSmack after installing the driver.

---

## Load average is missing on Windows

**This is expected.** Load average is a Unix-specific metric derived from the kernel's run-queue length. Windows has no equivalent and does not expose this value. The load average row is hidden automatically on Windows.

---

## How are a process's GPU% and GPU memory counted?

They are counted the way the GPU tab counts each GPU, so the two can be compared:

- **GPU %** is the process's utilization of the busiest GPU it uses, from 0 to 100 %. It is not summed across GPUs, so it never goes past 100 %.
- **GPU Mem** counts, on each GPU, the memory the GPU tab reports as used there: dedicated memory (VRAM) on a discrete GPU, shared system memory on an integrated GPU on Windows, even while the process uses none of it. It is added up across the GPUs the process uses, so it is never more than those GPUs show in use. Process Details also lists the dedicated and shared amounts separately when the process has shared GPU memory, which Windows reports and Linux does not.

---

## Text is small under WSL

WSLg tells Linux apps that every display is at 100% scale, whatever Windows uses, so TaskSmack, like every Linux app under WSLg, draws at 100% while Windows draws at 150% or 175%. Set **Interface scale** in **Settings** (Appearance) to the scale Windows uses (**Windows Settings > Display > Scale**). TaskSmack then draws text and controls at that size, sharply, instead of at what WSLg reports. Under WSL, Settings says so beside the setting while it's on **Auto** (#3376).

WSLg can also scale every Linux window itself: `WESTON_RDP_FRACTIONAL_HI_DPI_SCALING=true` in the `[system-distro-env]` section of `%USERPROFILE%\.wslgconfig`, then `wsl --shutdown`. That fixes every Linux app at once, but the text is bitmap-scaled and looks soft, so leave TaskSmack's Interface scale on Auto if you use it.

## Where do I put custom themes?

In the `themes` folder of TaskSmack's config directory: `%APPDATA%\TaskSmack\themes\` on Windows, `$XDG_CONFIG_HOME/tasksmack/themes/` (usually `~/.config/tasksmack/themes/`) on Linux. Settings' (F2) **Open Themes Folder** opens it. Restart TaskSmack and the theme appears in the **Theme** list in Settings. See the user guide's [Themes and Configuration](user-guide.md#themes-and-configuration) for the steps, and the [theme reference](https://github.com/mgradwohl/tasksmack/blob/main/assets/themes/README.md) for every key.

---

## How are per-process network rates measured?

Per-process network rates (`sent bytes/s`, `received bytes/s`) are the bytes transferred between two readings of the process's network counters, divided by the time between those readings. They rise while a transfer runs and fall back to zero when it stops.

On Linux the counters come from a socket statistics cache that is refreshed every `socket_stats_cache_ttl_ms` (500 ms by default), which can span several refreshes. Refreshes that reuse a cached reading keep showing the last rate, so a rate can take up to one cache lifetime to change after a transfer starts or stops. On Windows the counters are read every refresh.

By default only TCP traffic is counted. The kernel (Linux) and TCP EStats (Windows) report byte counts per TCP connection, but not for UDP sockets. QUIC/HTTP3, WebRTC video calls, games, and DNS are therefore not attributed to any process. Turning on **Count UDP traffic per process** in Settings adds UDP: on Windows, running TaskSmack as administrator, from the kernel's network events, and on Linux, in an Administrator session, from an eBPF counter TaskSmack loads (see the user guide's "Counting UDP on Windows" and "Counting UDP on Linux"). System-wide and per-interface rates come from the interface counters and include all traffic.

Each connection's own growth between two readings is credited to the process that owns it, so a connection closing doesn't erase the traffic on the others. A few bytes go uncounted:

- On Linux, the socket-to-process map is rebuilt every 3 seconds, and early (at most once a second) when a connection appears that it doesn't know, so a new connection is normally attributed in the reading it first appears in. When the early rebuild is held back, the bytes the connection moved up to that first reading are not counted; what it moves after that is credited to its process once it is attributed, as long as that happens within 8 seconds (`UNATTRIBUTED_SOCKET_HOLD_MS`: the 3-second map lifetime plus the 5-second longest refresh interval) of the connection first being seen. A connection that stays unattributed longer than that, such as one owned by a process TaskSmack can't read, stops holding: what it moved until then is dropped. If it is attributed later, the growth since the reading just before is counted, as for any connection; only when the attributing reading is itself the first one past the 8 seconds (after a suspend, say) is that interval dropped too, since it can't be split at the deadline. A connection that opens and closes before it is attributed is not counted.
- Bytes sent between a connection's last reading and its close are not counted.

On Linux, a socket shared by several processes, for example one inherited across `fork()`, is counted for the lowest PID.

---

## Why doesn't the network Total match the sum of the interfaces?

The Total counts hardware interfaces only. On Linux these are network cards, Wi-Fi, USB adapters, and Hyper-V or virtio NICs; bridges, `veth` pairs, VPN tunnels, VLANs, and bonds are left out. On Windows they are the adapters Windows reports as hardware; VPN adapters, Hyper-V and WSL `vEthernet` adapters, WAN Miniports, and tunnels such as Teredo are left out. Those interfaces carry traffic that also crosses a hardware interface, so counting them as well would double it. They are still listed and selectable on their own. When no hardware interface exists, as inside a container, every interface counts.

For a few seconds after a burst the chart's **Sent** and **Received** figures can also read higher than the Interface Status table below it, even with one interface. The figures beside a chart ease toward each new sample, as every live value beside a chart does (`[ui] chart_smooth_factor`, in the user guide's [Advanced settings](user-guide.md#advanced-settings-configtoml-only)), while the table shows each sample as it was read. They agree again once the rate settles.

---

## Why are per-process network rates missing?

Per-process network rates read **—** in the table (N/A in Process Details) when the platform cannot attribute traffic.

- **Linux:** requires Linux 4.2 or later with Netlink `INET_DIAG` support. A process in another network namespace than TaskSmack's (inside a container, say) reads N/A, since TaskSmack sees only its own namespace's sockets.
- **Windows:** TCP EStats collection requires administrator privileges.

System-wide and per-interface throughput should still appear.

---

## Why does the FPS in the status bar change?

TaskSmack only draws as many frames as the screen needs. The FPS readout, in the bottom-right corner of the status bar while the Render Metrics overlay is on (**Ctrl+Shift+M**), shows the rate it is drawing at, averaged over half a second:

- **Nothing moving, about 2 FPS or a little more:** on a tab with no chart or bar moving, such as Processes, TaskSmack draws a frame when new data arrives (each sample, at the refresh interval you set) and otherwise twice a second. A blinking text cursor, a tooltip and a progress bar get the frames they need.
- **Idle, about 20 FPS or less:** nothing on screen moves faster than that rate draws smoothly. With the default 300-second history, the charts scroll only a few pixels a second, and the small moves of the now-bars and chart scales on an idle machine ease at this rate too.
- **Brief bursts, up to about 60 FPS:** a new sample changed a value a lot, so a now-bar or a chart's scale moves quickly while it eases to it, or a chart with a short history window scrolls quickly.
- **Moving the mouse or typing:** frames are capped at about 60 FPS. The cap is a whole number of display refreshes, never slower than 60 on a display refreshing at 60 Hz or faster, for example 60 at 60 or 120 Hz, 75 at 75 Hz, 72 at 144 Hz and 82.5 at 165 Hz, so motion stays even with vsync. A slower display caps at its own refresh rate (30 FPS on a 30 Hz display).
- **Minimized:** no frames at all; TaskSmack draws again as soon as the window is restored. (On native Wayland, where the desktop doesn't say when a minimize ends, about 5 FPS instead.) A window fully covered by other windows stops drawing too, only where the desktop reports it: on Wayland. X11 and Windows don't report an ordinarily covered window, so there it keeps its normal rate. On Windows, a window on another virtual desktop, behind the lock screen or a disconnected remote session, or on a display that has turned off stops drawing as well, and draws at its normal rate again as soon as you can see it. The data is still sampled at the refresh interval you set, whatever the frame rate.

The readout shows the real frame time, so a stalled machine that draws 6 frames a second shows about 6 FPS.

---

## Developer setup and `clangd` problems

Developer troubleshooting is maintained in the canonical [contributor guide](https://github.com/mgradwohl/tasksmack/blob/main/CONTRIBUTING.md), including prerequisite checks, LLVM setup, CMake presets, and `compile_commands.json`.
