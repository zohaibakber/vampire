#!/usr/bin/env bash
# Install Vampire by hand. Build first with `make build`, as your own user.
#   sudo packaging/install.sh             install the files; change nothing at boot
#   sudo packaging/install.sh --enable    also make the Vampire greeter the display manager
#   sudo packaging/install.sh --rollback  restore the previous display manager
set -euo pipefail
pkg=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
state=/var/lib/vampire-install
link=/etc/systemd/system/display-manager.service

die() { echo "install.sh: $*" >&2; exit 1; }

recovery() {
    cat <<'T'

If the screen is black or the greeter keeps failing:
  1. Press Ctrl+Alt+F2 and log in. (From the boot menu, add
     systemd.unit=multi-user.target to the kernel command line instead.)
  2. Run: sudo /usr/lib/vampire/rollback
  3. Reboot.
T
}

action=install
case ${1-} in
    '') ;;
    --enable) action=enable ;;
    --rollback) action=rollback ;;
    *) die "usage: install.sh [--enable | --rollback]" ;;
esac
((EUID == 0)) || die 'run with sudo'

if [[ $action == rollback ]]; then
    exec bash "$pkg/rollback.sh"
fi

[[ -x $pkg/../vampire ]] || die 'no ./vampire binary; run `make build` first'
missing=()
for dep in sdl3 sdl3_ttf wayland libxkbcommon libinput systemd-libs pam fontconfig libdrm mesa \
           libjpeg-turbo libwebp libpulse libxcb dbus noto-fonts greetd; do
    pacman -Qq "$dep" >/dev/null 2>&1 || missing+=("$dep")
done
((${#missing[@]} == 0)) || die "install these first: pacman -S --needed ${missing[*]}"

bash "$pkg/stage.sh" ''
install -Dm755 "$pkg/rollback.sh" /usr/lib/vampire/rollback
systemctl daemon-reload
id greeter >/dev/null 2>&1 || systemd-sysusers
systemd-tmpfiles --create vampire.conf

current() { [[ -L $link ]] && basename "$(readlink "$link")" || true; }

if [[ $action == enable ]]; then
    # Nothing about the current display manager changes until ours checks out.
    id greeter >/dev/null 2>&1 || die 'greetd did not create the greeter user'
    [[ -x /usr/bin/greetd ]] || die '/usr/bin/greetd is missing'
    [[ -s /etc/xdg/vampire/greetd.toml ]] || die '/etc/xdg/vampire/greetd.toml is missing'
    /usr/bin/vampire --layout >/dev/null || die 'the installed vampire binary does not run'
    systemd-analyze verify vampire-greeter.service || die 'the greeter unit is invalid'

    previous=$(current)
    [[ $previous != vampire-greeter.service ]] || previous=
    install -d "$state"
    # A second run must not forget what the first one replaced.
    [[ -z $previous ]] || printf '%s\n' "$previous" >"$state/previous-display-manager"

    restore() {
        echo 'install.sh: enabling failed; putting the previous display manager back' >&2
        systemctl disable vampire-greeter.service || true
        [[ -z $previous ]] || systemctl enable --force "$previous"
    }
    trap restore ERR
    systemctl enable --force vampire-greeter.service
    [[ $(current) == vampire-greeter.service ]]
    [[ -z $previous ]] || systemctl disable "$previous"
    [[ $(current) == vampire-greeter.service ]]
    trap - ERR

    echo "Enabled. The greeter starts at the next boot; the running session is untouched."
    recovery
else
    echo "Installed. Pick Vampire in your login screen, or run vampire-session from a console."
    echo "To replace the login screen: sudo packaging/install.sh --enable"
fi
