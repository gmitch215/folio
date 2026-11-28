. /recipes/env.sh
mkdir -p /work/wf-stb /out/wasmfuzz-stb && cp -r /src/wf-stb /work/wf-stb/src
S=/work/wf-stb/src
$CCW $WFLAGS -mexec-model=reactor -I$S -I/recipes/wf /recipes/wf/stb.c \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-stb/fuzz.wasm $WLIBS
gcc -O2 -I$S -I/recipes/wf /recipes/wf/stb.c /recipes/wf/main.c -lm -o /out/wasmfuzz-stb/fuzz.native
