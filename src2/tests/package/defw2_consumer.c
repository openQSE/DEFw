/*
 * A program outside DEFw that uses libdefw2 as an install of it is used:
 * found by pkg-config or by find_package, with nothing else on any path. It
 * includes the headers a caller of the QPM APIs includes, joins as a client
 * and leaves, and prints the version it ran.
 */
#include <stdio.h>

#include <defw2/defw2.h>
#include <defw2/defw2_dir.h>
#include <defw2/defw2_qpm.h>

int main(void)
{
	defw2_config_t cfg;
	defw2_rt_t *rt = NULL;

	if (defw2_config_from_env(&cfg) != DEFW2_OK ||
	    defw2_init(&cfg, &rt) != DEFW2_OK) {
		fprintf(stderr, "libdefw2 would not start\n");
		return 1;
	}
	printf("defw2 %s ran at %s, QPM API %u.%u\n", defw2_version(),
	       defw2_address(rt), DEFW2_QPM_VERSION_MAJOR,
	       DEFW2_QPM_VERSION_MINOR);
	defw2_finalize(rt);
	return 0;
}
