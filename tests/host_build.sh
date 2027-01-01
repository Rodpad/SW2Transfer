#!/bin/sh
# Builds the servers for the Mac (with AddressSanitizer) into build-host/.
cd "$(dirname "$0")/.." && mkdir -p build-host && \
# ZSTD_TEST=1: with compressed transfers.
if [ "$ZSTD_TEST" = 1 ]; then clang -O3 -w -c third_party/zstd/zstd.c -o build-host/zstd.o; EXTRA="-DSW2_ZSTD build-host/zstd.o"; fi && \
clang++ -std=c++17 -g -O1 -Wall -fsanitize=address,undefined -o build-host/sw2transfer-host \
  tests/host_main.cpp source/net.cpp source/vfs.cpp source/sysfs.cpp source/zipstream.cpp source/http.cpp source/ftp.cpp source/ops.cpp source/auth.cpp $EXTRA
