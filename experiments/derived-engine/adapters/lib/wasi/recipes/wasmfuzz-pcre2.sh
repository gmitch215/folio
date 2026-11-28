. /recipes/env.sh
mkdir -p /work/wf-pcre2 /out/wasmfuzz-pcre2 && cp -r /src/wf-pcre2 /work/wf-pcre2/src
T=/work/wf-pcre2
OPTS="-DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DPCRE2_BUILD_PCRE2_8=ON -DPCRE2_BUILD_PCRE2GREP=OFF -DPCRE2_BUILD_TESTS=OFF -DPCRE2_SUPPORT_JIT=OFF -DCMAKE_BUILD_TYPE=Release"
cmake -S $T/src -B $T/wasm -G Ninja -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W $OPTS > $T/wasm.cmake.log 2>&1 || tail -15 $T/wasm.cmake.log
ninja -C $T/wasm pcre2-8-static > $T/wasm.ninja.log 2>&1 || tail -15 $T/wasm.ninja.log
cmake -S $T/src -B $T/native -G Ninja $OPTS > $T/native.cmake.log 2>&1 || tail -15 $T/native.cmake.log
ninja -C $T/native pcre2-8-static > $T/native.ninja.log 2>&1 || tail -15 $T/native.ninja.log
LW=$(find $T/wasm -name 'libpcre2-8.a' | head -1)
LN=$(find $T/native -name 'libpcre2-8.a' | head -1)
echo "libs: $LW $LN"
$CCW $WFLAGS -mexec-model=reactor -I$T/wasm/interface -DPCRE2_STATIC -I/recipes/wf /recipes/wf/pcre2.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-pcre2/fuzz.wasm $WLIBS
gcc -O2 -I$T/native/interface -DPCRE2_STATIC -I/recipes/wf /recipes/wf/pcre2.c /recipes/wf/main.c $LN -o /out/wasmfuzz-pcre2/fuzz.native
