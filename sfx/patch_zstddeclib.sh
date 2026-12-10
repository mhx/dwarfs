#!/bin/sh

# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

set -eu

ZSTD=$1

if grep -q '^#define ZSTD_LITBUFFER_CAN_SPLIT' "$ZSTD"; then
  echo "$0: $ZSTD is already patched" >&2
  exit 0
fi

sed -i \
  -e 's/^#define ZSTD_LITBUFFEREXTRASIZE .*$/&\n\n\#define ZSTD_LITBUFFER_CAN_SPLIT (ZSTD_LITBUFFEREXTRASIZE < ZSTD_BLOCKSIZE_MAX)/' \
  -e 's/} else if (litSize <= ZSTD_LITBUFFEREXTRASIZE) {/} else if (!ZSTD_LITBUFFER_CAN_SPLIT || litSize <= ZSTD_LITBUFFEREXTRASIZE) {/' \
  -e 's/dctx->litBufferLocation == ZSTD_split/(ZSTD_LITBUFFER_CAN_SPLIT \&\& dctx->litBufferLocation == ZSTD_split)/g' \
  "$ZSTD"

grep -q '^#define ZSTD_LITBUFFER_CAN_SPLIT' "$ZSTD" || { echo "$0: define not inserted" >&2; exit 1; }

grep -q '!ZSTD_LITBUFFER_CAN_SPLIT || litSize <= ZSTD_LITBUFFEREXTRASIZE' "$ZSTD" || { echo "$0: allocator not patched" >&2; exit 1; }

if grep 'dctx->litBufferLocation == ZSTD_split' "$ZSTD" | grep -qv 'ZSTD_LITBUFFER_CAN_SPLIT && dctx->litBufferLocation'; then
  echo "$0: unpatched split check left" >&2; exit 1
fi
