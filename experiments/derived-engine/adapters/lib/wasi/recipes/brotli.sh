. /recipes/env.sh
unpack brotli brotli-1.2.1.tar.gz
SRCS="$(ls c/common/*.c c/dec/*.c c/enc/*.c) c/tools/brotli.c"
F="-Ic/include"
$CCW $WFLAGS $WCOMPAT $F $SRCS -o /out/brotli/brotli.wasm $WLIBS
gcc -O2 $F $SRCS -lm -o /out/brotli/brotli.native
