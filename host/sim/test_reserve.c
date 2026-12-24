/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/stage_reserve.h"
#include <stdlib.h>
int main(void)
{
	struct stage_reserve r = { .base = malloc(STAGE_BYTES) };
	if (!r.base || stage_take(&r, UINT64_MAX) || stage_take(&r, 0))
		return 1;
	void *a = stage_take(&r, STAGE_UNIT + 1);
	void *b = stage_take(&r, STAGE_BYTES - 2 * STAGE_UNIT);
	if (a != r.base || b != r.base + 2 * STAGE_UNIT || stage_take(&r, 1))
		return 2;
	if (stage_return(&r, &r, 1) || stage_return(&r, b, STAGE_BYTES) != -1 ||
	    stage_return(&r, a, STAGE_UNIT + 1) != 1 || stage_return(&r, a, 1) != -1)
		return 3;
	if (stage_take(&r, 4096) != a || stage_take(&r, STAGE_UNIT + 1) ||
	    stage_return(&r, a, 4096) != 1 || stage_return(&r, b, STAGE_BYTES - 2 * STAGE_UNIT) != 1 || r.used)
		return 4;
	free(r.base);
	return 0;
}
