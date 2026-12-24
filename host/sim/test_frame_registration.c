/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/frame_registration.h"

int main(void)
{
	struct nx2_frame_registration r = {0};
	if (nx2_frame_matches(&r, 0, 0, 0) || nx2_frame_matches(&r, 10, 4, 2))
		return 1;
	r = (struct nx2_frame_registration){10, 4, 2, 0};
	if (!nx2_frame_matches(&r, 10, 4, 2) || nx2_frame_matches(&r, 10, 4, 0))
		return 2;
	return nx2_frame_matches(&r, 10, 5, 2) || nx2_frame_matches(&r, 11, 4, 2);
}
