. /recipes/env.sh
unpack expat expat-2.11.0.tar.gz
mkdir -p /work/expat/bw && cd /work/expat/bw
cmake -G Ninja -DWASI_SDK_PREFIX=$W -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS="$WFLAGS" -DCMAKE_EXE_LINKER_FLAGS="$WLIBS" -DEXPAT_SHARED_LIBS=OFF -DEXPAT_BUILD_TESTS=OFF -DEXPAT_BUILD_DOCS=OFF -DEXPAT_BUILD_EXAMPLES=OFF -DEXPAT_BUILD_FUZZERS=OFF -DEXPAT_DTD=ON -DEXPAT_WITH_LIBBSD=OFF -DEXPAT_DEV_URANDOM=OFF -DEXPAT_GETRANDOM=OFF .. 2>&1 | tail -3
ninja xmlwf 2>&1 | tail -5
cp xmlwf/xmlwf /out/expat/xmlwf.wasm 2> /dev/null || cp xmlwf /out/expat/xmlwf.wasm
mkdir -p /work/expat/bn && cd /work/expat/bn
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DEXPAT_SHARED_LIBS=OFF -DEXPAT_BUILD_TESTS=OFF -DEXPAT_BUILD_DOCS=OFF -DEXPAT_BUILD_EXAMPLES=OFF .. 2>&1 | tail -1
ninja xmlwf 2>&1 | tail -2
cp xmlwf/xmlwf /out/expat/xmlwf.native 2> /dev/null || cp xmlwf /out/expat/xmlwf.native
