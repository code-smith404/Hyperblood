#!/bin/sh
# HYPRBLOOD's launcher: open wofi with the shipped theme unless the user has
# their own $XDG_CONFIG_HOME/wofi/config or style.css. The compositor's default
# SUPER+D binding runs `sh "$HYPRBLOOD_DEFAULTS/wofi.sh"`.
theme=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)/wofi
user="${XDG_CONFIG_HOME:-$HOME/.config}/wofi"

set -- --show drun "$@"
[ -f "$user/style.css" ] || set -- -s "$theme/style.css" "$@"
[ -f "$user/config" ] || set -- -c "$theme/config" "$@"

exec wofi "$@"
