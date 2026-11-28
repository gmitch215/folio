. /recipes/env.sh
L=/src/lts-raw/MultiSource/Applications/obsequi
mkdir -p /work/llvm-obsequi /out/llvm-obsequi && cp $L/*.c $L/*.h /work/llvm-obsequi/ && cd /work/llvm-obsequi
D="-std=gnu17 -DCOUNTBITS16 -DLASTBIT16 -DCOUNTMOVES_TABLE -DTWO_STAGE_GENERATION -DHASHCODEBITS=23 -Wno-implicit-int"
$CCW $WFLAGS $D -I/recipes/llvm/inc *.c -o /out/llvm-obsequi/obsequi.wasm $WLIBS
gcc -O2 -w $D *.c -o /out/llvm-obsequi/obsequi.native
