#!/bin/sh
# HyperBlood's default look: the wallpaper and the bar.
#
# hyprblood runs this script itself when the session starts and there is no
# user config file. Both programs are optional: when one is not installed the
# compositor keeps its built-in #0a0a0d backdrop (or no bar) and the session
# still works. A user config file takes over the session completely, so use
# exec-once lines (or this script) there if you want the bar with your own
# keymap:
#
#   exec-once = swaybg -i /path/to/hyprblood/defaults/wallpaper.png
#   exec-once = waybar -c /path/to/hyprblood/defaults/waybar/config.jsonc -s /path/to/hyprblood/defaults/waybar/style.css

dir=$(dirname "$(readlink -f "$0")")

if command -v swaybg >/dev/null 2>&1; then
    swaybg -i "$dir/wallpaper.png" &
fi

if command -v waybar >/dev/null 2>&1; then
    # waybar needs a session bus for its modules. A bare TTY, a container or a CI
    # runner has none, and without one waybar draws an empty bar, so give it its
    # own bus when the session does not already provide one.
    if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && command -v dbus-run-session >/dev/null 2>&1; then
        dbus-run-session -- waybar -c "$dir/waybar/config.jsonc" -s "$dir/waybar/style.css" &
    else
        waybar -c "$dir/waybar/config.jsonc" -s "$dir/waybar/style.css" &
    fi
fi
