/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "nx2flight.h"
#include "nx2diag.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
	struct nx2flight_event packet[85];
	char text[NX2F_NOTE_BYTES + 1] = {0};
	uint64_t lost = 0;
	nx2flight_note("off");
	CHECK(!nx2flight_take(packet, 85, &lost));
	nx2flight_on = 1;
	NX2_OP(GFX, 16340, "pid=23 tid=24 gpu=vkCreateDevice token=DoNotRecord");
	for (int i = 0; i < 100000; ++i)
		nx2flight(NX2F_SYS, 100, i);
	int n = nx2flight_take(packet, 85, &lost);
	CHECK(n > 0 && n <= 80);
	for (int i = 0; i < n; ++i) {
		CHECK(packet[i].type == NX2F_NOTE && packet[i].tid == packet[0].tid);
		memcpy(text + i * 8, &packet[i].arg, 8);
	}
	CHECK(strstr(text, "pid=23 tid=24 gpu=vkCreateDevice") && !strstr(text, "DoNotRecord"));
	CHECK(nx2flight_take(packet, 85, &lost) == 85 && lost > 0 && packet[0].type == NX2F_SYS);
	memset(text, 'x', NX2F_NOTE_BYTES);
	nx2flight_note(text);
	CHECK(nx2flight_take(packet, 85, &lost) == NX2F_NOTE_BYTES / 8);
	CHECK(packet[0].tid == NX2F_NOTE_BYTES);
	for (int i = 0; i < 300; i++)
		nx2flight_note("test");
	uint64_t before = lost;
	CHECK(nx2flight_take(packet, 85, &lost) == 1 && lost > before);
	return 0;
}
