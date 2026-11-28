#include <sys/types.h>
#include <unistd.h>
static inline int chown(const char* p, uid_t u, gid_t g) {
	(void) p;
	(void) u;
	(void) g;
	return 0;
}
static inline int fchown(int fd, uid_t u, gid_t g) {
	(void) fd;
	(void) u;
	(void) g;
	return 0;
}
