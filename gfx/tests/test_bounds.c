/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../guest/buffer_bounds.h"

int main(void)
{
	if (!nx2_buffer_fits(1280, 720, 5120, 0, 3686400) ||
	    !nx2_buffer_fits(320, 240, 5120, 4, 3686400))
		return 1;
	if (nx2_buffer_fits(1280, 720, 5120, 4, 3686400) ||
	    nx2_buffer_fits(1280, 720, 5116, 0, 3686400) ||
	    nx2_buffer_fits(1280, 720, 5120, 0, 3686399) ||
	    nx2_buffer_fits(1, 0, 4, 0, 4) ||
	    nx2_buffer_fits(UINT32_MAX, UINT32_MAX, 4, 4, 0) ||
	    nx2_buffer_fits(1, 1, 4, UINT64_MAX - 3, UINT64_MAX))
		return 2;
	return 0;
}
