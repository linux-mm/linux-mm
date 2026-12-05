// SPDX-License-Identifier: GPL-2.0
/*
 * Helper for mdwe_test, linked with -z execstack so that its PT_GNU_STACK
 * asks for an executable stack. Exits 1 if its stack is writable and
 * executable, 0 if not, 2 if it can't tell, and 4 (KSFT_SKIP) if it wasn't
 * linked with -z execstack after all.
 */
#include <link.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>

static int asks_for_exec_stack(void)
{
	const ElfW(Phdr) *phdr = (const void *)getauxval(AT_PHDR);
	unsigned long i, n = getauxval(AT_PHNUM);

	for (i = 0; phdr && i < n; i++)
		if (phdr[i].p_type == PT_GNU_STACK)
			return !!(phdr[i].p_flags & PF_X);
	return 0;
}

int main(void)
{
	char line[256], perms[5];
	FILE *f;

	if (!asks_for_exec_stack())
		return 4;
	f = fopen("/proc/self/maps", "r");
	if (!f)
		return 2;
	while (fgets(line, sizeof(line), f)) {
		if (!strstr(line, "[stack]"))
			continue;
		fclose(f);
		if (sscanf(line, "%*s %4s", perms) != 1)
			return 2;
		return perms[1] == 'w' && perms[2] == 'x';
	}
	fclose(f);
	return 2;
}
