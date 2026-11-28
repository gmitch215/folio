#include "richards.c"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
	int n = atoi(argv[1]);
	for (int i = 0; i < n; i++) {
		setup(200000);
		while (scheduleIter()) {
		}
		printf("qpktcount %d holdcount %d\n", getQpktcount(), getHoldcount());
	}
	return 0;
}
