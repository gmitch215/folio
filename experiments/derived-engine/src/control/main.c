#include "ctl.h"
#include "log.h"
#include "safeio.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
	if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "--help"))
		return dm_ctl_main(0, argv + 1);
	const char* root = getenv("DERIVED_ROOT");
	if (!root || !*root) {
		fprintf(stderr, "derived: DERIVED_ROOT is not set\n");
		return 1;
	}
	dm_error err;
	if (dm_root_init(root, &err)) {
		fprintf(stderr, "derived: %s\n", err.msg);
		return 1;
	}
	char logs[1024];
	dm_path(logs, sizeof logs, "logs");
	dm_log_init(logs);
	return dm_ctl_main(argc - 1, argv + 1);
}
