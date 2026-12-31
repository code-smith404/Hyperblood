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
#   <prefix>/opt/hyperblood/wlroots/    wlroots 0.15.1, when the system has none
#   <prefix>/bin/hyprblood              symlink (or a wrapper setting the loader path)
#
# <prefix> is ~/.local (or /usr/local as root); override with --prefix DIR.
# Running the script from inside a HyperBlood checkout builds that checkout
# instead of cloning, which is handy for testing local changes.
#
# HyperBlood targets wlroots 0.15. Debian 12 / Ubuntu ship it as libwlroots-dev;
# Arch, Fedora and other rolling distros ship newer wlroots, so the installer
# builds wlroots 0.15.1 from source into the bundle instead. Verified on
# Debian 12 and with the bundled-wlroots path; see the README for package lists
# per distro.
set -eu

REPO_URL="${HYPRBLOOD_REPO_URL:-https://github.com/code-smith404/Hyperblood.git}"
REF="${HYPRBLOOD_REF:-main}"
BLOOD_VERSION="${BLOOD_VERSION:-0.0.28}"
WLR_VERSION="${WLR_VERSION:-0.15.1}"
PREFIX="${PREFIX:-}"
SKIP_DEPS=0
SKIP_OPTIONAL=0
FORCE_WLR=0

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
  --build-wlroots  build wlroots 0.15.1 into the bundle even if the system has 0.15
  -h, --help       show this help

Environment: HYPRBLOOD_REPO_URL, HYPRBLOOD_REF, BLOOD_VERSION, WLR_VERSION, BLOOD_CC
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
        --build-wlroots)
            FORCE_WLR=1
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
DEST="$PREFIX/opt/hyperblood"

CLEANUP=""
cleanup() {
    if [ -n "$CLEANUP" ]; then
        rm -rf "$CLEANUP"
    fi
}
trap cleanup EXIT INT TERM
CLEANUP=$(mktemp -d) || die "mktemp failed"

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
            libwayland-dev libwayland-bin libxkbcommon-dev wayland-protocols \
            libdrm-dev libpixman-1-dev liblua5.4-dev pkg-config git curl \
            ca-certificates meson ninja-build ||
            die "could not install the build dependencies with apt-get"
        # Debian 13 and Ubuntu 24.04+ no longer ship clang-16; any clang will do.
        as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y clang-16 ||
            as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y clang ||
            die "could not install clang"
        # libwlroots-dev only exists where the distro still packages wlroots 0.15
        # (Debian 12, Ubuntu 22.04). Elsewhere ensure_wlroots builds 0.15.1 into
        # the bundle, so a missing package is not an error.
        as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y libwlroots-dev ||
            say "libwlroots-dev is not available here; wlroots $WLR_VERSION will be built into the bundle"
        if [ "$SKIP_OPTIONAL" -eq 0 ]; then
            as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y \
                swaybg waybar wofi foot ||
                say "optional tools (swaybg waybar wofi foot) were not all available; continuing without them"
        fi
    elif command -v dnf >/dev/null 2>&1; then
        say "installing build dependencies with dnf (Fedora)"
        as_root dnf install -y clang gcc wayland-devel wayland-protocols-devel \
            libxkbcommon-devel libdrm-devel pixman-devel lua-devel pkgconf-pkg-config \
            git curl tar meson ninja-build
        # tools and extra headers needed only when wlroots 0.15.1 is built here
        as_root dnf install -y mesa-libgbm-devel mesa-libEGL-devel mesa-libGLES-devel \
            libudev-devel libseat-devel libinput-devel libxcb-devel \
            xcb-util-wm-devel xcb-util-renderutil-devel xcb-util-image-devel \
            xcb-util-keysyms-devel libX11-devel xorg-x11-server-Xwayland-devel ||
            say "some wlroots build headers from Fedora were not available; the build will say which one is missing"
        if [ "$SKIP_OPTIONAL" -eq 0 ]; then
            as_root dnf install -y swaybg waybar wofi foot ||
                say "optional tools (swaybg waybar wofi foot) were not all available; continuing without them"
        fi
    elif command -v pacman >/dev/null 2>&1; then
        say "installing build dependencies with pacman (Arch)"
        # Arch's official repos have no wlroots 0.15 (and no package called just
        # "wlroots" on every mirror), so wlroots 0.15.1 is built into the bundle;
        # these are the packages that build needs. lua54 provides lua5.4.
        # Everything here is needed to build wlroots 0.15.1 with XWayland and the
        # X11 (windowed) backend: libxcb carries the xcb-* headers/.pc files,
        # xcb-util-* the extra ones, xorg-xwayland provides Xwayland.
        # (Arch calls the libseat package "seatd"; systemd-libs carries libudev.)
        as_root pacman -Sy --needed --noconfirm clang gcc make \
            wayland wayland-protocols libxkbcommon libdrm pixman lua54 \
            pkgconf git curl tar meson ninja \
            mesa libglvnd libinput seatd systemd-libs hwdata \
            libxcb xcb-util-wm xcb-util-renderutil xcb-util-image xcb-util-keysyms \
            libx11 xorg-xwayland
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

