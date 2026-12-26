#!/bin/sh
set -eu

identity=${1:--}
base="$HOME/Library/Application Support/LSM"
app="$base/LSMCapture.app"
stage="$PWD/LSMCapture.app"
# LSM's own signing identity. macOS ties the Screen Recording and Accessibility permissions to
# the signature: an ad-hoc signature changes with every build, this one stays, so a rebuild
# keeps the permissions. Its keychain has a fixed password, so SSH sessions can unlock it.
keychain="$HOME/Library/Keychains/lsm-signing.keychain-db"
name="LSM Capture Signing"
tmp=""
partial_keychain=""
cleanup() {
    # Not `[ ... ] && rm`: a false test as the last command would make a successful run exit 1.
    if [ -n "$tmp" ]; then rm -rf "$tmp"; fi
    if [ -n "$partial_keychain" ]; then rm -f "$partial_keychain"; fi
}
trap cleanup EXIT

if [ "$identity" = "-" ]; then
    if [ ! -f "$keychain" ]; then
        tmp=$(mktemp -d)
        chmod 700 "$tmp"
        openssl req -x509 -newkey rsa:2048 -nodes -keyout "$tmp/k.pem" -out "$tmp/c.pem" -days 7300 \
            -subj "/CN=$name" -addext "extendedKeyUsage=critical,codeSigning" \
            -addext "keyUsage=critical,digitalSignature" -addext "basicConstraints=critical,CA:false" 2>/dev/null
        openssl pkcs12 -export -inkey "$tmp/k.pem" -in "$tmp/c.pem" -out "$tmp/id.p12" -passout pass:lsm
        mkdir -p "$(dirname "$keychain")"
        partial_keychain="$keychain"
        security create-keychain -p lsm "$keychain"
        security set-keychain-settings "$keychain"
        security import "$tmp/id.p12" -k "$keychain" -P lsm -T /usr/bin/codesign >/dev/null
        security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k lsm "$keychain" >/dev/null
        partial_keychain=""
        rm -rf "$tmp"
        tmp=""
    fi
    security unlock-keychain -p lsm "$keychain"
    # codesign looks up identities in the search list only.
    if ! security list-keychains -d user | grep -q lsm-signing; then
        eval "set -- $(security list-keychains -d user | tr '\n' ' ')"
        security list-keychains -d user -s "$@" "$keychain"
    fi
    if security find-identity -v -p codesigning "$keychain" | grep -q "\"$name\""; then
        identity=$name
    else
        echo "Signing ad hoc: macOS does not trust \"$name\" yet, so every rebuild needs the permissions again."
        echo "To trust it once, run in Terminal in macOS:"
        echo "  security find-certificate -c \"$name\" -p \"$keychain\" > /tmp/lsm.pem && security add-trusted-cert -r trustRoot -p codeSign -k \"$keychain\" /tmp/lsm.pem"
    fi
fi

mkdir -p "$stage/Contents/MacOS" "$base"
cp Info.plist "$stage/Contents/Info.plist"
xcrun swiftc -swift-version 6 -O *.swift -o "$stage/Contents/MacOS/LSMCapture"
if [ "$identity" = "-" ]; then
    codesign --force --sign - --identifier org.lsm.capture "$stage"
else
    codesign --force --sign "$identity" --identifier org.lsm.capture "$stage"
fi
codesign --verify "$stage"
# The running helper holds the old build; LSM opens the new one when it connects.
pkill -u "$(id -u)" -x LSMCapture 2>/dev/null && sleep 0.5 || true
/usr/bin/ditto "$stage" "$app"

# Start at login, so the helper is ready when LSM connects instead of starting then.
agent="$HOME/Library/LaunchAgents/org.lsm.capture.plist"
mkdir -p "$HOME/Library/LaunchAgents"
cat > "$agent" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>org.lsm.capture</string>
  <key>ProgramArguments</key><array><string>/usr/bin/open</string><string>-g</string><string>$app</string></array>
  <key>RunAtLoad</key><true/>
  <key>LimitLoadToSessionType</key><string>Aqua</string>
</dict>
</plist>
EOF

open -g "$app" --args --request
echo "Signed as: $(codesign -dv --verbose=2 "$app" 2>&1 | sed -n 's/^Authority=//p' | head -1)"
echo 'If macOS asks, allow LSMCapture in Screen & System Audio Recording and Accessibility.'
