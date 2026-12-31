#!/bin/sh
# HyperBlood quick installer.
#
#   curl -fsSL https://raw.githubusercontent.com/code-smith404/Hyperblood/main/install.sh | sh
#
# Installs the build dependencies, the Blood toolchain (if missing), clones and
# builds HyperBlood, and installs a self-contained bundle:
#
#   <prefix>/opt/hyperblood/hyprblood   the compositor
#   <prefix>/opt/hyperblood/defaults/   bar, wallpaper, launcher theme, fonts
#   <prefix>/bin/hyprblood              symlink to it
#
# <prefix> is ~/.local (or /usr/local as root); override with --prefix DIR.
# Running the script from inside a HyperBlood checkout builds that checkout
# instead of cloning, which is handy for testing local changes.
#
# Tested on Debian 12 / Ubuntu with wlroots 0.15. Fedora and Arch are handled
# best-effort: HyperBlood needs wlroots 0.15, and newer distro packages of
# wlroots may not compile until the bridge is updated.
set -eu

REPO_URL="${HYPRBLOOD_REPO_URL:-https://github.com/code-smith404/Hyperblood.git}"
REF="${HYPRBLOOD_REF:-main}"
BLOOD_VERSION="${BLOOD_VERSION:-0.0.28}"
PREFIX="${PREFIX:-}"
SKIP_DEPS=0
SKIP_OPTIONAL=0

say() { printf 'hyperblood-install: %s\n' "$*" >&2; }
die() { printf 'hyperblood-install: error: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Usage: install.sh [options]
       curl -fsSL https://raw.githubusercontent.com/code-smith404/Hyperblood/main/install.sh | sh

Options:
  --prefix DIR     install under DIR (default: ~/.local, or /usr/local as root)
  --ref REF        git branch or tag to build (default: main)
  --no-deps        skip installing system packages
  --no-optional    skip the optional default-look tools (swaybg waybar wofi foot)
  -h, --help       show this help

Environment: HYPRBLOOD_REPO_URL, HYPRBLOOD_REF, BLOOD_VERSION, BLOOD_CC
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix)
            [ $# -ge 2 ] || die "--prefix needs a directory"
            PREFIX=$2
            shift 2
            ;;
        --prefix=*)
            PREFIX=${1#*=}
            shift
            ;;
        --ref)
            [ $# -ge 2 ] || die "--ref needs a branch or tag"
            REF=$2
            shift 2
            ;;
        --ref=*)
            REF=${1#*=}
            shift
            ;;
        --no-deps)
            SKIP_DEPS=1
            shift
            ;;
        --no-optional)
            SKIP_OPTIONAL=1
            shift
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            die "unknown option: $1 (try --help)"
            ;;
    esac
done

if [ -z "$PREFIX" ]; then
    if [ "$(id -u)" -eq 0 ]; then
        PREFIX=/usr/local
    else
        PREFIX="$HOME/.local"
    fi
