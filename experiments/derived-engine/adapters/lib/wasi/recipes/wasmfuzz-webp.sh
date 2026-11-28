. /recipes/env.sh
B=/work/wf2-webp
T=$B/src
mkdir -p $B /out/wasmfuzz-webp /out/wf2-tools && cp -r /src/wf2-libwebp $T
CM="-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DWEBP_BUILD_ANIM_UTILS=OFF -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_VWEBP=OFF -DWEBP_BUILD_WEBPINFO=OFF -DWEBP_BUILD_WEBPMUX=OFF -DWEBP_BUILD_EXTRAS=OFF -DWEBP_BUILD_LIBWEBPMUX=OFF -DWEBP_BUILD_WEBP_JS=OFF"
cmake -S $T -B $B/wasm $CM -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DWASI_SDK_PREFIX=$W -DWEBP_BUILD_CWEBP=OFF -DWEBP_BUILD_DWEBP=OFF > $B/wasm.cmake.log 2>&1 || tail -15 $B/wasm.cmake.log
ninja -C $B/wasm webpdecoder > $B/wasm.ninja.log 2>&1 || tail -15 $B/wasm.ninja.log
cmake -S $T -B $B/native $CM -DWEBP_ENABLE_SIMD=OFF -DWEBP_BUILD_CWEBP=ON -DWEBP_BUILD_DWEBP=OFF > $B/native.cmake.log 2>&1 || tail -15 $B/native.cmake.log
ninja -C $B/native cwebp webpdecoder > $B/native.ninja.log 2>&1 || tail -15 $B/native.ninja.log
cp $B/native/cwebp /out/wf2-tools/cwebp
LW=$(find $B/wasm -name 'libwebpdecoder.a' | head -1)
LN=$(find $B/native -name 'libwebpdecoder.a' | head -1)
echo "libs: $LW $LN"
$CCW $WFLAGS -mexec-model=reactor -I$T/src -I/recipes/wf2 -I/recipes/wf /recipes/wf2/webp.c $LW \
	-Wl,--export=LLVMFuzzerTestOneInput -Wl,--export=malloc -Wl,--export=free -o /out/wasmfuzz-webp/fuzz.wasm $WLIBS
gcc -O2 -I$T/src -I/recipes/wf2 -I/recipes/wf /recipes/wf2/webp.c /recipes/wf/main.c $LN -lm -o /out/wasmfuzz-webp/fuzz.native
# the oracle is the scalar build: the SSE2 decoder path differs from the C path the wasm build uses on some lossy inputs
