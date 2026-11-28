#include "continuation.c"
#include <stdio.h>

int main(void) {
	while (!run(50000)) {
	}
	printf("steps %u\nlcg 0x%016llx\n", state.steps, (unsigned long long) state.lcg);
	FILE* f = fopen("/w/cells.bin", "wb");
	if (!f) return 1;
	fwrite(state.cells, 4, CELLS, f);
	fclose(f);
	return 0;
}
