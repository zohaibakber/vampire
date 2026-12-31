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

In a window, power actions are simulated and the lock has no password. File operations and device controls are real. Press F2 for apps or Alt+I for settings.

Edit `~/.config/vampire/vampire.toml` and validate with `./vampire check`. See [defaults](packaging/vampire.toml).

## Session

Install `greetd`, then run `sudo packaging/install.sh` to add Vampire to your login screen. Adding `--enable` replaces the login screen on the next boot.

To recover from a failed login screen, press Ctrl+Alt+F2, log in, run `sudo /usr/lib/vampire/rollback` and reboot.
