/* SPDX-License-Identifier: GPL-2.0-or-later
 * libvulkan_nx2.so - Guest Vulkan ICD v5 for NX2Linux (AArch64).
 *
 * Loaded by standard Arch Linux ARM libvulkan.so.1 via
 * /usr/share/vulkan/icd.d/nx2_icd.aarch64.json. Every Vulkan entrypoint
 * returned by vk_icdGetInstanceProcAddr / vkGetDeviceProcAddr is wrapped in
 * a pre-compiled W^X AArch64 hostcall stub that jumps through nx2_hostcall
 * into the host's Vulkan driver (OunceVK NVIDIA T239 on Switch 2, SimVK in
 * Sandbox) inside the shared address space — zero IPC, zero RWX, zero copy.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nx2_vk_policy.h"

typedef int32_t VkResult;
typedef void (*PFN_vkVoidFunction)(void);

#define DYN_STUBS 1024
#define DYN_STUB_SIZE 20

__attribute__((visibility("hidden"))) void *nx2_hostcall_entry;
__attribute__((visibility("hidden"))) void *nx2_dyn_slots[DYN_STUBS];
extern const char nx2_dyn_stubs[] __attribute__((visibility("hidden")));

/* 1024 pre-compiled W^X AArch64 stubs (20 bytes = 5 insns each):
 *   adrp x16, slot ; ldr x16, [x16, :lo12:slot] ; adrp x17, entry ; ldr x17, [x17, :lo12:entry] ; br x17 */
__asm__(
	".text\n"
	".balign 16\n"
	".hidden nx2_dyn_stubs\n"
	"nx2_dyn_stubs:\n"
	".set nx2_off, 0\n"
	".rept 1024\n"
	"	adrp x16, nx2_dyn_slots + nx2_off\n"
	"	ldr  x16, [x16, :lo12:nx2_dyn_slots + nx2_off]\n"
	"	adrp x17, nx2_hostcall_entry\n"
	"	ldr  x17, [x17, :lo12:nx2_hostcall_entry]\n"
	"	br   x17\n"
	".set nx2_off, nx2_off + 8\n"
	".endr\n"
);

/* Direct bootstrap hostcall stubs for the resolver calls */
__attribute__((visibility("hidden"))) void *nx2_host_get_inst_proc;
__attribute__((visibility("hidden"))) void *nx2_host_get_phys_proc;
__attribute__((visibility("hidden"))) void *nx2_host_get_dev_proc;
__attribute__((visibility("hidden"))) void *nx2_host_negotiate;

static void *call_host_get_inst_proc(void *inst, const char *name);
static void *call_host_get_phys_proc(void *inst, const char *name);
static void *call_host_get_dev_proc(void *dev, const char *name);
static VkResult call_host_negotiate(uint32_t *ver);

__asm__(
	".text\n"
	".balign 4\n"
	"call_host_get_inst_proc:\n"
	"	adrp x16, nx2_host_get_inst_proc\n"
	"	ldr  x16, [x16, :lo12:nx2_host_get_inst_proc]\n"
	"	adrp x17, nx2_hostcall_entry\n"
	"	ldr  x17, [x17, :lo12:nx2_hostcall_entry]\n"
	"	br   x17\n"
	".balign 4\n"
	"call_host_get_phys_proc:\n"
	"	adrp x16, nx2_host_get_phys_proc\n"
	"	ldr  x16, [x16, :lo12:nx2_host_get_phys_proc]\n"
	"	adrp x17, nx2_hostcall_entry\n"
	"	ldr  x17, [x17, :lo12:nx2_hostcall_entry]\n"
	"	br   x17\n"
	".balign 4\n"
	"call_host_get_dev_proc:\n"
	"	adrp x16, nx2_host_get_dev_proc\n"
	"	ldr  x16, [x16, :lo12:nx2_host_get_dev_proc]\n"
	"	adrp x17, nx2_hostcall_entry\n"
	"	ldr  x17, [x17, :lo12:nx2_hostcall_entry]\n"
	"	br   x17\n"
	".balign 4\n"
	"call_host_negotiate:\n"
	"	adrp x16, nx2_host_negotiate\n"
	"	ldr  x16, [x16, :lo12:nx2_host_negotiate]\n"
	"	adrp x17, nx2_hostcall_entry\n"
	"	ldr  x17, [x17, :lo12:nx2_hostcall_entry]\n"
	"	br   x17\n"
);

static pthread_mutex_t icd_lock = PTHREAD_MUTEX_INITIALIZER;
static int icd_inited;
static int icd_available;
static size_t dyn_count;
static int enumeration_only;

/* In enumeration-only mode advertise the entry point without forwarding to
 * OunceVK. This does not affect host Zink, which uses the native driver. */
static VkResult refuse_device(void *physical, const void *info, const void *allocator, void **device)
{
	(void)physical;
	(void)info;
	(void)allocator;
	if (device)
		*device = NULL;
	return -3; /* VK_ERROR_INITIALIZATION_FAILED */
}

