. /recipes/env.sh
# LLVM test-suite programs: every top-level .c of each directory, as the suite's llvm_multisource() does
L=/src/lts/MultiSource
build() {
	id=$1
	d=$L/$2
	shift 2
	mkdir -p /out/$id
	srcs=$(ls $d/*.c)
	# wasm has no common symbols: tentative definitions link once (first one wins), setjmp uses wasm EH as in libpng.sh
	$CCW $WFLAGS $EH -std=gnu89 -fno-common -w "$@" $srcs -o /out/$id/prog.wasm $WLIBS -lsetjmp -lm -Wl,--allow-multiple-definition -Wl,-z,stack-size=8388608 > /out/$id/wasm.log 2>&1 || echo "$id wasm FAIL"
	gcc -O2 -std=gnu89 -fcommon -w "$@" $srcs -lm -o /out/$id/prog.native > /out/$id/native.log 2>&1 || echo "$id native FAIL"
	echo "$id built"
}
build llvm-susan Benchmarks/MiBench/automotive-susan
build llvm-sha Benchmarks/MiBench/security-sha
build llvm-crc32 Benchmarks/MiBench/telecomm-CRC32
build llvm-rawcaudio Benchmarks/mediabench/adpcm/rawcaudio
build llvm-rawdaudio Benchmarks/mediabench/adpcm/rawdaudio
build llvm-ks Benchmarks/Ptrdist/ks
build llvm-anagram Benchmarks/Ptrdist/anagram
build llvm-bc Benchmarks/Ptrdist/bc
build llvm-yacr2 Benchmarks/Ptrdist/yacr2
build llvm-8b10b Benchmarks/VersaBench/8b10b
build llvm-dbms Benchmarks/VersaBench/dbms
build llvm-netbench-url Benchmarks/Trimaran/netbench-url
build llvm-burg Applications/Burg
build llvm-spiff Applications/spiff
build llvm-treecc Applications/treecc
build llvm-dparser Applications/d
build llvm-sibsim4 Applications/SIBsim4
build llvm-viterbi Applications/viterbi '-DPROJ_SRC_DIR="."'
build llvm-aha Applications/aha
