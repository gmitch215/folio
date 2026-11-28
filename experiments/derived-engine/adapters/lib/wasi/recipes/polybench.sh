. /recipes/env.sh
mkdir -p /work/pb /out/polybench && cd /work/pb
tar -xzf /src/polybench-4.2.1-3e872547cef7e5c9909422ef1e6af03cf4e56072.tar.gz --strip-components=1
cat > /work/pbhook.h << 'EOC'
#ifdef __wasm__
__attribute__((import_module("folio"), import_name("boundary"))) extern void folio_boundary(int);
#else
static void folio_boundary(int x) { (void)x; }
#endif
EOC
sed -e '1i #include "/work/pbhook.h"' -e 's/polybench_t_start = rtclock ();/polybench_t_start = rtclock (); folio_boundary(1);/' -e 's/polybench_t_end = rtclock ();/polybench_t_end = rtclock (); folio_boundary(2);/' utilities/polybench.c > /work/polybench_hooked.c
cat > /work/pbstart.c << 'EOC'
#include "/work/pbhook.h"
__attribute__((constructor)) static void folio_start(void) { folio_boundary(0); }
EOC
for spec in linear-algebra/blas/gemm linear-algebra/kernels/3mm linear-algebra/solvers/cholesky stencils/jacobi-2d medley/floyd-warshall datamining/correlation; do
	k=$(basename $spec)
	for sz in s m; do
		if [ $sz = s ]; then DS=MEDIUM_DATASET; else DS=LARGE_DATASET; fi
		F="-O2 -I utilities -I $spec -D$DS -DPOLYBENCH_TIME -DPOLYBENCH_DUMP_ARRAYS -DPOLYBENCH_USE_C99_PROTO"
		$CCW $WFLAGS $F $spec/$k.c /work/polybench_hooked.c /work/pbstart.c -o /out/polybench/$k-$sz.wasm $WLIBS -lm
		gcc $F -ffp-contract=off $spec/$k.c /work/polybench_hooked.c /work/pbstart.c -lm -o /out/polybench/$k-$sz.native
	done
done
