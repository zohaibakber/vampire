# Vampire

An opinionated desktop environment for Arch Linux, built from scratch in [Blood](https://github.com/anomalyco/blood).

**Status** · Prototype. Vampire has its own compositor, panel, launcher, file manager, settings app, screenshots, notifications, sound, network and Bluetooth controls, lock screen and login screen. Run it as a window inside your current desktop, or install it as a session.

> **Early development.** Vampire has only been tested in virtual machines and nested windows, not in daily use. Keep a backup of anything you open with Files.

## Try it in a window

[package.blood](package.blood) pins the Blood compiler. Install the pinned version with `blood toolchain install 0.0.28`. This leaves your default compiler unchanged.

You also need Clang, Git, Make, pkgconf and these Arch packages: `wayland`, `wayland-protocols`, `sdl3`, `sdl3_ttf`, `libxkbcommon`, `libxcb`, `libinput`, `systemd-libs`, `pam`, `fontconfig`, `libpulse`, `libdrm`, `mesa`, `libglvnd`, `libjpeg-turbo`, `libwebp` and `noto-fonts`. Install a terminal too, such as `foot`.

```sh
make
./vampire
```

In a window, sleep, restart and shut down are simulated and the lock asks for no password. Your own desktop still guards the session. Network, Bluetooth, sound and brightness controls are real, and so is the file manager.

| Shortcut | Action |
| --- | --- |
| **F2** or **Mod+Space** | Apps |
| **F3** | Power |
| **Mod+Enter**, **Mod+E**, **Mod+I** | Terminal, Files, Settings |
| **Mod+N**, **Mod+B**, **Mod+A** | Network, Bluetooth, notifications |
| **Print** | Screenshot. Drag an area, click a window or press **Enter** for the whole screen |
| **Mod+C**, **Mod+M** | Calculator, system monitor |
| **Mod+J**, **Mod+F**, **Mod+Q** | Focus the next window, maximize, close |
| **Mod+1–9** | Switch workspace. With **Shift**, move the window there |
| **Mod+L** | Lock |

**Mod** is Super in a full session and Alt in a window.

## Install it as a session

```sh
make
sudo packaging/install.sh            # adds Vampire to your current login screen
sudo packaging/install.sh --enable   # also replaces the login screen, from the next boot
sudo packaging/install.sh --rollback # restores the previous login screen
```

The login screen runs under [greetd](https://sr.ht/~kennylevinsen/greetd/), which checks the password. The lock screen checks it through PAM. Vampire locks before the computer sleeps, so waking asks for a password.

Read `packaging/install.sh` before using `--enable`. It explains how to recover from a black screen.

## Make it yours

Press **Mod+I** for the settings app. It edits `~/.config/vampire/vampire.toml` and leaves your comments and everything else in the file as they are. You can also edit that file yourself. [vampire.toml](packaging/vampire.toml) lists every setting with its default: colours, font, wallpaper, workspaces, gaps, panel, keyboard, launcher, terminal, idle lock, startup commands and key bindings. Write only what you change. Saving the file applies it. `vampire check` reports mistakes, and a mistake costs only its own setting.

Key bindings, the launcher and scripts share one set of commands:

```toml
[keys]
"Mod+W" = "run firefox"
"Mod+Shift+L" = "sleep"
```

```sh
vampire ctl workspace 2    # from any terminal inside Vampire
```

### Displays

Plug a display in and it joins the desktop, to the right of the laptop's own. Each display shows its own workspace. Click a display or choose its workspace to move there. Unplugging one keeps its windows, and plugging it back brings its workspace back.

In **Settings → Displays**, drag displays into order, turn them off and on, and pick a resolution and refresh rate. A change goes back after 15 seconds unless you keep it. In the settings file, name a display as `vampire ctl displays` does:

```toml
[display.HDMI-A-1]
order = 1             # leftmost, and the primary display
mode = "2560x1440@144"

[display.eDP-1]
off = true            # ignored while it is the only display
```

### App scale

In **Settings → Appearance**, set **App scale** for all displays, or reset it to Auto. In `[theme]`, write `app_scale = 1.25` for 125%. Values from 1 to 4 apply live, rounded to the nearest 1/120. Auto follows the shell’s font size divided by 14, with a minimum of 1. The font size comes from the primary display unless you set `font_size` yourself.

Wayland apps can draw at the exact fractional scale. Integer-only apps draw at the next whole scale and Vampire reduces their buffers to fit. X11 apps keep physical pixel coordinates and get the corresponding `Xft.dpi`. Some read it only at startup.

### Launcher

Vampire uses [Switchblade](https://github.com/anomalyco/switchblade) when it is installed, and its own launcher otherwise. The package adds Vampire's commands to Switchblade. Set `launcher` under `[apps]` to `"builtin"` or to another command to change it.

### Input methods

Install `fcitx5` and your language engine (such as `fcitx5-chinese-addons` or `fcitx5-mozc`), and a font for the language, such as `noto-fonts-cjk`. In a full session, Vampire starts `fcitx5` automatically and sets `XMODIFIERS=@im=fcitx` for X11 apps; native Wayland apps (GTK4, Qt 6, SDL, terminals, Files and Settings) use `text-input-v3` without `GTK_IM_MODULE` or `QT_IM_MODULE`. To use another input method such as IBus, or when running in a window, add it to `autostart` under `[session]` in `vampire.toml`.

### Previews in Files

**Space** previews the selected file over the list. **Space**, **Escape** or a click beside the preview closes it, and the arrow keys move to the next file. With a filter typed, Space is part of the filter. PNG, BMP, JPEG and WebP pictures are shown whole, text files from the start (**Page Up**, **Page Down**, **Home**, **End** or the wheel scroll them), folders with a count, and anything else with its kind, size and date. Pictures also appear in their rows.

Only ordinary files are opened. Pictures over 40 megapixels (250 for JPEG) or 64 MB are not decoded. Files reads the thumbnail cache that file managers share (`~/.cache/thumbnails`), so other kinds of picture show when another program has made a thumbnail of them. It does not add to the cache.

### Drag and drop in Files

Drag the selection onto a folder, a place in the sidebar, the Trash or a part of the path bar. Resting on one opens it. A drag moves on the same drive and copies to another. **Shift** moves, **Ctrl** copies and **Escape** cancels. Files also drags to other apps, X11 ones included, and takes their drops, which it copies unless you hold **Shift**.

## Current limits

- Files running in an X11 desktop takes drops, but cannot drag out of its window. The built-in launcher does not use external input methods.
- Displays share one text size, taken from the primary display. They cannot mirror, overlap or be turned on their side.
- A touchscreen acts on the laptop's own display, or on the primary one.
- Rotated and flipped Wayland buffers are unsupported.
- X11 apps need `xorg-xwayland`. Copying to and from them handles plain text up to 8 MiB. Dragging to and from them carries any type, up to 8 MiB.
- Enterprise Wi-Fi (802.1X), hidden networks and VPNs need another tool, such as `nmcli`.
- The login screen supports accounts that need only a password.
- The idle lock is off by default. It waits while an app asks for the screen to stay on, as video players do.
- Files decodes PNG, BMP, JPEG and WebP pictures itself. It previews no PDF, audio, video or moving picture. A file rewritten in place gets a new thumbnail after **F5** or another change to its folder.
- Copies in Files keep permissions and dates, but not extended attributes or access lists.
- A drag in Files does not scroll the list: rest it on a folder, the sidebar or the path bar to get elsewhere. Drags out of the Trash only copy.

## Check the build

[GitHub Actions](https://github.com/zohaibakber/vampire/actions/workflows/build.yml) builds Vampire on Arch Linux x86-64 and runs `make check` on pushes and pull requests. Download `vampire-linux-x86_64.tar.gz` from a successful run and extract it with `tar -xzf vampire-linux-x86_64.tar.gz`. The executable uses the system libraries listed above.

- `make check` runs the type checker, tests and linter.
- `make smoke` runs real clients, a fake NetworkManager and BlueZ, a private sound server and a fake greetd against Vampire on private displays. It needs `xorg-server-xvfb`, `libxtst`, `xorg-xwininfo`, `imagemagick`, `python-dbus`, `python-gobject`, `pipewire-pulse` and `wireplumber`.
- `tools/vm/vm.py up` boots a throwaway virtual machine for testing login, sleep and power for real. With `VM_GPU=1` it draws on your graphics card, which testing fences, app buffers and the pointer's plane needs.
- `blood test --engine native --seeds 128` widens the randomized layout and focus tests.

## Read the implementation

| File | Contents |
| --- | --- |
| [layout](src/layout.blood), [desktop](src/desktop.blood) | Tiling, workspaces and focus |
| [input](src/input.blood) | Shortcuts, clicks and pointer grabs, as one `Action` type |
| [config](src/config.blood) | Settings, key bindings and the shared command language |
| [power](src/power.blood) | Overlay states and the rules for power actions |
| [auth](src/auth.blood) | Lock and login state, and the helper that checks passwords |
| [network](src/network.blood), [bluetooth](src/bluetooth.blood) | NetworkManager and BlueZ over D-Bus |
| [status](src/status.blood), [notify](src/notify.blood) | Volume, brightness, battery and notifications |
| [services](src/services.blood) | What the shell sees of all of them |
| [ui](src/ui.blood) | The toolkit behind Vampire's own apps |
| [files](src/files.blood), [files_drag](src/files_drag.blood), [files_ops](src/files_ops.blood), [files_trash](src/files_trash.blood), [files_names](src/files_names.blood), [files_peek](src/files_peek.blood), [files_preview](src/files_preview.blood), [files_thumbs](src/files_thumbs.blood) | The file manager, and everything it does to a disk |
| [settings](src/settings.blood), [toml_edit](src/toml_edit.blood) | The settings app, and careful edits to the settings file |
| [shot](src/shot.blood) | Screenshots |
| [apps](src/apps.blood) | Finding and searching installed apps |
| [shell](src/shell.blood), [wallpaper](src/wallpaper.blood) | Everything Vampire draws |
| [loop](src/loop.blood), [main](src/main.blood) | The event loop, and startup |
| [native](native) | C adapter for libwayland, SDL3, DRM sessions, D-Bus, sound and PAM |

Blood makes the policy decisions and C holds protocol state. The event loop sleeps until a client or the host has something to do. The separation follows [Hex’s Blood host boundary](https://github.com/anomalyco/hex/blob/blood/libs/hex_host/package.blood).

## Goal

Build the entire desktop, from the Wayland compositor that puts pixels on screen to the Sleep button in the panel. Learn Blood one visible behavior at a time.

[What Blood can take over](docs/blood-libraries.md) walks through four places to compare Vampire's code with the standard library and first-party packages.

## What Vampire owns

| Part | Responsibility |
| --- | --- |
| Compositor | Serve Wayland clients, manage surfaces and buffers, draw frames, handle input and drive displays. |
| Window manager | Decide where windows go, which one has focus and what happens when a window closes. |
| Desktop shell | Build the panel, launcher, notifications, settings and system controls. |
| Session | Start and stop the desktop, manage idle behavior, lock the screen and coordinate sleep and resume. |

All four are Vampire code. Build directly against the [Wayland protocols](https://wayland.freedesktop.org/docs/book/Protocol.html) and Linux interfaces, without a prebuilt compositor or compositor framework. Arch provides the kernel, drivers and system services.

## Planned desktop defaults

- The first window fills the workspace. The second splits it evenly. Dialogs float above their parent.
- The top panel shows workspaces, time and system controls. Press Super (F2 while nested) to search apps and actions.
- The panel and launcher share one set of power rules. Both explain why Sleep is unavailable.
- Lock before suspend. Resume to the lock screen. Ask before logging out, restarting or shutting down.

## First release

Choose **Vampire** at login on Arch. Launch two native Wayland apps, type into each, move one to another workspace, adjust the volume, sleep, resume, unlock and log out. Do it all without opening a terminal or editing a config file.

The [roadmap](docs/roadmap.md) starts in the terminal, moves to a test window inside your current desktop and ends with Vampire driving the display itself.
