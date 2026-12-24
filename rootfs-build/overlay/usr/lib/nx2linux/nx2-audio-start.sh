#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC 0.6.3: Unconditional audio startup helper (ALSA + single-process PipeWire/PulseAudio).
# - ALSA ("default" -> libasound_module_pcm_nx2.so -> Switch 2 audout) works at T=0s.
# - Single-process PipeWire + PulseAudio (libpipewire-module-protocol-pulse + direct
#   api.alsa.pcm.sink -> nx2) ALWAYS starts on both T239 GPU and LLVMpipe/Softpipe
#   so paplay, Plasma notifications, KDE Audio settings, and desktop apps ALWAYS have sound.
set -u

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/0}"
mkdir -p /run/nx2linux "$XDG_RUNTIME_DIR" "$XDG_RUNTIME_DIR/pulse" /var/log 2>/dev/null || true

mode="${NX2_AUDIO_PIPEWIRE:-on}"
if [[ $mode == 0 || $mode == off ]]; then
	printf 'pipewire=disabled\npulse_socket=no\nalsa_plugin=%s\n' \
		"$([[ -r /usr/lib/alsa-lib/libasound_module_pcm_nx2.so ]] && echo yes || echo no)" \
		>/run/nx2linux/audio-state 2>/dev/null || true
	exit 0
fi

[[ -x /usr/bin/pipewire ]] || exit 0

if [[ ${1:-} != --now ]]; then
	for ((i = 0; i < 30; i++)); do
		[[ -S "$XDG_RUNTIME_DIR/wayland-0" ]] && break
		sleep 0.5
	done
	sleep 1
fi

pw_alive() {
	local p=""
	read -r p 2>/dev/null </run/nx2linux/pipewire.pid || return 1
	[[ $p =~ ^[0-9]+$ ]] && kill -0 "$p" 2>/dev/null
}

if ! pw_alive; then
	rm -f "$XDG_RUNTIME_DIR/pipewire-0" "$XDG_RUNTIME_DIR/pipewire-0.lock" \
	      "$XDG_RUNTIME_DIR/pulse/native" "$XDG_RUNTIME_DIR/pulse/pid" 2>/dev/null || true
	# Keep PipeWire on the main arena. Its shutdown path freed properties
	# via a missing secondary heap base (libc free + 0xdc in QEMU).
	MALLOC_ARENA_MAX=1 PIPEWIRE_RUNTIME_DIR="$XDG_RUNTIME_DIR" PULSE_RUNTIME_PATH="$XDG_RUNTIME_DIR/pulse" \
		/usr/bin/pipewire >/var/log/nx2linux-pipewire.log 2>&1 &
	printf '%s\n' "$!" >/run/nx2linux/pipewire.pid
fi

for ((i = 0; i < 20; i++)); do
	[[ -S "$XDG_RUNTIME_DIR/pulse/native" ]] && break
	sleep 0.25
done

pw_st="down"
pw_alive && pw_st="up"
ps_st="no"
[[ -S "$XDG_RUNTIME_DIR/pulse/native" ]] && ps_st="yes"
alsa_st="no"
[[ -r /usr/lib/alsa-lib/libasound_module_pcm_nx2.so ]] && alsa_st="yes"
printf 'pipewire=%s\npulse_socket=%s\nalsa_plugin=%s\n' "$pw_st" "$ps_st" "$alsa_st" \
	>/run/nx2linux/audio-state 2>/dev/null || true
[[ -x /usr/lib/nx2linux/bin/nx2-prof ]] && /usr/lib/nx2linux/bin/nx2-prof mark audio_ready "pw=$pw_st pulse=$ps_st alsa=$alsa_st" 2>/dev/null || true
