// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <string.h>
#include "kexec_stock.h"

int main(int argc, char **argv)
{
	int dry_run = 0;
	const char *fit_path = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry_run = 1;
		else
			fit_path = argv[i];
	}

	return openpen_kexec_to_stock(fit_path, dry_run) == 0 ? 0 : 1;
}
