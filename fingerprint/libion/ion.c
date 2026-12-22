// SPDX-License-Identifier: Apache-2.0
/*
 * Legacy libion on dma-buf heaps.
 *
 * There is no /dev/ion on this kernel. Vendor blobs still allocate through
 * ion_open()/ion_alloc_fd(); this hands them buffers from the dma-buf system
 * heap instead. The result is a real dma-buf, so the caller can mmap it and
 * use DMA_BUF_IOCTL_SYNC on it exactly as it did with ION. Heap masks and ION
 * flags are ignored: nothing here reaches a device directly, libQSEEComAPI
 * copies the contents into TEE shared memory around each call.
 */

#define LOG_TAG "libion-dmaheap"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/dma-heap.h>

#include <android/log.h>

#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

int ion_open(void)
{
	int fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		ALOGE("no dma-buf system heap: %s", strerror(errno));
	return fd < 0 ? -errno : fd;
}

int ion_close(int fd)
{
	return close(fd) ? -errno : 0;
}

int ion_is_legacy(int fd)
{
	(void)fd;
	return 0;
}

int ion_alloc_fd(int fd, size_t len, size_t align, unsigned int heap_mask,
		 unsigned int flags, int *handle_fd)
{
	struct dma_heap_allocation_data d;

	(void)align;
	(void)heap_mask;
	(void)flags;
	if (!handle_fd || !len)
		return -EINVAL;
	memset(&d, 0, sizeof(d));
	d.len = len;
	d.fd_flags = O_RDWR | O_CLOEXEC;
	if (ioctl(fd, DMA_HEAP_IOCTL_ALLOC, &d) < 0) {
		int e = errno;

		ALOGE("alloc of %zu failed: %s", len, strerror(e));
		return -e;
	}
	*handle_fd = d.fd;
	return 0;
}

/* Handle-based legacy calls have no dma-buf equivalent. */
int ion_alloc(int fd, size_t len, size_t align, unsigned int heap_mask,
	      unsigned int flags, void *handle)
{
	(void)fd; (void)len; (void)align; (void)heap_mask; (void)flags; (void)handle;
	return -ENODEV;
}

int ion_free(int fd, void *handle)
{
	(void)fd; (void)handle;
	return -ENODEV;
}

int ion_share(int fd, void *handle, int *share_fd)
{
	(void)fd; (void)handle; (void)share_fd;
	return -ENODEV;
}
