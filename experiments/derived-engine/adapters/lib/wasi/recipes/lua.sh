. /recipes/env.sh
unpack lua lua-5.4.8.tar.gz && cd src
SRCS=$(ls *.c | grep -v -E '^luac.c$')
$CCW $WFLAGS $EH -DL_tmpnam=32 $SRCS /recipes/wasi_shim.c -o /out/lua/lua.wasm $WLIBS -lsetjmp
gcc -O2 -DLUA_USE_POSIX $SRCS -lm -o /out/lua/lua.native
