# Vampire

Wayland desktop for Arch Linux, written in [Blood](https://github.com/anomalyco/blood). Early prototype.

```sh
sudo pacman -S --needed clang git make pkgconf wayland wayland-protocols sdl3 sdl3_ttf \
  libxkbcommon libxcb libinput systemd-libs pam fontconfig libpulse libdrm mesa \
  libglvnd libjpeg-turbo libwebp noto-fonts foot cairo librsvg curl freetype2 harfbuzz \
  hicolor-icon-theme libpng vulkan-icd-loader xdg-utils
blood toolchain install 0.0.30
make
make check
./vampire
```

`make` downloads [Switchblade 0.1.38](https://github.com/anomalyco/switchblade/releases/tag/v0.1.38) for Linux x86-64 and checks its SHA-256. Keep `switchblade` beside `vampire`. Install the Vulkan driver for your graphics card. The `vampire` package also registers Vampire commands in Switchblade.

In a window, power actions are simulated and the lock has no password. Device controls are real.

`Alt+Space`, `F2` or the mark on the bar opens Switchblade. `Alt+E` opens Search Files. `Alt+J` or `Alt+Tab` moves between windows and `Alt+I` opens Settings. In a standalone session use Super in place of Alt.

The brightness and volume keys work, and the battery icon opens both with sliders and what the battery reports. A computer without a backlight control is told so in Settings under Displays.

Set `[apps] launcher` to a custom command to change the launcher. The old `"builtin"` value now selects Switchblade. File search always uses Switchblade. Set `[panel] reduce_motion = true` to turn animation off. [docs/DESIGN.md](docs/DESIGN.md) says how Vampire looks and why, and [AGENTS.md](AGENTS.md) how it stays fast.

Dark or light mode, the accent colour and reduced motion apply to other apps as they change. Vampire publishes them through `xdg-desktop-portal`, and dark or light mode also through XSETTINGS for X11 apps. Switch with Settings, `vampire.toml`, Switchblade’s "Toggle dark or light" or `vampire ctl appearance dark|light|toggle`. Each app decides what it follows.

Edit `~/.config/vampire/vampire.toml` and validate with `./vampire check`. See [defaults](packaging/vampire.toml).

## Packages

Everything is installed by pacman. `packaging/` has one PKGBUILD for each part: `blood` and `switchblade` from their releases, `vampire`, and `vampire-system`, which names what the whole system needs and how it is set up. Build them in that order with `makepkg -si`. On an Arch system you already have, install `vampire` alone and pick it in your login screen.

## The system

`image/` describes a disk image that starts from a USB stick, for [mkosi](https://github.com/systemd/mkosi) 27. Put the built packages in `image/mkosi.packages/` and run `mkosi build` there. Computers need UEFI, with Secure Boot off.

Started from the stick, the computer runs Vampire itself and opens the installer. It asks where you are, which disk, and who you are, and writes nothing before its last button. Beside Windows it takes only space that is already free.

An installed system lives in numbered versions. An update works on a copy of the running one, so nothing changes under your hands, and the last three stay to go back to:

```sh
sudo vampire-system update      # make the next version, to start the next time
sudo vampire-system versions    # list them
sudo vampire-system back 4      # start an earlier one from now on
```

A version that does not come up is given up after a few tries, and the one before it starts.

`tools/vm` starts an image in QEMU with a service to run inside it, works the keyboard, and keeps what the machine shows and says. This starts the stick and asks it how it is:

```sh
cd tools/vm && blood run -- /tmp/vm report.service ../../image/mkosi.output/vampire.raw -- "wait=vm: over" shot=desktop off
```
