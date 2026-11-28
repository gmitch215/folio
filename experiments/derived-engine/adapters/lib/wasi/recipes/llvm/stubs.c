// wasi has no processes: these stubs fail with ENOSYS so the programs link
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <sys/types.h>
pid_t fork(void) {
	errno = ENOSYS;
	return -1;
}
pid_t waitpid(pid_t pid, int* status, int options) {
	(void) pid;
	(void) status;
	(void) options;
	errno = ENOSYS;
	return -1;
}
FILE* popen(const char* c, const char* m) {
	(void) c;
	(void) m;
	errno = ENOSYS;
	return NULL;
}
struct passwd* getpwnam(const char* name) {
	(void) name;
	errno = ENOSYS;
	return NULL;
}
struct passwd* getpwuid(uid_t uid) {
	(void) uid;
	errno = ENOSYS;
	return NULL;
}
struct group* getgrnam(const char* name) {
	(void) name;
	errno = ENOSYS;
	return NULL;
}
struct group* getgrgid(gid_t gid) {
	(void) gid;
	errno = ENOSYS;
	return NULL;
}
