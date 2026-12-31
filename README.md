# Vampire

Wayland desktop for Arch Linux, written in [Blood](https://github.com/anomalyco/blood). Early prototype. Back up files before using the file manager.

```sh
sudo pacman -S --needed clang git make pkgconf wayland wayland-protocols sdl3 sdl3_ttf \
  libxkbcommon libxcb libinput systemd-libs pam fontconfig libpulse libdrm mesa \
  libglvnd libjpeg-turbo libwebp noto-fonts foot
blood toolchain install 0.0.28
make
make check
./vampire
```

In a window, power actions are simulated and the lock has no password. File operations and device controls are real.

The top bar keeps minimal icon controls for search, workspaces, the focused window (maximize, close and title), network, sound, notifications, Bluetooth and power. The built-in app launcher is the default. Press `Alt+Space` or `F2` (`Super+Space` standalone) for apps, `Alt+Tab` or `Alt+J` to cycle focus and `Alt+I` for settings. Set `[apps] launcher = "switchblade"` to use Switchblade instead, or `[panel] reduce_motion = true` to disable overlay transitions.

Dark or light mode, the accent colour and reduced motion apply to other apps as they change. Vampire publishes them through `xdg-desktop-portal`, and dark or light mode also through XSETTINGS for X11 apps. Switch with Settings, `vampire.toml`, the launcher's "Toggle dark/light" or `vampire ctl appearance dark|light|toggle`. Each app decides what it follows.

Edit `~/.config/vampire/vampire.toml` and validate with `./vampire check`. See [defaults](packaging/vampire.toml).

## Session

Install `greetd`, then run `sudo packaging/install.sh` to add Vampire to your login screen. Adding `--enable` replaces the login screen on the next boot.

To recover from a failed login screen, press Ctrl+Alt+F2, log in, run `sudo /usr/lib/vampire/rollback` and reboot.
