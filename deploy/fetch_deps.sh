#!/bin/bash
# Download the two dependencies next to server.c, at the versions the server
# is tested with: STC's coroutine header (single-header build, checked against
# its SHA-256) and llhttp (a release tag, which contains the generated C
# sources). Update them on purpose: change the versions here, run the tests,
# commit. (Taking the latest STC broke the C++ build once: its coroutine
# macros changed in October 2026.)
set -e
cd "$(dirname "$0")/.."
STC_COMMIT=581b925fbeacea9c125e61c7a9e4f9a4721c2923
STC_SHA256=0be800a55482cf61660a4da4d0a8b904f043a9b53e335cbf5e75c67e7676a953
LLHTTP_TAG=release/v9.4.3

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
echo "dependencies ready: stc/coroutine.h (STC ${STC_COMMIT:0:10}), llhttp/ ($LLHTTP_TAG)"
