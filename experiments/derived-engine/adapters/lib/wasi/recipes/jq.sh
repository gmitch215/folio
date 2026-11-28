. /recipes/env.sh
unpack jq jq-1.8.2.tar.gz
mkdir -p /work/jq-w /work/jq-n && cd /work/jq-w
CC="$CCW $WFLAGS $WCOMPAT" LIBS="$WLIBS" /work/jq/configure --host=wasm32-wasi --disable-docs --disable-shared --enable-static --enable-all-static --with-oniguruma=builtin --disable-maintainer-mode --disable-valgrind > configure.log 2>&1 || tail -20 configure.log
make -j4 > make.log 2>&1 || grep -m8 -E "error|Error" make.log
cp jq /out/jq/jq.wasm
cd /work/jq-n && /work/jq/configure --disable-docs --disable-shared --enable-static --with-oniguruma=builtin --disable-maintainer-mode --disable-valgrind > configure.log 2>&1 && make -j4 > make.log 2>&1
cp jq /out/jq/jq.native
