#!/bin/sh
# prep <bundle>...: clear the extended attributes (quarantine included) and ad-hoc re-sign, so a freshly
# built bundle opens without Gatekeeper complaints. Run after every build (POST_BUILD of MS2000R_app,
# MS2000R_Shim, MS2000R_AUShim) and usable by hand: cmake/macos/prep.sh build.nosync/MS2000R.app
# sudo only when the bundle is not ours (a build output always is; non-interactive builds cannot answer it).
set -e

prep() {
    if [ -O "$1" ] && [ -w "$1" ]; then SUDO=; else SUDO=sudo; fi
    $SUDO xattr -cr "$1"
    $SUDO xattr -r -d com.apple.quarantine "$1" 2>/dev/null || true   # already gone after -cr
    $SUDO codesign --force --sign - "$1"
}

[ $# -gt 0 ] || { echo "usage: $0 <bundle>..." >&2; exit 2; }
for b in "$@"; do
    [ -e "$b" ] || { echo "prep: $b not found" >&2; exit 1; }
    prep "$b"
    echo "prep: $b"
done
