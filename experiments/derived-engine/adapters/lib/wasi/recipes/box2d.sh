. /recipes/env.sh
unpack box2d box2d-3.2.0.tar.gz
cat > /work/b2sample.c << 'EOC'
#include "box2d/box2d.h"
#include "box2d/collision.h"
#include "box2d/types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifdef __wasm__
__attribute__((import_module("folio"), import_name("boundary"))) extern void folio_boundary(int);
#else
static void folio_boundary(int x) { (void)x; }
#endif
static uint32_t world_hash(b2BodyId *ids, int n) {
	uint32_t h = 2166136261u;
	for (int i = 0; i < n; i++) {
		b2Pos p = b2Body_GetPosition(ids[i]);
		b2Rot r = b2Body_GetRotation(ids[i]);
		float v[4] = { (float)p.x, (float)p.y, r.c, r.s };
		for (int k = 0; k < 4; k++) {
			uint32_t u;
			memcpy(&u, &v[k], 4);
			h = (h ^ u) * 16777619u;
		}
	}
	return h;
}
int main(int argc, char **argv) {
	int rows = argc > 1 ? atoi(argv[1]) : 20, steps = argc > 2 ? atoi(argv[2]) : 120;
	b2WorldDef wd = b2DefaultWorldDef();
	wd.gravity = (b2Vec2){ 0.0f, -10.0f };
	wd.workerCount = 1;
	b2WorldId w = b2CreateWorld(&wd);
	b2BodyDef gd = b2DefaultBodyDef();
	gd.position = (b2Vec2){ 0.0f, -1.0f };
	b2BodyId g = b2CreateBody(w, &gd);
	b2Polygon gb = b2MakeBox(rows * 1.5f + 20.0f, 1.0f);
	b2ShapeDef gs = b2DefaultShapeDef();
	b2CreatePolygonShape(g, &gs, &gb);
	int n = rows * (rows + 1) / 2;
	b2BodyId *ids = malloc(sizeof(b2BodyId) * n);
	b2Polygon box = b2MakeBox(0.5f, 0.5f);
	int k = 0;
	for (int i = 0; i < rows; i++)
		for (int j = 0; j < rows - i; j++) {
			b2BodyDef bd = b2DefaultBodyDef();
			bd.type = b2_dynamicBody;
			bd.position = (b2Vec2){ (j + i * 0.5f - rows * 0.5f) * 1.05f, 0.5f + i * 1.0f };
			ids[k] = b2CreateBody(w, &bd);
			b2ShapeDef sd = b2DefaultShapeDef();
			sd.density = 1.0f;
			sd.material.friction = 0.6f;
			b2CreatePolygonShape(ids[k], &sd, &box);
			k++;
		}
	folio_boundary(0);
	int q = steps / 4, seq = 1;
	for (int s = 1; s <= steps; s++) {
		b2World_Step(w, 1.0f / 60.0f, 4);
		if (s % q == 0 && seq <= 3) {
			printf("step %d bodies %d hash %08x\n", s, n, world_hash(ids, n));
			folio_boundary(seq++);
		}
	}
	int awake = 0;
	for (int i = 0; i < n; i++) awake += b2Body_IsAwake(ids[i]) ? 1 : 0;
	printf("final bodies %d awake %d hash %08x\n", n, awake, world_hash(ids, n));
	b2DestroyWorld(w);
	free(ids);
	return 0;
}
EOC
build() { # dir toolchain flags extra
	mkdir -p $1 && cd $1
	cmake -G Ninja $2 -DCMAKE_BUILD_TYPE=Release -DBOX2D_DISABLE_SIMD=ON -DBOX2D_VALIDATE=OFF -DBOX2D_SAMPLES=OFF -DBOX2D_UNIT_TESTS=OFF -DBOX2D_BENCHMARKS=OFF -DBUILD_SHARED_LIBS=OFF "$3" /work/box2d > cmake.log 2>&1 || tail -15 cmake.log
	ninja box2d > ninja.log 2>&1 || tail -15 ninja.log
}
build /work/b2-w "-DWASI_SDK_PREFIX=$W -DCMAKE_TOOLCHAIN_FILE=$W/share/cmake/wasi-sdk-p1.cmake" "-DCMAKE_C_FLAGS=$WFLAGS"
LIB=$(find /work/b2-w -name 'libbox2d.a' | head -1)
$CCW $WFLAGS -I/work/box2d/include /work/b2sample.c $LIB -o /out/box2d/b2sample.wasm $WLIBS
build /work/b2-n "" "-DCMAKE_C_FLAGS=-ffp-contract=off"
LIBN=$(find /work/b2-n -name 'libbox2d.a' | head -1)
gcc -O2 -ffp-contract=off -I/work/box2d/include /work/b2sample.c $LIBN -lm -o /out/box2d/b2sample.native
