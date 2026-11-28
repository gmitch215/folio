. /recipes/env.sh
mkdir -p /work/wf-cmark /out/wasmfuzz-cmark && cp -r /src/wf-cmark-gfm /work/wf-cmark/src
T=/work/wf-cmark
OPTS="-DCMARK_TESTS=OFF -DCMARK_SHARED=OFF -DCMARK_STATIC=ON -DCMARK_LIB_FUZZER=OFF -DCMARK_FUZZ_QUADRATIC=OFF -DCMAKE_BUILD_TYPE=Release"
cmake -S $T/src -B $T/wasm -G Ninja -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W $OPTS > $T/wasm.cmake.log 2>&1 || tail -15 $T/wasm.cmake.log
ninja -C $T/wasm libcmark-gfm_static > $T/wasm.ninja.log 2>&1 || tail -15 $T/wasm.ninja.log
cmake -S $T/src -B $T/native -G Ninja $OPTS > $T/native.cmake.log 2>&1 || tail -15 $T/native.cmake.log
ninja -C $T/native libcmark-gfm_static > $T/native.ninja.log 2>&1 || tail -15 $T/native.ninja.log
LW=$(find $T/wasm -name 'libcmark-gfm*.a' ! -name '*extensions*' | head -1)
LN=$(find $T/native -name 'libcmark-gfm*.a' ! -name '*extensions*' | head -1)
echo "libs: $LW $LN"
I="-I$T/src/src -I$T/src/extensions -I$T/wasm/src -I$T/native/src"
$CCW $WFLAGS -mexec-model=reactor $I -I/recipes/wf /recipes/wf/cmark.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-cmark/fuzz.wasm $WLIBS
gcc -O2 $I -I/recipes/wf /recipes/wf/cmark.c /recipes/wf/main.c $LN -o /out/wasmfuzz-cmark/fuzz.native