# Packages needed only when wlroots 0.15.1 is built from source here: Xwayland
# and the xcb/EGL/input headers wlroots and its XWayland + X11 backends use.
install_wlroots_deps() {
    if command -v apt-get >/dev/null 2>&1; then
        say "installing packages needed to build wlroots $WLR_VERSION"
        as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y \
            meson ninja-build cmake xwayland libxcb1-dev libxcb-composite0-dev \
            libxcb-icccm4-dev libxcb-res0-dev libxcb-xfixes0-dev libxcb-dri3-dev \
            libxcb-present-dev libxcb-shm0-dev libxcb-render0-dev \
            libxcb-render-util0-dev libxcb-xinput-dev libxcb-xkb-dev \
            libgbm-dev libegl-dev libgles-dev libudev-dev libseat-dev \
            libinput-dev libx11-dev libx11-xcb-dev libxcursor-dev ||
            say "some wlroots $WLR_VERSION build packages were not available; the build will say which one is missing"
    elif command -v dnf >/dev/null 2>&1; then
        say "installing packages needed to build wlroots $WLR_VERSION"
        as_root dnf install -y meson ninja-build xorg-x11-server-Xwayland \
            libxcb-devel xcb-util-wm-devel xcb-util-renderutil-devel \
            xcb-util-image-devel xcb-util-keysyms-devel libX11-devel \
            mesa-libgbm-devel mesa-libEGL-devel mesa-libGLES-devel \
            libudev-devel libseat-devel libinput-devel libXcursor-devel ||
            say "some wlroots build packages were not available; the build will say which one is missing"
    fi
}