fi
case "$PREFIX" in
    /*) ;;
    *) PREFIX="$(pwd)/$PREFIX" ;;
esac
# drop a trailing slash so $PREFIX/bin never becomes //bin
PREFIX=${PREFIX%/}
[ -n "$PREFIX" ] || PREFIX=/

as_root() {
    if [ "$(id -u)" -eq 0 ]; then
        "$@"
    elif command -v sudo >/dev/null 2>&1; then
        sudo "$@"
    else
        die "root (or sudo) is needed to install packages; install them from the README and re-run with --no-deps"
    fi
}

install_deps() {
    if command -v apt-get >/dev/null 2>&1; then
        say "installing build dependencies with apt-get (sudo may ask for your password)"
        as_root env DEBIAN_FRONTEND=noninteractive apt-get update -qq
        as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y \
            clang-16 libwlroots-dev libwayland-dev libwayland-bin libxkbcommon-dev \
            wayland-protocols libdrm-dev libpixman-1-dev liblua5.4-dev \
            pkg-config git curl ca-certificates
        if [ "$SKIP_OPTIONAL" -eq 0 ]; then
            as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y \
                swaybg waybar wofi foot ||
                say "optional tools (swaybg waybar wofi foot) were not all available; continuing without them"
        fi
    elif command -v dnf >/dev/null 2>&1; then
        say "installing build dependencies with dnf (Fedora)"
        say "note: HyperBlood targets wlroots 0.15; Fedora's wlroots may be newer"
        as_root dnf install -y clang gcc wayland-devel wayland-protocols-devel \
            libxkbcommon-devel libdrm-devel pixman-devel lua-devel pkgconf-pkg-config \
            git curl wlroots-devel
        if [ "$SKIP_OPTIONAL" -eq 0 ]; then
            as_root dnf install -y swaybg waybar wofi foot ||
                say "optional tools (swaybg waybar wofi foot) were not all available; continuing without them"
        fi
    elif command -v pacman >/dev/null 2>&1; then
        say "installing build dependencies with pacman (Arch)"
        say "note: HyperBlood targets wlroots 0.15; Arch's wlroots may be newer"
        as_root pacman -Sy --needed --noconfirm clang make wayland wayland-protocols \
            libxkbcommon libdrm pixman lua pkgconf git curl wlroots
        if [ "$SKIP_OPTIONAL" -eq 0 ]; then
            as_root pacman -S --needed --noconfirm swaybg waybar wofi foot ||
                say "optional tools (swaybg waybar wofi foot) were not all available; continuing without them"
        fi
    else
        die "no supported package manager (apt-get, dnf, pacman) found; install the dependencies from the README and re-run with --no-deps"
    fi
}

install_blood() {
    if command -v blood >/dev/null 2>&1; then
        say "using the Blood toolchain already on PATH: $(command -v blood)"
        return
    fi
    say "installing the Blood $BLOOD_VERSION toolchain into ~/.blood"
    curl -fsSL https://blood-lang.org/install.sh | sh -s -- --version "$BLOOD_VERSION"
    PATH="$HOME/.blood/bin:$PATH"
    export PATH
    command -v blood >/dev/null 2>&1 || die "Blood was installed but blood is not on PATH; add ~/.blood/bin to PATH and re-run"
}

if [ "$SKIP_DEPS" -eq 0 ]; then
    install_deps
else
    say "skipping system packages (--no-deps)"
fi

install_blood

if [ -z "${BLOOD_CC:-}" ]; then
    if command -v clang-16 >/dev/null 2>&1; then
        BLOOD_CC=clang-16
    elif command -v clang >/dev/null 2>&1; then
        BLOOD_CC=clang
    else
        die "no clang found; install clang-16 (or clang) and re-run"
    fi
fi
export BLOOD_CC

# Running from a checkout? Build that. Piped to sh? $0 is the shell, not a file.
script_dir=""
if [ -f "$0" ]; then
    script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || true)
fi

CLEANUP=""
cleanup() {
    if [ -n "$CLEANUP" ]; then
        rm -rf "$CLEANUP"
    fi
}
trap cleanup EXIT INT TERM

if [ -n "$script_dir" ] && [ -f "$script_dir/package.blood" ] && [ -f "$script_dir/main.blood" ]; then
    SRC="$script_dir"
    say "building the checkout at $SRC"
else
    command -v git >/dev/null 2>&1 || die "git is required to download the source (or run this script from a checkout)"
    CLEANUP=$(mktemp -d) || die "mktemp failed"
    SRC="$CLEANUP/src"
    say "cloning $REPO_URL ($REF)"
    git clone --quiet --depth 1 --branch "$REF" "$REPO_URL" "$SRC" || die "git clone failed"
fi

cd "$SRC"
[ -f proto/gen.sh ] || die "proto/gen.sh is missing from the source tree"
say "generating protocol headers"
sh proto/gen.sh
say "building hyprblood with Blood ($BLOOD_CC)"
blood build
[ -f hyprblood ] || die "blood build did not produce ./hyprblood"

DEST="$PREFIX/opt/hyperblood"
say "installing into $DEST"
mkdir -p "$DEST" "$PREFIX/bin"
install -m 755 hyprblood "$DEST/hyprblood"
rm -rf "$DEST/defaults"
cp -R defaults "$DEST/defaults"
chmod 755 "$DEST/defaults/start.sh" "$DEST/defaults/wofi.sh" 2>/dev/null || true
ln -sf "$DEST/hyprblood" "$PREFIX/bin/hyprblood"

cat >&2 <<EOF

HyperBlood is installed.

  binary    $PREFIX/bin/hyprblood -> $DEST/hyprblood
  defaults  $DEST/defaults (bar, wallpaper, launcher theme, example config.lua)

Run it from a TTY on real hardware (DRM + libinput):

  $PREFIX/bin/hyprblood

With no config file it starts its own bar and wallpaper. $PREFIX/bin should be
on your PATH (add: export PATH="$PREFIX/bin:\$PATH"). The bar, wallpaper and
launcher need swaybg, waybar, wofi and a terminal such as foot; without them
the compositor still runs on its backdrop. Configure it with
~/.config/hyprblood/config.lua or config — see the README.
EOF
