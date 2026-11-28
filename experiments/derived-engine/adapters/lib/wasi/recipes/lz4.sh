. /recipes/env.sh
unpack lz4 lz4-1.11.1.tar.gz
SRCS="lib/lz4.c lib/lz4hc.c lib/lz4frame.c lib/xxhash.c programs/lz4cli.c programs/lz4io.c programs/bench.c programs/lorem.c programs/threadpool.c programs/timefn.c programs/util.c"
F="-Ilib -Iprograms -DLZ4IO_MULTITHREAD=0 -DLZ4_DISABLE_ASM"
$CCW $WFLAGS $WCOMPAT $F $SRCS -o /out/lz4/lz4.wasm $WLIBS
gcc -O2 $F $SRCS -o /out/lz4/lz4.native
