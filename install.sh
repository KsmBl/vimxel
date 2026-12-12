#!/bin/sh
# vimxel installer: checks dependencies, builds and installs.
#
#   ./install.sh                 build and install to /usr/local (asks for sudo if needed)
#   ./install.sh --user          install to ~/.local, no root needed
#   ./install.sh --prefix DIR    install to DIR/bin
#   ./install.sh --deps          also install missing build dependencies without asking
#   ./install.sh --uninstall     remove vimxel (use the same --user/--prefix as for installing)

set -eu

PREFIX=/usr/local
DEPS=ask
UNINSTALL=0

if [ -t 2 ]; then B='\033[1;36m' Y='\033[1;33m' R='\033[1;31m' N='\033[0m'; else B='' Y='' R='' N=''; fi
say()  { printf "${B}==>${N} %s\n" "$*" >&2; }
warn() { printf "${Y}warning:${N} %s\n" "$*" >&2; }
die()  { printf "${R}error:${N} %s\n" "$*" >&2; exit 1; }

usage() {
    sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
    exit 0
}

while [ $# -gt 0 ]; do
    case "$1" in
        --user) PREFIX="$HOME/.local" ;;
        --prefix) [ $# -ge 2 ] || die "--prefix needs a directory"; PREFIX="$2"; shift ;;
        --prefix=*) PREFIX="${1#--prefix=}" ;;
        --deps) DEPS=yes ;;
        --no-deps) DEPS=no ;;
        --uninstall) UNINSTALL=1 ;;
        -h|--help) usage ;;
        *) die "unknown option: $1 (see --help)" ;;
    esac
    shift
done

cd "$(dirname "$0")"
[ -f Makefile ] && [ -f main.c ] || die "run this script from the vimxel source folder"

# ---------- running commands as root when the prefix needs it ----------

writable() {   # is the first existing parent of $1 writable by us?
    d="$1"
    while [ ! -e "$d" ]; do d=$(dirname "$d"); done
    [ -w "$d" ]
}

as_root() {
    if [ "$(id -u)" -eq 0 ]; then "$@"
    elif command -v sudo >/dev/null 2>&1; then sudo "$@"
    elif command -v doas >/dev/null 2>&1; then doas "$@"
    else die "need root rights for '$*' (or use --user to install to ~/.local)"
    fi
}

maybe_root() {   # run as root only if $PREFIX is not writable
    if writable "$PREFIX"; then "$@"; else as_root "$@"; fi
}

# ---------- uninstall ----------

if [ "$UNINSTALL" -eq 1 ]; then
    if [ ! -e "$PREFIX/bin/vimxel" ]; then
        die "vimxel is not installed in $PREFIX (try --user or --prefix DIR)"
    fi
    say "Removing vimxel from $PREFIX"
    maybe_root make -s --no-print-directory uninstall PREFIX="$PREFIX"
    say "Done. Your config (~/.config/vimxel) and spreadsheets were left alone."
    exit 0
fi

# ---------- dependencies ----------

if [ "$(uname -s)" = Darwin ] && command -v brew >/dev/null 2>&1 && brew --prefix ncurses >/dev/null 2>&1; then
    PKG_CONFIG_PATH="$(brew --prefix ncurses)/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    export PKG_CONFIG_PATH
fi

CC=${CC:-}
if [ -z "$CC" ]; then
    for c in cc gcc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/vimxel-install.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM

check_deps() {
    MISSING=""
    [ -n "$CC" ] && command -v "$CC" >/dev/null 2>&1 || MISSING="$MISSING C-compiler"
    command -v make >/dev/null 2>&1 || MISSING="$MISSING make"
    [ -z "$MISSING" ] || return 1
    cat > "$TMP/t.c" <<'EOF'
#define _XOPEN_SOURCE_EXTENDED 1
#define NCURSES_WIDECHAR 1
#include <ncurses.h>
#include <zlib.h>
int main(void) { wint_t ch; return (get_wch == 0) + (int)crc32(0, 0, 0) + (int)sizeof ch * 0; }
EOF
    nc_cflags=$(pkg-config --cflags ncursesw 2>/dev/null || true)
    nc_libs=$(pkg-config --libs ncursesw 2>/dev/null || echo -lncursesw)
    # shellcheck disable=SC2086
    if ! $CC $nc_cflags "$TMP/t.c" -o "$TMP/t" $nc_libs -lz >"$TMP/log" 2>&1; then
        grep -q 'zlib.h' "$TMP/log" && MISSING="$MISSING zlib"
        grep -qiE 'ncurses|get_wch' "$TMP/log" && MISSING="$MISSING ncursesw"
        [ -n "$MISSING" ] || MISSING=" ncursesw zlib"
        return 1
    fi
    return 0
}

