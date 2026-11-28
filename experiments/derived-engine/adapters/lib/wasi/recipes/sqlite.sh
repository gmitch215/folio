. /recipes/env.sh
mkdir -p /work/sqlite /out/sqlite && cd /work/sqlite && python3 -c "import zipfile; zipfile.ZipFile('/src/sqlite-amalgamation-3540100.zip').extractall('.')" && cd sqlite-amalgamation-*
F="-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_WAL -DSQLITE_NOHAVE_SYSTEM -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_MATH_FUNCTIONS -DHAVE_READLINE=0"
$CCW $WFLAGS $F sqlite3.c shell.c -o /out/sqlite/sqlite3.wasm $WLIBS
gcc -O2 $F -DSQLITE_OMIT_LOAD_EXTENSION sqlite3.c shell.c -lm -o /out/sqlite/sqlite3.native
