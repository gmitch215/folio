#include <stdio.h>
#include <stdlib.h>
FILE* tmpfile(void) {
	return NULL;
}
int system(const char* c) {
	(void) c;
	return -1;
}
char* tmpnam(char* s) {
	(void) s;
	return NULL;
}
