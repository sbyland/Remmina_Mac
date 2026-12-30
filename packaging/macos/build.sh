#!/bin/bash
# Build Remmina.app for Apple silicon Macs (macOS 27) using Homebrew libraries.
#   packaging/macos/build.sh             build dist/Remmina.app
#   packaging/macos/build.sh --install   also copy it to /Applications
#   --test                               also run the tests (see tests/README.md)
#   --skip-deps                          do not run "brew install"
set -euo pipefail

die() { echo "error: $*" >&2; exit 1; }

INSTALL=0
DEPS=1
TEST=OFF
for arg in "$@"; do
	case "$arg" in
	--install) INSTALL=1 ;;
	--skip-deps) DEPS=0 ;;
	--test) TEST=ON ;;
	*) die "unknown option: $arg" ;;
	esac
done

[ "$(uname -s)" = Darwin ] || die "this script must run on a Mac"
[ "$(uname -m)" = arm64 ] || die "an Apple silicon Mac is required (and a native, non-Rosetta terminal)"
xcode-select -p >/dev/null 2>&1 || die "Command Line Tools are missing. Run: xcode-select --install"

BREW=$(command -v brew || true)
[ -n "$BREW" ] || BREW=/opt/homebrew/bin/brew
[ -x "$BREW" ] || die "Homebrew is missing. Install it from https://brew.sh"

SRC=$(cd "$(dirname "$0")/../.." && pwd -P)
case "$SRC" in
*[[:space:]]*) die "Remmina cannot be built from a path containing spaces: $SRC" ;;
esac
BUILD="$SRC/build-macos"
STAGE="$BUILD/stage"
APP="$SRC/dist/Remmina.app"
PREFIX=$("$BREW" --prefix)
OS_MAJOR=$(sw_vers -productVersion | cut -d. -f1)
export PATH="$PREFIX/bin:$PATH"

if [ "$INSTALL" = 1 ] && pgrep -x Remmina >/dev/null; then
	die "Remmina is still running, so the new version would not be used. Quit it first: pkill -x Remmina"
fi

if [ "$DEPS" = 1 ]; then
	echo "==> Installing libraries with Homebrew"
	"$BREW" install cmake ninja pkgconf gettext gtk+3 vte3 freerdp spice-gtk \
		spice-protocol curl libssh libvncserver json-glib libsodium libgcrypt \
		openssl@4 pcre2 librsvg adwaita-icon-theme hicolor-icon-theme \
		gsettings-desktop-schemas
fi
OPENSSL=$("$BREW" --prefix openssl@4)
CURL=$("$BREW" --prefix curl)

VERSION=$(sed -n 's/^ *VERSION \([0-9][0-9.]*\).*/\1/p' "$SRC/CMakeLists.txt" | head -1)
[ -n "$VERSION" ] || die "cannot read the version from CMakeLists.txt"
REVISION=$(git -C "$SRC" rev-parse --short HEAD 2>/dev/null || echo macos)

echo "==> Building Remmina $VERSION for macOS $OS_MAJOR"
export MACOSX_DEPLOYMENT_TARGET="$OS_MAJOR.0"
export PKG_CONFIG_PATH="$OPENSSL/lib/pkgconfig:$CURL/lib/pkgconfig:$PREFIX/lib/pkgconfig:$PREFIX/share/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
rm -rf "$BUILD"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
	-DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_INSTALL_PREFIX="$STAGE" \
	-DCMAKE_INSTALL_LIBDIR=lib \
	-DCMAKE_PREFIX_PATH="$CURL;$PREFIX" \
	-DREMMINA_DEPS_PREFIX="$PREFIX" \
	-DOPENSSL_ROOT_DIR="$OPENSSL" \
	-DREMMINA_GIT_REVISION="$REVISION" \
	-DWITH_MACOS_BUNDLE=ON \
	-DWITH_TESTS="$TEST" \
	-DWITH_FREERDP3=ON \
	-DHAVE_LIBAPPINDICATOR=OFF \
	-DWITH_LIBSECRET=OFF \
	-DWITH_PYTHONLIBS=OFF \
	-DWITH_WWW=OFF \
	-DWITH_CUPS=OFF \
	-DWITH_ICON_CACHE=OFF \
	-DWITH_UPDATE_DESKTOP_DB=OFF
cmake --build "$BUILD" -- -k 0
cmake --install "$BUILD" >/dev/null

if [ "$TEST" = ON ]; then
	echo "==> Running the tests"
	python3 -m venv "$BUILD/venv"
	"$BUILD/venv/bin/pip" -q install -r "$SRC/tests/requirements.txt"
	# Called directly, so that missing packages count as a failure and not as skipped
	"$BUILD/src/remmina-tests" units || die "the unit tests failed"
	"$BUILD/venv/bin/python" "$SRC/tests/run_transfer_tests.py" "$BUILD/src/remmina-tests" || die "the transfer tests failed"
fi

echo "==> Assembling Remmina.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$STAGE/bin/remmina" "$APP/Contents/MacOS/Remmina"
cp -R "$STAGE/lib" "$STAGE/share" "$APP/Contents/Resources/"
sed -e "s/@VERSION@/$VERSION/g" -e "s/@MINOS@/$OS_MAJOR.0/g" \
	"$SRC/packaging/macos/Info.plist.in" >"$APP/Contents/Info.plist"
plutil -lint "$APP/Contents/Info.plist" >/dev/null

ICONS="$BUILD/Remmina.iconset"
PNG="$SRC/data/desktop/512x512/apps/org.remmina.Remmina.png"
mkdir -p "$ICONS"
for s in 16 32 128 256; do
	sips -z $s $s "$PNG" --out "$ICONS/icon_${s}x${s}.png" >/dev/null
	sips -z $((s * 2)) $((s * 2)) "$PNG" --out "$ICONS/icon_${s}x${s}@2x.png" >/dev/null
done
sips -z 512 512 "$PNG" --out "$ICONS/icon_512x512.png" >/dev/null
iconutil -c icns "$ICONS" -o "$APP/Contents/Resources/Remmina.icns"

find "$APP/Contents/Resources/lib" -name '*.so' -exec codesign --force --sign - {} \;
codesign --force --sign - "$APP"
codesign --verify --strict "$APP"

echo "==> Checking that every protocol loads"
PLUGINS=$("$APP/Contents/MacOS/Remmina" --full-version 2>&1) || die "Remmina does not start:
$PLUGINS"
for p in RDP VNC SPICE; do
	grep -q "^$p " <<<"$PLUGINS" || die "the $p plugin did not load:
$PLUGINS"
	echo "    $p ok"
done
# SSH, SFTP, SCP and FTP are compiled into the executable rather than loaded as plugins
LINKED=$(otool -L "$APP/Contents/MacOS/Remmina")
for l in libssh libvte libcurl; do
	grep -q "/$l" <<<"$LINKED" || die "Remmina was built without $l, so SSH or FTP would not work"
done
"$CURL/bin/curl" --version | grep -q ' ftps ' || die "this curl cannot do FTP over TLS"
echo "    SSH, SFTP, SCP, FTP, FTPES and FTPS ok"
grep -m1 "Running with libfreerdp" <<<"$PLUGINS" || true

if [ "$INSTALL" = 1 ]; then
	rm -rf /Applications/Remmina.app
	ditto "$APP" /Applications/Remmina.app
	APP=/Applications/Remmina.app
fi
echo "==> Done: $APP"
