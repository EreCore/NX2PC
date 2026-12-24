/* NX2Linux: host configuration for LKL's tools/lkl/include/lkl.h. Neither
 * the POSIX host library nor its network back ends are used: NX2Linux brings
 * its own host operations (kernel/lkl_host.c) and devices. */
#define LKL_HOST_CONFIG_VIRTIO_NET 1
#define LKL_HOST_CONFIG_POSIX 1   /* only selects <sys/uio.h> for struct iovec (switch2: kernel/include-switch2 shim) */