# Sets WLR_BUNDLED=1 and CPATH/LIBRARY_PATH when wlroots 0.15.1 is built into
# $DEST/wlroots; otherwise uses the system's wlroots 0.15 package.
ensure_wlroots() {
    WLR_BUNDLED=0
    wlr_ok=0
    if [ "$FORCE_WLR" -eq 0 ] && command -v pkg-config >/dev/null 2>&1 && pkg-config --exists wlroots 2>/dev/null; then
        wlr_ver=$(pkg-config --modversion wlroots 2>/dev/null || true)
        case "$wlr_ver" in
            0.15.*) wlr_ok=1 ;;
            *) say "system wlroots is $wlr_ver, HyperBlood needs 0.15.x — building wlroots $WLR_VERSION into the bundle" ;;
        esac
    fi
    if [ "$wlr_ok" -eq 1 ]; then
        say "using system wlroots $wlr_ver"
        rm -rf "$DEST/wlroots"
        return
    fi

    if [ "$SKIP_DEPS" -eq 0 ]; then
        install_wlroots_deps
    fi

    command -v curl >/dev/null 2>&1 || die "curl is needed to download wlroots $WLR_VERSION"
    command -v tar >/dev/null 2>&1 || die "tar is needed to unpack wlroots $WLR_VERSION"
    command -v meson >/dev/null 2>&1 || die "meson is needed to build wlroots $WLR_VERSION (e.g. apt-get install meson ninja-build, pacman -S meson ninja)"
    command -v ninja >/dev/null 2>&1 || die "ninja is needed to build wlroots $WLR_VERSION (e.g. apt-get install ninja-build, pacman -S ninja)"
    command -v Xwayland >/dev/null 2>&1 ||
        say "warning: Xwayland is not on PATH; wlroots needs it (package xwayland / xorg-xwayland) and the configure step will fail without it"

    wdir="$CLEANUP/wlroots"
    wlog="$wdir/build.log"
    mkdir -p "$wdir/src"
    say "downloading wlroots $WLR_VERSION"
    curl -fsSL "https://gitlab.freedesktop.org/wlroots/wlroots/-/archive/$WLR_VERSION/wlroots-$WLR_VERSION.tar.gz" \
        -o "$wdir/wlroots.tar.gz" || die "could not download wlroots $WLR_VERSION"
    tar xzf "$wdir/wlroots.tar.gz" -C "$wdir/src" || die "could not unpack wlroots $WLR_VERSION"

    say "building wlroots $WLR_VERSION into $DEST/wlroots (about a minute)"
    rm -rf "$DEST/wlroots"
    # -Dxwayland=enabled matters: with the default "auto" wlroots quietly skips
    # XWayland support when Xwayland or an xcb header is missing, and then the
    # HyprBlood build fails with a missing wlr/xwayland.h instead.
    if ! meson setup "$wdir/build" "$wdir/src/wlroots-$WLR_VERSION" \
        --prefix="$DEST/wlroots" --libdir=lib --buildtype=release \
        -Dexamples=false -Dwerror=false -Dxwayland=enabled >"$wlog" 2>&1; then
        tail -n 25 "$wlog" >&2 || true
        die "wlroots $WLR_VERSION could not be configured — Xwayland and the xcb/EGL/input headers are needed (xwayland, libxcb-{composite,icccm,res,xfixes,dri3,present,shm,render,render-util,xinput}-dev, libgbm/egl/gles, libudev, libseat, libinput, wayland-protocols; see README)"
    fi
    jobs=$(nproc 2>/dev/null || echo 2)
    if ! ninja -C "$wdir/build" -j"$jobs" >>"$wlog" 2>&1 || ! ninja -C "$wdir/build" install >>"$wlog" 2>&1; then
        tail -n 25 "$wlog" >&2 || true
        die "wlroots $WLR_VERSION failed to build"
    fi
    [ -f "$DEST/wlroots/lib/libwlroots.so" ] || die "wlroots install did not produce $DEST/wlroots/lib/libwlroots.so"
    if ! grep -q 'WLR_HAS_XWAYLAND 1' "$DEST/wlroots/include/wlr/config.h" || [ ! -f "$DEST/wlroots/include/wlr/xwayland.h" ]; then
        die "wlroots $WLR_VERSION was built without XWayland support; HyprBlood cannot build against it. Install Xwayland and the xcb development packages (see README) and re-run."
    fi
    if grep -q 'WLR_HAS_X11_BACKEND 0' "$DEST/wlroots/include/wlr/config.h"; then
        say "note: wlroots was built without its X11 (windowed) backend; only real DRM sessions and the headless backend are available"
    fi
    say "wlroots $WLR_VERSION installed in $DEST/wlroots"
    WLR_BUNDLED=1
    CPATH="$DEST/wlroots/include${CPATH:+:$CPATH}"
    LIBRARY_PATH="$DEST/wlroots/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
    export CPATH LIBRARY_PATH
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

ensure_wlroots

