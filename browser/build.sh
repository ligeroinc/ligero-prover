#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
cd "$(dirname "$0")/.."
dest=build/rv-web
mkdir -p "$dest/deps"
if [[ ! -e "$dest/deps/boost" ]]; then
    ln -s "${BOOST_INCLUDE:-$(brew --prefix)/include}/boost" "$dest/deps/boost"
fi
if [[ ! -f "$dest/cache/sysroot/include/stdlib.h" ]]; then
    mkdir -p "$dest/cache"
    cp -R "$(em-config CACHE)/." "$dest/cache/"
fi
export EM_CACHE="$PWD/$dest/cache"
bash browser/build-crypto.sh
# Eight reusable workers plus a worker for initial execution, which exits
# before proving starts. Reserve it until the controlling JS turn returns.
em++ -std=c++20 -pthread -O3 -fwasm-exceptions -DNDEBUG -DLIGERO_BATCH_WEBGPU \
    -Iinclude -Ibrowser -I"$dest/crypto/openssl-3.5.9/include" -isystem "$dest/deps" \
    src/rv_{machine,trace,isa,field,circuit,protocol,team}.cpp browser/rv_web.cpp \
    "$dest/crypto/librvcrypto.a" --no-entry -sPTHREAD_POOL_SIZE=9 -sPTHREAD_POOL_SIZE_STRICT=2 \
    -sMODULARIZE -sEXPORT_ES6 -sENVIRONMENT=worker -sINITIAL_MEMORY=704MB \
    -sSTACK_SIZE=2MB -sDEFAULT_PTHREAD_STACK_SIZE=1MB \
    -sEXPORTED_FUNCTIONS=_malloc,_free -sEXPORTED_RUNTIME_METHODS=HEAPU8 \
    -o "$dest/rv.mjs"
