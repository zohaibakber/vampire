#!/usr/bin/env bash
# Lay out an installation under DESTDIR. The PKGBUILD and install.sh share this.
# Configuration under etc/ is left alone if it already exists.
set -euo pipefail
dest=${1-}
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
pkg=$root/packaging

config() { # source, path under DESTDIR
    if [[ -e $dest$2 ]] && ! cmp -s "$1" "$dest$2"; then
        install -Dm644 "$1" "$dest$2.pacnew"
        echo "kept $2; the new version is $2.pacnew"
    else
        install -Dm644 "$1" "$dest$2"
    fi
}

install -Dm755 "$root/vampire" "$dest/usr/lib/vampire/vampire"
install -d "$dest/usr/bin"
ln -sfn ../lib/vampire/vampire "$dest/usr/bin/vampire"
install -Dm755 "$pkg/vampire-session" "$dest/usr/bin/vampire-session"
install -Dm644 "$pkg/vampire.desktop" "$dest/usr/share/wayland-sessions/vampire.desktop"
install -Dm644 "$pkg/vampire-settings.desktop" "$dest/usr/share/applications/vampire-settings.desktop"
install -Dm644 "$pkg/vampire-files.desktop" "$dest/usr/share/applications/vampire-files.desktop"
install -Dm644 "$pkg/vampire-greeter.service" "$dest/usr/lib/systemd/system/vampire-greeter.service"
install -Dm644 "$pkg/vampire.tmpfiles" "$dest/usr/lib/tmpfiles.d/vampire.conf"
install -Dm644 "$pkg/switchblade.toml" "$dest/usr/share/switchblade/providers.d/vampire.toml"
config "$pkg/greetd.toml" /etc/xdg/vampire/greetd.toml
config "$pkg/vampire.pam" /etc/pam.d/vampire
install -Dm644 "$pkg/vampire.toml" "$dest/usr/share/vampire/vampire.toml" # reference only; read from /etc/xdg
