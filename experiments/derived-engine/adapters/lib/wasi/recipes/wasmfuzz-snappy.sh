. /recipes/env.sh
B=/work/wf2-snappy
T=$B/src
mkdir -p $B /out/wasmfuzz-snappy && cp -r /src/wf2-snappy $T
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DSNAPPY_BUILD_TESTS=OFF -DSNAPPY_BUILD_BENCHMARKS=OFF -DSNAPPY_FUZZING_BUILD=OFF"
cmake -S $T -B $B/wasm $CM -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W > $B/wasm.cmake.log 2>&1 || tail -15 $B/wasm.cmake.log
ninja -C $B/wasm snappy > $B/wasm.ninja.log 2>&1 || tail -15 $B/wasm.ninja.log
LW=$(find $B/wasm -name 'libsnappy.a' | head -1)
echo "lib: $LW"
# the native oracle is built on the host (the image has no C++ compiler)
$W/bin/clang++ --target=wasm32-wasip1 -O2 $WFLAGS $EH -mexec-model=reactor -fno-exceptions -I$T -I$B/wasm -I/recipes/wf2 -I/recipes/wf /recipes/wf2/snappy.cc $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-snappy/fuzz.wasm $WLIBS
