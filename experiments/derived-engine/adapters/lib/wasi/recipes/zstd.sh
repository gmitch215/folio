. /recipes/env.sh
unpack zstd zstd-1.6.0.tar.gz
SRCS="$(ls lib/common/*.c lib/compress/*.c lib/decompress/*.c lib/dictBuilder/*.c) $(ls programs/*.c | grep -v -E 'windres')"
F="-Ilib -Ilib/common -Iprograms -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 -DZSTD_NOBENCH=0 -DDEBUGLEVEL=0"
$CCW $WFLAGS $WCOMPAT $F $SRCS -o /out/zstd/zstd.wasm $WLIBS
gcc -O2 $F $SRCS -o /out/zstd/zstd.native
