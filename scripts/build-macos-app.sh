#!/bin/sh
# Build the /Applications app bundle the LaunchAgent runs. macOS Local
# Network privacy needs a stable app identity; a bare Rust binary under
# target/release gets denied as an unidentified background executable.
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
APP="${1:-/Applications/Solar Push Server.app}"
BINARY="$ROOT/server/target/release/solar-push-server"
PLIST_SRC="$ROOT/macos/SolarPushServer-Info.plist"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister

[ -x "$BINARY" ] || {
    echo "missing $BINARY — run: just build-release" >&2
    exit 1
}

identity=$(security find-identity -v -p codesigning 2>/dev/null \
    | sed -n 's/.*"\(Developer ID Application:[^"]*\)".*/\1/p' | head -n 1)
[ -n "$identity" ] || {
    echo "no Developer ID Application signing identity found — cannot build an app macOS can grant Local Network access" >&2
    exit 1
}

mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$BINARY" "$APP/Contents/MacOS/solar-push-server-bin"
cp "$PLIST_SRC" "$APP/Contents/Info.plist"

# Keep the checkout path as data, not shell source, so $, backticks, and
# quotes are not reinterpreted when the launcher runs.
printf '%s\n' "$ROOT" > "$APP/Contents/Resources/repo-root"
cat > "$APP/Contents/MacOS/solar-push-server" <<'LAUNCHER'
#!/bin/sh
set -eu
ROOT="$(cat "$(dirname "$0")/../Resources/repo-root")"
cd "$ROOT/server"
exec "$(dirname "$0")/solar-push-server-bin" "$@"
LAUNCHER
chmod +x "$APP/Contents/MacOS/solar-push-server"

plutil -lint "$APP/Contents/Info.plist" >/dev/null
codesign --force --sign "$identity" \
    --identifier com.johnolson.waveshare-solar-server "$APP"
"$LSREGISTER" -f "$APP"
echo "built $APP"
