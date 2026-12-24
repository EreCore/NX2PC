/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <string.h>
#include "keys.h"
#include "menu.h"

static uint32_t px[720][1280];

int main(int argc, char **argv)
{
	struct nx2_canvas c = { &px[0][0], 1280, 1280, 720 };
	char long_word[200];
	memset(long_word, 'W', sizeof(long_word) - 1);
	long_word[sizeof(long_word) - 1] = 0;
	for (int pass = 0; pass < 2; pass++) {
		memset(px, 0, sizeof(px));
		nx2_menu_draw(&c, 1, NX2_LAYOUT_US, pass ? nx2_host_warning : long_word, long_word,
			      "Linux storage: 8 GB, grows when needed, up to 128 GB (your limit)");
		int yellow = 0;
		for (int y = 0; y < 720; y++) {
			for (int x = 0; x < 1280; x++) {
				uint32_t p = px[y][x];
				if ((x < 168 || x >= 1112) && p != px[y][0])
					return 1;
				if (p == nx2_px(0xffdd55)) {
					if (x < 196 || x >= 1084 || y >= (720 + 208 + nx2_menu_count * 36) / 2 - 36)
						return 2;
					yellow++;
				}
			}
		}
		if (!yellow)
			return 3;
	}
	if (argc == 2) {
		FILE *out = fopen(argv[1], "wb");
		if (!out)
			return 4;
		fprintf(out, "P6\n1280 720\n255\n");
		for (int y = 0; y < 720; y++)
			for (int x = 0; x < 1280; x++)
				fwrite(&px[y][x], 1, 3, out);
		return fclose(out) != 0;
	}
	return 0;
}
