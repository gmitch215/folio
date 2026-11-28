# sourced by every recipe inside folio-wasi-sdk:34 (sources in /src, scratch in /work, results in /out)
W=/opt/wasi-sdk
CCW="$W/bin/clang --target=wasm32-wasip1 -O2"
WFLAGS="-D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS -D_WASI_EMULATED_MMAN -D_WASI_EMULATED_GETPID"
WCOMPAT="-include /recipes/wasi_compat.h"
WLIBS="-lwasi-emulated-signal -lwasi-emulated-process-clocks -lwasi-emulated-mman -lwasi-emulated-getpid"
EH="-mllvm -wasm-enable-sjlj -mexception-handling -mllvm -wasm-use-legacy-eh=false"
unpack() { mkdir -p /work/$1 /out/$1 && tar -xzf /src/$2 -C /work/$1 --strip-components=1 && cd /work/$1; }