static void icd_init_locked(void)
{
	if (icd_inited)
		return;
	icd_inited = 1;
	struct nx2_gpu_info gi;
	memset(&gi, 0, sizeof(gi));
	if (syscall(NX2_SYS_GPU_INFO, &gi) != 0)
		return;
	enumeration_only = !nx2_vk_devices_allowed(gi.flags);
	if (!(gi.flags & NX2_GPU_FLAG_VULKAN) || !gi.hostcall_entry)
		return;
	nx2_hostcall_entry = (void *)(uintptr_t)gi.hostcall_entry;
	nx2_host_get_inst_proc = (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, "vk_icdGetInstanceProcAddr");
	if (!nx2_host_get_inst_proc)
		nx2_host_get_inst_proc = (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, "vkGetInstanceProcAddr");
	nx2_host_get_phys_proc = (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, "vk_icdGetPhysicalDeviceProcAddr");
	nx2_host_get_dev_proc = (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, "vkGetDeviceProcAddr");
	nx2_host_negotiate = (void *)(uintptr_t)syscall(NX2_SYS_GPU_SYM, "vk_icdNegotiateLoaderICDInterfaceVersion");
	if (nx2_host_get_inst_proc && nx2_host_get_dev_proc)
		icd_available = 1;
}

static PFN_vkVoidFunction wrap_host_fn(void *host_fn)
{
	if (!host_fn)
		return NULL;
	pthread_mutex_lock(&icd_lock);
	for (size_t i = 0; i < dyn_count; i++) {
		if (nx2_dyn_slots[i] == host_fn) {
			pthread_mutex_unlock(&icd_lock);
			return (PFN_vkVoidFunction)(nx2_dyn_stubs + i * DYN_STUB_SIZE);
		}
	}
	if (dyn_count >= DYN_STUBS) {
		pthread_mutex_unlock(&icd_lock);
		return NULL;
	}
	size_t idx = dyn_count++;
	nx2_dyn_slots[idx] = host_fn;
	pthread_mutex_unlock(&icd_lock);
	return (PFN_vkVoidFunction)(nx2_dyn_stubs + idx * DYN_STUB_SIZE);
}

__attribute__((visibility("default")))
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(void *instance, const char *pName);

static PFN_vkVoidFunction guest_vkGetDeviceProcAddr(void *device, const char *pName)
{
	if (!pName)
		return NULL;
	if (enumeration_only && !strcmp(pName, "vkCreateDevice"))
		return NULL;
	if (!strcmp(pName, "vkGetDeviceProcAddr"))
		return (PFN_vkVoidFunction)guest_vkGetDeviceProcAddr;
	void *fn = call_host_get_dev_proc(device, pName);
	return wrap_host_fn(fn);
}

__attribute__((visibility("default")))
VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
	pthread_mutex_lock(&icd_lock);
	icd_init_locked();
	int ok = icd_available;
	pthread_mutex_unlock(&icd_lock);
	if (!ok || !pSupportedVersion)
		return -3; /* VK_ERROR_INITIALIZATION_FAILED */
	if (nx2_host_negotiate)
		return call_host_negotiate(pSupportedVersion);
	if (*pSupportedVersion > 5u)
		*pSupportedVersion = 5u;
	return 0;
}

__attribute__((visibility("default")))
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(void *instance, const char *pName)
{
	pthread_mutex_lock(&icd_lock);
	icd_init_locked();
	int ok = icd_available;
	pthread_mutex_unlock(&icd_lock);
	if (!ok || !pName)
		return NULL;
	if (enumeration_only && !strcmp(pName, "vkCreateDevice"))
		return (PFN_vkVoidFunction)refuse_device;
	if (!strcmp(pName, "vk_icdGetInstanceProcAddr") || !strcmp(pName, "vkGetInstanceProcAddr"))
		return (PFN_vkVoidFunction)vk_icdGetInstanceProcAddr;
	if (!strcmp(pName, "vkGetDeviceProcAddr"))
		return (PFN_vkVoidFunction)guest_vkGetDeviceProcAddr;
	if (!strcmp(pName, "vk_icdNegotiateLoaderICDInterfaceVersion"))
		return (PFN_vkVoidFunction)vk_icdNegotiateLoaderICDInterfaceVersion;
	void *fn = call_host_get_inst_proc(instance, pName);
	return wrap_host_fn(fn);
}

__attribute__((visibility("default")))
PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(void *instance, const char *pName)
{
	pthread_mutex_lock(&icd_lock);
	icd_init_locked();
	int ok = icd_available;
	pthread_mutex_unlock(&icd_lock);
	if (!ok || !pName)
		return NULL;
	if (enumeration_only && !strcmp(pName, "vkCreateDevice"))
		return (PFN_vkVoidFunction)refuse_device;
	if (nx2_host_get_phys_proc)
		return wrap_host_fn(call_host_get_phys_proc(instance, pName));
	return vk_icdGetInstanceProcAddr(instance, pName);
}
