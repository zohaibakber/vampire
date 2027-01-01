# Vampire

Wayland desktop for Arch Linux, written in [Blood](https://github.com/anomalyco/blood). Early prototype. Back up files before using the file manager.

```sh
sudo pacman -S --needed clang git make pkgconf wayland wayland-protocols sdl3 sdl3_ttf \
  libxkbcommon libxcb libinput systemd-libs pam fontconfig libpulse libdrm mesa \
  libglvnd libjpeg-turbo libwebp noto-fonts foot
blood toolchain install 0.0.30
make
make check
./vampire
```

In a window, power actions are simulated and the lock has no password. File operations and device controls are real.

Everything has a key. `Alt+Space` opens the launcher (`Super+Space` in a session of its own), `Alt+J` or `Alt+Tab` moves between windows, `Alt+E` opens Files and `Alt+I` Settings. In Files, Settings and the launcher, just type. `Ctrl+K` lists what you can do. The bar opens the same things with the pointer: press a window's name to fill the screen with it.

The brightness and volume keys work, and the battery icon opens both with sliders and what the battery reports. A computer without a backlight control is told so in Settings under Displays.

Set `[apps] launcher = "switchblade"` to use Switchblade in place of the built-in launcher, or `[panel] reduce_motion = true` to turn animation off. [docs/DESIGN.md](docs/DESIGN.md) says how Vampire looks and why, and [AGENTS.md](AGENTS.md) how it stays fast.

Dark or light mode, the accent colour and reduced motion apply to other apps as they change. Vampire publishes them through `xdg-desktop-portal`, and dark or light mode also through XSETTINGS for X11 apps. Switch with Settings, `vampire.toml`, the launcher's "Toggle dark/light" or `vampire ctl appearance dark|light|toggle`. Each app decides what it follows.

Edit `~/.config/vampire/vampire.toml` and validate with `./vampire check`. See [defaults](packaging/vampire.toml).

## Session

Install `greetd`, then run `sudo packaging/install.sh` to add Vampire to your login screen. Adding `--enable` replaces the login screen on the next boot.

To recover from a failed login screen, press Ctrl+Alt+F2, log in, run `sudo /usr/lib/vampire/rollback` and reboot.
