. /recipes/env.sh
unpack bzip2 bzip2-1.0.8.tar.gz
SRCS="bzip2.c blocksort.c huffman.c crctable.c randtable.c compress.c decompress.c bzlib.c"
F="-D_FILE_OFFSET_BITS=64 -DBZ_UNIX=1"
$CCW $WFLAGS $WCOMPAT $F $SRCS -o /out/bzip2/bzip2.wasm $WLIBS
gcc -O2 -D_FILE_OFFSET_BITS=64 $SRCS -o /out/bzip2/bzip2.native
