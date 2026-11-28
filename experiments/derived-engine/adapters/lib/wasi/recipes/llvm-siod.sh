. /recipes/env.sh
L=/src/lts-raw/MultiSource/Applications/siod
mkdir -p /work/llvm-siod /out/llvm-siod && cp $L/*.c $L/*.h /work/llvm-siod/ && cd /work/llvm-siod
# wasi's dirent has no d_namlen; both builds use strlen(d_name) so the native golden matches
sed -i 's/namlen = r->d_namlen;/namlen = strlen(r->d_name);/' slibu.c
D="-D__USE_MISC -D__USE_GNU -D__USE_SVID -D__USE_XOPEN_EXTENDED -D__USE_XOPEN -Wno-implicit-function-declaration -Wno-implicit-int -Wno-int-conversion"
SRCS="siod.c slib.c sliba.c slibu.c trace.c"
$CCW $WFLAGS $EH $D -I/recipes/llvm/inc -include /recipes/llvm/compat.h $SRCS /recipes/llvm/stubs.c -o /out/llvm-siod/siod.wasm $WLIBS -lm
gcc -O2 -w $D $SRCS -lm -o /out/llvm-siod/siod.native
