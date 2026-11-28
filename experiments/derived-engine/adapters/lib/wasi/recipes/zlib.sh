. /recipes/env.sh
unpack zlib zlib-1.4.tar.gz
SRCS=$(ls *.c | grep -v -E '^(example|minigzip|infcover|zpipe)')
MG=$(find . -name minigzip.c | head -1)
$CCW $WFLAGS -I. -DHAVE_UNISTD_H -DHAVE_STDARG_H $SRCS $MG -o /out/zlib/minigzip.wasm $WLIBS
gcc -O2 -I. -DHAVE_UNISTD_H -DHAVE_STDARG_H $SRCS $MG -o /out/zlib/minigzip.native