if [ "$WLR_BUNDLED" -eq 1 ]; then
    # Blood drops CPATH from the compiler's environment (LIBRARY_PATH survives),
    # so hand the bundled wlroots headers to clang through a tiny wrapper and
    # point Blood at it. The wrapper stays in the bundle for manual rebuilds:
    #   BLOOD_CC=<prefix>/opt/hyperblood/wlroots/cc blood build
    real_cc=$(command -v "$BLOOD_CC" 2>/dev/null || true)
    [ -n "$real_cc" ] || die "could not resolve the compiler '$BLOOD_CC' to a path"
    cat >"$DEST/wlroots/cc" <<EOF
#!/bin/sh
# Blood compiler wrapper: compiles against the bundled wlroots $WLR_VERSION and
# links its libraries. Installed by HyperBlood's install.sh.
CPATH="$DEST/wlroots/include\${CPATH:+:\$CPATH}"
LIBRARY_PATH="$DEST/wlroots/lib\${LIBRARY_PATH:+:\$LIBRARY_PATH}"
export CPATH LIBRARY_PATH
exec "$real_cc" "\$@"
EOF
    chmod 755 "$DEST/wlroots/cc"
    BLOOD_CC="$DEST/wlroots/cc"
    export BLOOD_CC
fi

# Running from a checkout? Build that. Piped to sh? $0 is the shell, not a file.
script_dir=""
if [ -f "$0" ]; then
    script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || true)
fi

if [ -n "$script_dir" ] && [ -f "$script_dir/package.blood" ] && [ -f "$script_dir/main.blood" ]; then
    SRC="$script_dir"
    say "building the checkout at $SRC"
else
    command -v git >/dev/null 2>&1 || die "git is required to download the source (or run this script from a checkout)"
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

say "installing into $DEST"
mkdir -p "$DEST" "$PREFIX/bin"
install -m 755 hyprblood "$DEST/hyprblood"
rm -rf "$DEST/defaults"
cp -R defaults "$DEST/defaults"
chmod 755 "$DEST/defaults/start.sh" "$DEST/defaults/wofi.sh" 2>/dev/null || true

# Always remove a previous link/file before creating the entry point, so a
# symlink can never be written through into the binary or wrapper.
rm -f "$PREFIX/bin/hyprblood"
if [ "$WLR_BUNDLED" -eq 1 ]; then
    # The bundle carries its own wlroots 0.15; point the loader at it.
    cat >"$PREFIX/bin/hyprblood" <<EOF
#!/bin/sh
# HyperBlood launcher: loads the bundled wlroots 0.15 with the compositor.
LD_LIBRARY_PATH="$DEST/wlroots/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}" exec "$DEST/hyprblood" "\$@"
EOF
    chmod 755 "$PREFIX/bin/hyprblood"
else
    ln -sf "$DEST/hyprblood" "$PREFIX/bin/hyprblood"
fi

if [ "$WLR_BUNDLED" -eq 1 ]; then
    wlr_note="  wlroots   $DEST/wlroots ($WLR_VERSION, loaded by the launcher)"
else
    wlr_note="  wlroots   $(pkg-config --modversion wlroots 2>/dev/null || echo 0.15) from the system"
fi

cat >&2 <<EOF

HyperBlood is installed.

  binary    $PREFIX/bin/hyprblood -> $DEST/hyprblood
  defaults  $DEST/defaults (bar, wallpaper, launcher theme, example config.lua)
$wlr_note

Run it from a TTY on real hardware (DRM + libinput):

  $PREFIX/bin/hyprblood

With no config file it starts its own bar and wallpaper. $PREFIX/bin should be
on your PATH (add: export PATH="$PREFIX/bin:\$PATH"). The bar, wallpaper and
launcher need swaybg, waybar, wofi and a terminal such as foot; without them
the compositor still runs on its backdrop. Configure it with
~/.config/hyprblood/config.lua or config — see the README.
EOF
