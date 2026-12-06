#!/bin/bash
# Download the dependencies next to server.c, at the versions the server is
# tested with: STC's coroutine header (single-header build, checked against
# its SHA-256), llhttp (a release tag, which contains the generated C
# sources), and yyjson for the optional JSON reader (-DHTTP_YYJSON; its two
# files checked against their SHA-256). Update them on purpose: change the versions here, run the tests,
# commit. (Taking the latest STC broke the C++ build once: its coroutine
# macros changed in October 2026.)
set -e
cd "$(dirname "$0")/.."
STC_COMMIT=581b925fbeacea9c125e61c7a9e4f9a4721c2923
STC_SHA256=0be800a55482cf61660a4da4d0a8b904f043a9b53e335cbf5e75c67e7676a953
LLHTTP_TAG=release/v9.4.3
YYJSON_TAG=0.13.0
YYJSON_C_SHA256=d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e
YYJSON_H_SHA256=ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca

mkdir -p stc
if [ ! -f stc/coroutine.h ]; then
    curl -sSfLo stc/coroutine.h \
        "https://raw.githubusercontent.com/stclib/stcsingle/$STC_COMMIT/stc/coroutine.h"
fi
if command -v sha256sum > /dev/null; then
    echo "$STC_SHA256  stc/coroutine.h" | sha256sum -c --quiet - \
        || { echo "stc/coroutine.h is not the pinned version (delete it to download it again)"; exit 1; }
fi
[ -d llhttp ] || git clone -q --depth 1 --branch "$LLHTTP_TAG" https://github.com/nodejs/llhttp.git

mkdir -p yyjson
for f in yyjson.c yyjson.h; do
    [ -f yyjson/$f ] || curl -sSfLo yyjson/$f "https://raw.githubusercontent.com/ibireme/yyjson/$YYJSON_TAG/src/$f"
done
if command -v sha256sum > /dev/null; then
    printf '%s  yyjson/yyjson.c\n%s  yyjson/yyjson.h\n' "$YYJSON_C_SHA256" "$YYJSON_H_SHA256" | sha256sum -c --quiet - \
        || { echo "yyjson/ is not the pinned version (delete it to download it again)"; exit 1; }
fi
echo "dependencies ready: stc/coroutine.h (STC ${STC_COMMIT:0:10}), llhttp/ ($LLHTTP_TAG), yyjson/ ($YYJSON_TAG)"
