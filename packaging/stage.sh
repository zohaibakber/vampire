#!/usr/bin/env bash
set -euo pipefail
dest=${1-}
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
pkg=$root/packaging
source "$pkg/switchblade.env"
echo "$SWITCHBLADE_SHA256  $root/switchblade" | sha256sum --check || {
    echo 'Run make build to fetch the pinned Switchblade release.' >&2
    exit 1
}

config() {
    if [[ -e $dest$2 ]] && ! cmp -s "$1" "$dest$2"; then
        install -Dm644 "$1" "$dest$2.pacnew"
        echo "kept $2; the new version is $2.pacnew"
    else
        install -Dm644 "$1" "$dest$2"
    fi
}

install -Dm755 "$root/vampire" "$dest/usr/lib/vampire/vampire"
install -Dm755 "$root/switchblade" "$dest/usr/lib/vampire/switchblade"
for license in LICENSE.switchblade LICENSE.bwasm; do
    install -Dm644 "$pkg/$license" "$dest/usr/share/licenses/vampire/$license"
done
install -d "$dest/usr/bin"
ln -sfn ../lib/vampire/vampire "$dest/usr/bin/vampire"
install -Dm755 "$pkg/vampire-session" "$dest/usr/bin/vampire-session"
install -Dm644 "$pkg/vampire.desktop" "$dest/usr/share/wayland-sessions/vampire.desktop"
install -Dm644 "$pkg/vampire-settings.desktop" "$dest/usr/share/applications/vampire-settings.desktop"
install -Dm644 "$pkg/vampire-greeter.service" "$dest/usr/lib/systemd/system/vampire-greeter.service"
install -Dm644 "$pkg/vampire.tmpfiles" "$dest/usr/lib/tmpfiles.d/vampire.conf"
install -Dm644 "$pkg/vampire.portal" "$dest/usr/share/xdg-desktop-portal/portals/vampire.portal"
install -Dm644 "$pkg/vampire-portals.conf" "$dest/usr/share/xdg-desktop-portal/vampire-portals.conf"
install -Dm644 "$pkg/switchblade.toml" "$dest/usr/share/switchblade/providers.d/vampire.toml"
config "$pkg/greetd.toml" /etc/xdg/vampire/greetd.toml
config "$pkg/vampire.pam" /etc/pam.d/vampire
install -Dm644 "$pkg/vampire.toml" "$dest/usr/share/vampire/vampire.toml"
