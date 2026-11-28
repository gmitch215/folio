. /recipes/env.sh
B=/work/wf2-xml
T=$B/src
mkdir -p $B /out/wasmfuzz-xml && cp -r /src/wf2-libxml2 $T
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_PROGRAMS=OFF -DLIBXML2_WITH_ZLIB=OFF -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ICONV=OFF -DLIBXML2_WITH_ICU=OFF -DLIBXML2_WITH_THREADS=OFF -DLIBXML2_WITH_HTTP=OFF -DLIBXML2_WITH_DEBUG=OFF"
cmake -S $T -B $B/wasm $CM -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W > $B/wasm.cmake.log 2>&1 || tail -15 $B/wasm.cmake.log
ninja -C $B/wasm > $B/wasm.ninja.log 2>&1 || tail -15 $B/wasm.ninja.log
cmake -S $T -B $B/native $CM > $B/native.cmake.log 2>&1 || tail -15 $B/native.cmake.log
ninja -C $B/native > $B/native.ninja.log 2>&1 || tail -15 $B/native.ninja.log
LW=$(find $B/wasm -name 'libxml2*.a' | head -1)
LN=$(find $B/native -name 'libxml2*.a' | head -1)
echo "libs: $LW $LN"
$CCW $WFLAGS -mexec-model=reactor -I$T/include -I$B/wasm -I/recipes/wf2 -I/recipes/wf /recipes/wf2/xml.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-xml/fuzz.wasm $WLIBS
gcc -O2 -I$T/include -I$B/native -I/recipes/wf2 -I/recipes/wf /recipes/wf2/xml.c /recipes/wf/main.c $LN -lm -o /out/wasmfuzz-xml/fuzz.native
