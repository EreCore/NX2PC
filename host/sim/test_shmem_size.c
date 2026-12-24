/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../../rt/mm/shmem_size.h"
int main(void)
{
	if (nx2_sh_capacity(4096, 1) != 4096 || nx2_sh_capacity(4096, 0) != 65536)
		return 1;
	if (nx2_sh_capacity(32ULL << 20, 0) != (32ULL << 20))
		return 2;
	for (uint64_t size = 4096; size < (128ULL << 20); size += 4096) {
		uint64_t cap = nx2_sh_capacity(size, 0);
		if (cap < size || cap % 4096 || cap > size * 2 + 2097152)
			return 3;
	}
	return 0;
}
