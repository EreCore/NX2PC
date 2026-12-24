#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# NX2PC 0.6.3 NVIDIA T239 GPU environment selector (sourced by nx2-desktop.sh).
#
# Activates native Switch 2 T239 GPU acceleration (OunceVK-GL) for KWin 6.8,
# Plasma Shell, Konsole, System Settings (Qt Quick RHI ES 3.2) and apps whenever
# the live GBM->EGLImage->FBO->readback probe passes. Never caches failures
# across reboots so a driver fix or update activates immediately on boot.

_nx2_gpu_write_state() {
	mkdir -p /run/nx2linux 2>/dev/null || true
	printf 'backend=%s\nhw_accel=%s\ndriver=%s\ndetail=%s\n' "$1" "$2" "$3" "$4" \
		>/run/nx2linux/gpu-state 2>/dev/null || true
}

_nx2_gpu_setup() {
	local gpu_dir=/usr/lib/nx2linux/gpu
	local probe=/usr/lib/nx2linux/nx2-gfx-probe
	local run_cache=/run/nx2linux-gfx-backend
	local persist_cache=/run/nx2linux/gfx-ouncevk-gl-probe
	local req="${NX2_GFX_BACKEND:-}"
	if [[ -z $req && -r ${HOME:-/root}/.config/nx2linux/gfx-backend ]]; then
		read -r req < "${HOME:-/root}/.config/nx2linux/gfx-backend" || true
	fi
	req="${req:-auto}"
	[[ ${NX2_MESA_SOFTPIPE:-auto} == force ]] && req=softpipe
	if [[ $req == llvmpipe || $req == softpipe ]]; then
		_nx2_gpu_write_state "$req" 0 "forced-$req" "forced by NX2_GFX_BACKEND=$req"
		return 0
	fi
	if [[ ! -r $gpu_dir/libEGL.so.1 || ! -r $gpu_dir/libGLESv2.so.2 || ! -r $gpu_dir/libgbm.so.1 || ! -x $probe ]]; then
		_nx2_gpu_write_state "software" 0 "missing-bridge" "gpu bridge libs not installed"
		return 0
	fi

	local info="" egl_gles=0 drv_sig="none"
	info=$("$probe" --info 2>/dev/null) || {
		_nx2_gpu_write_state "software" 0 "no-info" "nx2-gfx-probe --info failed"
		return 0
	}
	[[ $info == *egl_gles=1* ]] && egl_gles=1
	while IFS='=' read -r k v; do
		[[ $k == driver ]] && drv_sig=$v
	done <<< "$info"
	if (( egl_gles != 1 )); then
		_nx2_gpu_write_state "software" 0 "$drv_sig" "host has no EGL/GLES hardware bridge"
		return 0
	fi

	local ok=0 cached="" out=""
	if [[ $req == auto && -r $persist_cache ]]; then
		read -r cached < "$persist_cache" || true
		if [[ $cached == "ok:$drv_sig" ]]; then
			ok=1
			out="cached OunceVK-GL ($drv_sig)"
		fi
		# Never short-circuit on old "fail:" entries — re-probe cleanly on boot.
	fi

	if (( ok == 0 )); then
		out=$(GALLIUM_DRIVER=zink LD_LIBRARY_PATH="$gpu_dir" timeout 15 "$probe" --egl 2>&1) || ok=-1
		mkdir -p /run/nx2linux 2>/dev/null || true
		if [[ $ok == 0 && $out == OK*dmabuf_px=1\ * && $out != *softpipe* && $out != *llvmpipe* && $out != *"renderer=?"* ]]; then
			ok=1
			printf 'ok:%s\n' "$drv_sig" > "$persist_cache" 2>/dev/null || true
		else
			rm -f "$persist_cache" 2>/dev/null || true
			_nx2_gpu_write_state "software" 0 "$drv_sig" "probe failed: $out"
			echo "nx2-gpu: OunceVK-GL probe failed, falling back to software ($out)" >&2
			return 0
		fi
	fi

	export NX2_GPU_ACTIVE=1
	export LD_LIBRARY_PATH="$gpu_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
	export KWIN_COMPOSE=O2ES
	export QT_OPENGL=es2
	# SDL (most 2D games) would take desktop OpenGL, and gets the system's empty
	# libGL.so.1 for it. Its drawing with OpenGL ES goes to the console's driver.
	export SDL_RENDER_DRIVER=opengles2 SDL_FRAMEBUFFER_ACCELERATION=opengles2
	unset QT_QUICK_BACKEND GALLIUM_DRIVER LIBGL_ALWAYS_SOFTWARE MESA_LOADER_DRIVER_OVERRIDE
	export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/nx2_icd.aarch64.json
	[[ -w /run ]] && printf 'gpu\n' > "$run_cache" 2>/dev/null || true
	if [[ $info == *backend=sim-* ]]; then
		_nx2_gpu_write_state "sim-egl" 0 "$drv_sig" "$out"
		echo "nx2-gpu: simulated EGL | $out" >&2
		return 0
	fi
	_nx2_gpu_write_state "t239-ouncevk-gl" 1 "$drv_sig" "$out"
	[[ -x /usr/lib/nx2linux/bin/nx2-prof ]] && /usr/lib/nx2linux/bin/nx2-prof mark gpu_ready "t239-ouncevk-gl ($out)" 2>/dev/null || true
	echo "nx2-gpu: NVIDIA T239 hardware GPU ACTIVE (OunceVK-GL) | $out" >&2
}

_nx2_gpu_setup
unset -f _nx2_gpu_setup _nx2_gpu_write_state
