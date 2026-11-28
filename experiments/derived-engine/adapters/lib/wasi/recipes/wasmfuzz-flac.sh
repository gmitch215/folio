. /recipes/env.sh
B=/work/wf2-flac
T=$B/src
mkdir -p $B /out/wasmfuzz-flac /out/wf2-tools && cp -r /src/wf2-flac $T
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DWITH_OGG=OFF -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF -DBUILD_DOCS=OFF -DBUILD_CXXLIBS=OFF -DINSTALL_MANPAGES=OFF"
cmake -S $T -B $B/wasm $CM -DBUILD_PROGRAMS=OFF "-DCMAKE_C_FLAGS=-include /recipes/wasi_compat.h" -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W > $B/wasm.cmake.log 2>&1 || tail -15 $B/wasm.cmake.log
ninja -C $B/wasm FLAC > $B/wasm.ninja.log 2>&1 || tail -15 $B/wasm.ninja.log
cmake -S $T -B $B/native $CM -DBUILD_PROGRAMS=ON > $B/native.cmake.log 2>&1 || tail -15 $B/native.cmake.log
ninja -C $B/native FLAC flac > $B/native.ninja.log 2>&1 || tail -15 $B/native.ninja.log
cp $B/native/src/flac/flac /out/wf2-tools/flac
LW=$(find $B/wasm -name 'libFLAC.a' | head -1)
LN=$(find $B/native -name 'libFLAC.a' | head -1)
echo "libs: $LW $LN"
$CCW $WFLAGS -mexec-model=reactor -I$T/include -I/recipes/wf2 -I/recipes/wf /recipes/wf2/flac.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-flac/fuzz.wasm $WLIBS
gcc -O2 -I$T/include -I/recipes/wf2 -I/recipes/wf /recipes/wf2/flac.c /recipes/wf/main.c $LN -lm -o /out/wasmfuzz-flac/fuzz.native
