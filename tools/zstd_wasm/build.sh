#!/bin/sh
# Builds romfs/web/zstd.wasm.gz (the web page's compressor) from third_party/zstd.
# Needs clang with the wasm32 target and wasm-ld (LLVM 16 or later). The result
# is kept in the repository, so a normal build of SW2Transfer doesn't need them.
set -e
cd "$(dirname "$0")"
clang --target=wasm32 -O2 -nostdlib -ffreestanding -fvisibility=hidden -mbulk-memory \
  -isystem include -DNDEBUG -DZSTD_NO_TRACE -D__EMSCRIPTEN__ \
  -DZSTD_EXCLUDE_DFAST_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_GREEDY_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_LAZY_BLOCK_COMPRESSOR \
  -DZSTD_EXCLUDE_LAZY2_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_BTLAZY2_BLOCK_COMPRESSOR -DZSTD_EXCLUDE_BTOPT_BLOCK_COMPRESSOR \
  -DZSTD_EXCLUDE_BTULTRA_BLOCK_COMPRESSOR \
  -ffunction-sections -fdata-sections -w \
  -Wl,--no-entry -Wl,--gc-sections -Wl,--strip-all -Wl,-z,stack-size=262144 -Wl,--initial-memory=1048576 \
  -o zstd.wasm pack.c ../../third_party/zstd/zstd.c
# Kept gzipped (a third of the size): the Switch sends it as it is and the browser unpacks it.
gzip -9nc zstd.wasm > ../../romfs/web/zstd.wasm.gz && rm zstd.wasm
ls -l ../../romfs/web/zstd.wasm.gz
