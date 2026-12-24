/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../hud.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static char dir[] = "/tmp/nx2hud-XXXXXX";
const char *nx2h_app_dir(void) { return dir; }

/* The file is read once per process, so every case gets its own. A query
 * leaves the file as it is. */
static int first_query(const char *path, const char *content)
{
	pid_t pid = fork();
	if (!pid) {
		FILE *f = content ? fopen(path, "wb") : NULL;
		if (content && (!f || fputs(content, f) < 0 || fclose(f)))
			_exit(99);
		int m = nx2_hud_control(HUD_QUERY);
		if (m != nx2_hud_mode() || (access(path, F_OK) == 0) != !!content)
			_exit(98);
		unlink(path);
		_exit(m);
	}
	int st = 0;
	return pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(void)
{
	char path[128];
	CHECK(mkdtemp(dir));
	snprintf(path, sizeof(path), "%s/performance-hud.txt", dir);
	/* off until somebody switches it on: a new installation has no file, and
	 * what is no choice of the menu counts as none */
	CHECK(nx2_hud_mode() == HUD_OFF);
	CHECK(first_query(path, NULL) == HUD_OFF);
	CHECK(first_query(path, "") == HUD_OFF && first_query(path, "4") == HUD_OFF && first_query(path, "3\n") == HUD_OFF);
	CHECK(first_query(path, "0") == HUD_OFF && first_query(path, "3") == HUD_EXTENDED);
	FILE *f = fopen(path, "wb");
	CHECK(f && fputs("2", f) >= 0 && !fclose(f));
	CHECK(nx2_hud_control(HUD_QUERY) == HUD_STANDARD);
	CHECK(nx2_hud_control(HUD_MODES) < 0 && nx2_hud_mode() == HUD_STANDARD);
	CHECK(nx2_hud_control(HUD_MINI) == HUD_MINI);
	f = fopen(path, "rb");
	CHECK(f && fgetc(f) == '1' && fgetc(f) == EOF && !fclose(f));
	CHECK(!unlink(path) && !rmdir(dir));
	CHECK(nx2_hud_control(HUD_OFF) < 0 && nx2_hud_mode() == HUD_MINI);

	struct nx2_hud h = {0};
	struct nx2_hud_sample s = { .uptime_s = 3661, .first = 1, .first_ms = 1234,
		.kms = 1, .egl = 1, .cpu = 25, .cores = 6, .processes = 4, .threads = 17,
		.used = 1024ULL << 20, .available = 3072ULL << 20, .audio_hz = 48000, .network = 1, .bridge = 1 };
	uint64_t t = 9000000000ULL;
	CHECK(!nx2_hud_due(&h, HUD_OFF, t) && !h.dirty);
	for (int mode = HUD_MINI; mode <= HUD_EXTENDED; mode++) {
		CHECK(nx2_hud_due(&h, mode, t));
		nx2_hud_update(&h, &s, t);
		for (int i = 0; i < 30; i++)
			nx2_hud_frame(&h, t + (uint64_t)i * 16666667, 750000);
		CHECK(!nx2_hud_due(&h, mode, t + 499999999));
		t += 500000000;
		CHECK(nx2_hud_due(&h, mode, t));
		nx2_hud_update(&h, &s, t);
		CHECK(strstr(h.text[0], "60.0 FPS") && strstr(h.text[0], "16.7"));
		CHECK(h.rows == (mode == HUD_MINI ? 1 : mode == HUD_STANDARD ? 3 : 9));
		if (mode == HUD_MINI)
			CHECK(strstr(h.text[0], "1:01:01"));
		else
			CHECK(strstr(h.text[mode == HUD_STANDARD ? 1 : 2], "25% | Blit 0.75 ms"));
	}
	CHECK(strstr(h.text[4], "1024 MiB (25%)") && strstr(h.text[6], "48 kHz"));
	CHECK(strstr(h.text[7], "Wi-Fi on") && strstr(h.text[8], "1.23 s"));
	static uint32_t px[720][1280];
	struct nx2_canvas c = { &px[0][0], 1280, 1280, 720 };
	memset(px, 255, sizeof(px));
	nx2_hud_draw(&h, &c, 8);
	CHECK(px[9][12] != 0xffffffff && px[9][12] != nx2_px(0x091724));
	CHECK(px[7][10] == 0xffffffff && px[9][600] == 0xffffffff && px[240][18] == 0xffffffff);
	t += 500000000;
	nx2_hud_update(&h, &s, t);
	CHECK(strstr(h.text[0], "0.0 FPS") && strstr(h.text[0], "p95 --"));
	for (int i = 0; i <= 20; i++) {
		nx2_hud_frame(&h, t, 100000);
		t += i == 2 ? 60000000 : i == 5 ? 40000000 : 10000000;
	}
	nx2_hud_update(&h, &s, t);
	CHECK(strstr(h.text[0], "p95 40.0"));
	CHECK(nx2_hud_due(&h, HUD_EXTENDED, t + 5000000000ULL) && !h.last);
	CHECK(!nx2_hud_due(&h, HUD_OFF, t + 5000000001ULL) && h.dirty && !h.rows);
	memset(px, 0, sizeof(px));
	nx2_hud_draw(&h, &c, 8);
	CHECK(!px[9][12]);
	return 0;
}
