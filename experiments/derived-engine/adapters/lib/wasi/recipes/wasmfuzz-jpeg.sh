. /recipes/env.sh
B=/work/wf2-jpeg
T=$B/src
mkdir -p $B /out/wasmfuzz-jpeg /out/wf2-tools && cp -r /src/wf2-libjpeg-turbo $T
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_TURBOJPEG=ON -DWITH_SIMD=OFF -DWITH_JAVA=OFF -DWITH_TESTS=OFF -DWITH_FUZZ=OFF"
cmake -S $T -B $B/wasm $CM -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W -DWITH_TOOLS=OFF "-DCMAKE_C_FLAGS=$EH" > $B/wasm.cmake.log 2>&1 || tail -15 $B/wasm.cmake.log
ninja -C $B/wasm turbojpeg-static > $B/wasm.ninja.log 2>&1 || tail -15 $B/wasm.ninja.log
cmake -S $T -B $B/native $CM -DWITH_TOOLS=ON > $B/native.cmake.log 2>&1 || tail -15 $B/native.cmake.log
ninja -C $B/native cjpeg-static turbojpeg-static > $B/native.ninja.log 2>&1 || tail -15 $B/native.ninja.log
cp $(find $B/native -name 'cjpeg-static' -type f | head -1) /out/wf2-tools/cjpeg
LW=$(find $B/wasm -name 'libturbojpeg.a' | head -1)
LN=$(find $B/native -name 'libturbojpeg.a' | head -1)
echo "libs: $LW $LN"
$CCW $WFLAGS $EH -mexec-model=reactor -I$T/src -I/recipes/wf2 -I/recipes/wf /recipes/wf2/jpeg.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-jpeg/fuzz.wasm $WLIBS -lsetjmp
gcc -O2 -I$T/src -I$B/native -I/recipes/wf2 -I/recipes/wf /recipes/wf2/jpeg.c /recipes/wf/main.c $LN -lm -o /out/wasmfuzz-jpeg/fuzz.native
