#!/usr/bin/env bash
# Undo `install.sh --enable`.
set -euo pipefail
((EUID == 0)) || { echo 'run with sudo' >&2; exit 1; }
saved=/var/lib/vampire-install/previous-display-manager
previous=
[[ -s $saved ]] && previous=$(<"$saved")
if [[ -z $previous ]]; then
    systemctl disable vampire-greeter.service
    echo 'No display manager was enabled before. The next boot gives a text login.'
    exit
fi
# The old one is enabled first. If it cannot be, the Vampire greeter stays.
if ! systemctl enable --force "$previous"; then
    echo "Could not enable $previous, so the Vampire greeter is still the display manager." >&2
    echo "For a text login instead: sudo systemctl disable vampire-greeter.service" >&2
    exit 1
fi
systemctl disable vampire-greeter.service
echo "Restored $previous. Reboot to use it."
