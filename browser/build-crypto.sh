#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build just the upstream crypto objects used by the RV browser prover.
set -euo pipefail
cd "$(dirname "$0")/.."
script="$PWD/browser/build-crypto.sh"
root="$PWD/build/rv-web/crypto"
mkdir -p "$root"
cd "$root"

name=openssl-3.5.9
sum=603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a
if [[ ! -f "$name.tar.gz" ]]; then
  curl --proto '=https' --proto-redir '=https' --fail --location --retry 2 \
    --output "$name.tar.gz.part" \
    "https://github.com/openssl/openssl/releases/download/$name/$name.tar.gz"
  mv "$name.tar.gz.part" "$name.tar.gz"
fi
echo "$sum  $name.tar.gz" | shasum -a 256 -c -
if [[ -f librvcrypto.a && librvcrypto.a -nt "$script" &&
      -f "$name/include/openssl/configuration.h" ]]; then
  exit 0
fi

tar -xf "$name.tar.gz"
cd "$name"
# Wasm32 uses the ILP32 data model. The library has no global provider,
# sockets, file handles or thread state. Each call owns its crypto contexts.
CC=emcc AR=emar RANLIB=emranlib perl ./Configure linux-generic32 \
  no-shared no-asm no-tests no-apps no-docs no-dso no-module no-engine \
  no-sock no-stdio no-ui-console no-async no-secure-memory no-autoload-config \
  --prefix="$root/install" > "$root/config.log"
make -j4 build_generated > "$root/headers.log"
for file in crypto/sha/sha256.c crypto/aes/aes_core.c crypto/modes/ctr128.c crypto/mem_clr.c; do
  emcc -O3 -DNDEBUG -pthread -I. -Iinclude -Icrypto -c "$file" \
    -o "$root/$(basename "$file" .c).o"
done
cd "$root"
emar rcs librvcrypto.a sha256.o aes_core.o ctr128.o mem_clr.o
