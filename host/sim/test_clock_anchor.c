/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../horizon/clock_anchor.h"
#include <string.h>

int main(void)
{
	const uint64_t raw = 1769645463, floor = 1797436800;
	const char *src = "RTC";
	struct clock_anchor a = {0};
	if (nx2_clock_choose(raw, floor, a, &src) != floor || strcmp(src, "install-estimate"))
		return 1;
	a = (struct clock_anchor){raw, floor, 0};
	if (nx2_clock_choose(raw + 123, floor, a, &src) != floor + 123 || strcmp(src, "RTC+estimate"))
		return 2;
	a.measured = 1;
	a.utc += 60;
	if (nx2_clock_choose(raw + 255, floor, a, &src) != floor + 315 || strcmp(src, "RTC+saved-SNTP"))
		return 3;
	if (nx2_clock_choose(floor + 300, floor, a, &src) != floor + 300 ||
	    nx2_clock_choose(raw - 10, floor, a, &src) != floor ||
	    nx2_clock_choose(UINT64_MAX, floor, a, &src) != floor)
		return 4;
	return 0;
}