detect_pm() {
    if   command -v apt-get      >/dev/null 2>&1; then PM=apt;    PKGS="build-essential pkg-config libncurses-dev zlib1g-dev"
    elif command -v pacman       >/dev/null 2>&1; then PM=pacman; PKGS="base-devel pkgconf ncurses zlib"
    elif command -v dnf          >/dev/null 2>&1; then PM=dnf;    PKGS="gcc make pkgconf-pkg-config ncurses-devel zlib-devel"
    elif command -v zypper       >/dev/null 2>&1; then PM=zypper; PKGS="gcc make pkg-config ncurses-devel zlib-devel"
    elif command -v apk          >/dev/null 2>&1; then PM=apk;    PKGS="build-base pkgconf ncurses-dev zlib-dev"
    elif command -v xbps-install >/dev/null 2>&1; then PM=xbps;   PKGS="base-devel pkg-config ncurses-devel zlib-devel"
    elif command -v brew         >/dev/null 2>&1; then PM=brew;   PKGS="ncurses pkg-config"
    else PM=""; PKGS=""
    fi
}

install_deps() {
    say "Installing build dependencies with $PM: $PKGS"
    # shellcheck disable=SC2086
    case "$PM" in
        apt)    as_root apt-get update && as_root apt-get install -y $PKGS ;;
        pacman) as_root pacman -S --needed --noconfirm $PKGS ;;
        dnf)    as_root dnf install -y $PKGS ;;
        zypper) as_root zypper install -y $PKGS ;;
        apk)    as_root apk add $PKGS ;;
        xbps)   as_root xbps-install -Sy $PKGS ;;
        brew)   brew install $PKGS ;;
    esac
}

say "Checking build dependencies"
if ! check_deps; then
    detect_pm
    warn "missing:$MISSING"
    [ -n "$PM" ] || die "install a C compiler, make, ncurses (wide-char) and zlib development files, then run this again"
    case "$DEPS" in
        yes) install_deps ;;
        no)  die "install them with your package manager ($PM: $PKGS), or run with --deps" ;;
        ask)
            if [ -t 0 ]; then
                printf 'Install them now with %s (%s)? [y/N] ' "$PM" "$PKGS"
                read -r answer
                case "$answer" in [yY]*) install_deps ;; *) die "cannot build without them" ;; esac
            else
                die "missing dependencies; run with --deps to install them ($PM: $PKGS)"
            fi ;;
    esac
    [ -n "$CC" ] || for c in cc gcc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
    check_deps || die "dependencies are still missing:$MISSING (see $TMP/log)"
fi

# ---------- build & install ----------

JOBS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
say "Building with $CC"
make --no-print-directory -j"$JOBS" CC="$CC" >"$TMP/build.log" 2>&1 || { cat "$TMP/build.log" >&2; die "build failed"; }

say "Installing to $PREFIX"
maybe_root make --no-print-directory install PREFIX="$PREFIX" >/dev/null

case ":$PATH:" in
    *":$PREFIX/bin:"*) ;;
    *) warn "$PREFIX/bin is not in your PATH. Add this to your shell config:"
       printf '    export PATH="%s/bin:$PATH"          # bash/zsh\n' "$PREFIX"
       printf '    fish_add_path %s/bin                 # fish\n' "$PREFIX" ;;
esac

say "Installed: $PREFIX/bin/vimxel"
printf '    try it:   vimxel %s/share/doc/vimxel/budget.vxl\n' "$PREFIX"
printf '    help:     press F1 inside vimxel\n'
printf '    remove:   ./install.sh --uninstall%s\n' "$( [ "$PREFIX" = "$HOME/.local" ] && echo ' --user' || { [ "$PREFIX" = /usr/local ] || echo " --prefix $PREFIX"; } )"
