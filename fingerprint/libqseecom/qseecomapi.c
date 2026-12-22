// SPDX-License-Identifier: Apache-2.0
/*
 * libQSEEComAPI on the upstream TEE subsystem (QSEECOM TEE driver).
 *
 * Vendor blobs (here the JIIOV fingerprint HAL, anc.hal.so) talk to their
 * trusted application through Qualcomm's libQSEEComAPI and the downstream
 * /dev/qseecom driver. Mainline has neither; it has /dev/teeN and
 * /dev/teeprivN from the QSEECOM TEE driver. This library keeps the
 * libQSEEComAPI calling convention and does the work through the TEE ioctls:
 *
 *  - start_app opens a client session by application name. If the
 *    application is not loaded yet it is loaded first through a load session
 *    on the privileged device, which is kept open for as long as the handle
 *    lives (the driver unloads the application when the last one closes).
 *  - The shared buffer callers see as handle->ion_sbuffer is TEE shared
 *    memory, so requests and responses are passed by offset into it.
 *  - "Modified" commands patch the physical address of extra buffers into the
 *    request. The callers allocate those through libion, which here returns
 *    dma-buf heap memory; that is bounced through TEE shared memory around each
 *    call and the driver patches in the address of its own copy.
 */

#define LOG_TAG "QSEECOMAPI-tee"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/tee.h>

#include <android/log.h>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGD(...) do { if (qsc_debug) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__); } while (0)

#define TEE_IMPL_ID_QSEECOM	5
#define QSC_MAX_IFD		4
#define QSC_NAME_MAX		64
#define QSC_MAX_BOUNCE		8

/* Public part: callers read ion_sbuffer straight out of the handle. */
struct QSEECom_handle {
	unsigned char *ion_sbuffer;
};

struct QSEECom_ion_fd_data {
	int32_t fd;
	uint32_t cmd_buf_offset;
};

struct QSEECom_ion_fd_info {
	struct QSEECom_ion_fd_data data[QSC_MAX_IFD];
};

struct qseecom_app_info {
	bool is_secure_app_64bit;
	uint32_t required_sg_buffer_size;
};

struct qsc_handle {
	struct QSEECom_handle pub;	/* must stay first */
	size_t sb_len;			/* mapped length of the shared buffer */
	int sb_id;			/* its TEE shm id */
	uint32_t session;		/* client session */
	bool load_held;			/* we hold a load session */
	uint32_t load_session;
	bool app64;
	char name[QSC_NAME_MAX];
};

/* One dma-buf the caller patches into requests, mirrored in TEE shm. */
struct qsc_bounce {
	int fd;
	ino_t ino;
	size_t len;
	void *dma;		/* our own mapping of the dma-buf */
	void *shm;		/* the TEE shm mirror */
	int shm_id;
};

static pthread_mutex_t qsc_lock = PTHREAD_MUTEX_INITIALIZER;
static int qsc_cfd = -1;	/* client context, shared by every handle */
static int qsc_pfd = -1;	/* privileged context, only to load apps */
static struct qsc_bounce qsc_b[QSC_MAX_BOUNCE];
static int qsc_debug;

static int tee_find(bool priv)
{
	struct tee_ioctl_version_data v;
	char path[32];
	int i, fd;

	for (i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), priv ? "/dev/teepriv%d" : "/dev/tee%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(&v, 0, sizeof(v));
		if (!ioctl(fd, TEE_IOC_VERSION, &v) && v.impl_id == TEE_IMPL_ID_QSEECOM)
			return fd;
		close(fd);
	}
	return -1;
}

static int ctx_get(bool priv)
{
	int *p = priv ? &qsc_pfd : &qsc_cfd;

	if (*p < 0)
		*p = tee_find(priv);
	if (*p < 0)
		ALOGE("no QSEECOM %s device", priv ? "teepriv" : "tee");
	return *p;
}

/* Allocate TEE shm on @fd and map it; returns the id or -1. */
static int shm_alloc(int fd, size_t len, void **map, size_t *maplen)
{
	struct tee_ioctl_shm_alloc_data d;
	size_t ml = (len + 4095) & ~(size_t)4095;
	int sfd;
	void *p;

	memset(&d, 0, sizeof(d));
	d.size = ml;
	sfd = ioctl(fd, TEE_IOC_SHM_ALLOC, &d);
	if (sfd < 0) {
		ALOGE("TEE shm alloc of %zu failed: %s", ml, strerror(errno));
		return -1;
	}
	p = mmap(NULL, ml, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
	/* The mapping keeps the shm alive; the id stays valid until unmap. */
	close(sfd);
	if (p == MAP_FAILED) {
		ALOGE("TEE shm map of %zu failed: %s", ml, strerror(errno));
		return -1;
	}
	memset(p, 0, ml);
	*map = p;
	*maplen = ml;
	return d.id;
}

/* Open a session by application name on @fd. */
static int session_open(int fd, const char *name, uint32_t *session)
{
	struct {
		struct tee_ioctl_open_session_arg a;
		struct tee_ioctl_param p[1];
	} os;
	struct tee_ioctl_buf_data bd = { (uintptr_t)&os, sizeof(os) };
	size_t nl = strlen(name) + 1, ml;
	void *map;
	int id, r;

	id = shm_alloc(fd, nl, &map, &ml);
	if (id < 0)
		return -1;
	memcpy(map, name, nl);

	memset(&os, 0, sizeof(os));
	os.a.num_params = 1;
	os.p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	os.p[0].a = 0;
	os.p[0].b = nl;
	os.p[0].c = id;
	r = ioctl(fd, TEE_IOC_OPEN_SESSION, &bd);
	munmap(map, ml);
	if (r || os.a.ret) {
		ALOGD("open session %s: rc %d errno %d ret 0x%x", name, r,
		      r ? errno : 0, os.a.ret);
		return -1;
	}
	*session = os.a.session;
	return 0;
}

static void session_close(int fd, uint32_t session)
{
	struct tee_ioctl_close_session_arg c = { .session = session };

	ioctl(fd, TEE_IOC_CLOSE_SESSION, &c);
}

/* ELF class of the image, from the first place it is found; name as fallback. */
static bool app_is_64(const char *path, const char *name)
{
	static const char *const dirs[] = {
		NULL, "/vendor/firmware", "/vendor/firmware_mnt/image",
		"/odm/vendor/firmware", "/data/local/tmp/fod/fw",
	};
	unsigned char e[5];
	char f[256];
	size_t i, n;
	int fd;

	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		const char *d = dirs[i] ? dirs[i] : path;

		if (!d)
			continue;
		snprintf(f, sizeof(f), "%s/%s.mdt", d, name);
		fd = open(f, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, e, sizeof(e));
		close(fd);
		if (n == sizeof(e) && !memcmp(e, "\177ELF", 4))
			return e[4] == 2;
	}
	n = strlen(name);
	return n >= 2 && !strcmp(name + n - 2, "64");
}

int QSEECom_start_app(struct QSEECom_handle **clnt_handle, const char *path,
		      const char *fname, uint32_t sb_size)
{
	struct qsc_handle *h;
	int cfd, pfd, ret = -1;

	qsc_debug = getenv("QSEECOM_TEE_DEBUG") != NULL;
	if (!clnt_handle || !fname || !*fname || strlen(fname) >= QSC_NAME_MAX) {
		errno = EINVAL;
		return -1;
	}
	*clnt_handle = NULL;

	h = calloc(1, sizeof(*h));
	if (!h)
		return -1;
	strcpy(h->name, fname);
	h->app64 = app_is_64(path, fname);

	pthread_mutex_lock(&qsc_lock);
	cfd = ctx_get(false);
	if (cfd < 0)
		goto out;

	if (session_open(cfd, fname, &h->session)) {
		/* Not loaded yet: load it, keep the load session, retry. */
		pfd = ctx_get(true);
		if (pfd < 0)
			goto out;
		{
			/*
			 * TZ refuses some loads with -EINVAL on this kernel and
			 * accepts an immediate retry; try a few times back to back.
			 */
			const char *e = getenv("QSEECOM_TEE_LOAD_TRIES");
			int tries = e ? atoi(e) : 20, t;

			for (t = 1; t <= tries; t++)
				if (!session_open(pfd, fname, &h->load_session))
					break;
			if (t > tries) {
				ALOGE("loading %s failed %d times", fname, tries);
				goto out;
			}
			if (t > 1)
				ALOGW("loaded %s on try %d", fname, t);
		}
		h->load_held = true;
		if (session_open(cfd, fname, &h->session)) {
			ALOGE("%s loaded but no client session", fname);
			goto out;
		}
	}

	h->sb_id = shm_alloc(cfd, sb_size ? sb_size : 4096,
			     (void **)&h->pub.ion_sbuffer, &h->sb_len);
	if (h->sb_id < 0) {
		session_close(cfd, h->session);
		goto out;
	}

	ALOGI("started %s (%s-bit%s), shared buffer %u", fname,
	      h->app64 ? "64" : "32", h->load_held ? ", loaded" : "", sb_size);
	*clnt_handle = &h->pub;
	ret = 0;
out:
	if (ret) {
		if (h->load_held)
			session_close(qsc_pfd, h->load_session);
		free(h);
		errno = errno ? errno : EIO;
	}
	pthread_mutex_unlock(&qsc_lock);
	return ret;
}

int QSEECom_start_app_V2(struct QSEECom_handle **clnt_handle, const char *apppath,
			 unsigned char *trustlet, uint32_t fsize, uint32_t sb_length)
{
	(void)trustlet;
	(void)fsize;
	return QSEECom_start_app(clnt_handle, NULL, apppath, sb_length);
}

int QSEECom_shutdown_app(struct QSEECom_handle **handle)
{
	struct qsc_handle *h;

	if (!handle || !*handle) {
		errno = EINVAL;
		return -1;
	}
	h = (struct qsc_handle *)*handle;

	pthread_mutex_lock(&qsc_lock);
	session_close(qsc_cfd, h->session);
	if (h->load_held)
		session_close(qsc_pfd, h->load_session);
	pthread_mutex_unlock(&qsc_lock);

	munmap(h->pub.ion_sbuffer, h->sb_len);
	ALOGI("shut down %s", h->name);
	free(h);
	*handle = NULL;
	return 0;
}

/* Offset of [p, p + len) inside the shared buffer, or -1. */
static long sb_off(const struct qsc_handle *h, const void *p, uint32_t len)
{
	uintptr_t b = (uintptr_t)h->pub.ion_sbuffer, a = (uintptr_t)p;

	if (a < b || a - b > h->sb_len || len > h->sb_len - (a - b))
		return -1;
	return (long)(a - b);
}

static struct qsc_bounce *bounce_get(int fd)
{
	struct qsc_bounce *b, *free_slot = NULL;
	struct stat st;
	off_t len;
	size_t ml;
	int i;

	if (fstat(fd, &st))
		return NULL;
	for (i = 0; i < QSC_MAX_BOUNCE; i++) {
		b = &qsc_b[i];
		if (b->dma && b->fd == fd && b->ino == st.st_ino)
			return b;
		if (b->dma && (fcntl(b->fd, F_GETFD) < 0 || b->fd == fd)) {
			/* The caller closed or reused that fd: drop the mirror. */
			munmap(b->dma, b->len);
			munmap(b->shm, (b->len + 4095) & ~(size_t)4095);
			memset(b, 0, sizeof(*b));
		}
		if (!b->dma && !free_slot)
			free_slot = b;
	}
	if (!free_slot)
		return NULL;
	b = free_slot;

	len = lseek(fd, 0, SEEK_END);
	if (len <= 0) {
		ALOGE("buffer fd %d has no size", fd);
		return NULL;
	}
	b->dma = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (b->dma == MAP_FAILED) {
		ALOGE("map of buffer fd %d failed: %s", fd, strerror(errno));
		b->dma = NULL;
		return NULL;
	}
	b->shm_id = shm_alloc(qsc_cfd, len, &b->shm, &ml);
	if (b->shm_id < 0) {
		munmap(b->dma, len);
		b->dma = NULL;
		return NULL;
	}
	b->fd = fd;
	b->ino = st.st_ino;
	b->len = len;
	ALOGI("mirroring buffer fd %d (%zu bytes) in TEE shm %d", fd, b->len, b->shm_id);
	return b;
}

static int send(struct QSEECom_handle *handle, void *sbuf, uint32_t slen,
		void *rbuf, uint32_t rlen, struct QSEECom_ion_fd_info *ifd,
		unsigned int width)
{
	struct qsc_handle *h = (struct qsc_handle *)handle;
	struct qsc_bounce *bs[QSC_MAX_IFD];
	struct {
		struct tee_ioctl_invoke_arg a;
		struct tee_ioctl_param p[2 + 2 * QSC_MAX_IFD];
	} iv;
	struct tee_ioctl_buf_data bd = { (uintptr_t)&iv, sizeof(iv) };
	long so, ro;
	int i, n = 0, r;

	if (!h || !sbuf || !rbuf) {
		errno = EINVAL;
		return -1;
	}
	so = sb_off(h, sbuf, slen);
	ro = sb_off(h, rbuf, rlen);
	if (so < 0 || ro < 0) {
		ALOGE("%s: buffers outside the shared buffer", h->name);
		errno = EINVAL;
		return -1;
	}

	memset(&iv, 0, sizeof(iv));
	iv.a.session = h->session;
	iv.p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	iv.p[0].a = so;
	iv.p[0].b = slen;
	iv.p[0].c = h->sb_id;
	iv.p[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT;
	iv.p[1].a = ro;
	iv.p[1].b = rlen;
	iv.p[1].c = h->sb_id;

	pthread_mutex_lock(&qsc_lock);
	for (i = 0; ifd && i < QSC_MAX_IFD; i++) {
		struct tee_ioctl_param *pv = &iv.p[2 + 2 * n];
		struct qsc_bounce *b;

		if (ifd->data[i].fd <= 0)
			continue;
		b = bounce_get(ifd->data[i].fd);
		if (!b) {
			pthread_mutex_unlock(&qsc_lock);
			errno = ENOMEM;
			return -1;
		}
		memcpy(b->shm, b->dma, b->len);
		pv[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
		pv[0].a = ifd->data[i].cmd_buf_offset;
		pv[0].b = width;
		pv[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
		pv[1].a = 0;
		pv[1].b = b->len;
		pv[1].c = b->shm_id;
		bs[n++] = b;
	}
	iv.a.num_params = 2 + 2 * n;
	bd.buf_len = sizeof(iv.a) + iv.a.num_params * sizeof(iv.p[0]);

	r = ioctl(qsc_cfd, TEE_IOC_INVOKE, &bd);
	if (!r)
		for (i = 0; i < n; i++)
			memcpy(bs[i]->dma, bs[i]->shm, bs[i]->len);
	pthread_mutex_unlock(&qsc_lock);

	if (r) {
		ALOGE("%s: invoke failed: %s", h->name, strerror(errno));
		return -1;
	}
	ALOGD("%s: cmd %u/%u ok, %d patched", h->name, slen, rlen, n);
	return 0;
}

int QSEECom_send_cmd(struct QSEECom_handle *handle, void *send_buf,
		     uint32_t sbuf_len, void *rcv_buf, uint32_t rbuf_len)
{
	return send(handle, send_buf, sbuf_len, rcv_buf, rbuf_len, NULL, 4);
}

int QSEECom_send_modified_cmd(struct QSEECom_handle *handle, void *send_buf,
			      uint32_t sbuf_len, void *resp_buf, uint32_t rbuf_len,
			      struct QSEECom_ion_fd_info *ifd)
{
	return send(handle, send_buf, sbuf_len, resp_buf, rbuf_len, ifd, 4);
}

int QSEECom_send_modified_cmd_64(struct QSEECom_handle *handle, void *send_buf,
				 uint32_t sbuf_len, void *resp_buf,
				 uint32_t rbuf_len,
				 struct QSEECom_ion_fd_info *ifd)
{
	return send(handle, send_buf, sbuf_len, resp_buf, rbuf_len, ifd, 8);
}

int QSEECom_get_app_info(struct QSEECom_handle *handle,
			 struct qseecom_app_info *info)
{
	struct qsc_handle *h = (struct qsc_handle *)handle;

	if (!h || !info) {
		errno = EINVAL;
		return -1;
	}
	/* Same values the stock library reports for each architecture. */
	info->is_secure_app_64bit = h->app64;
	info->required_sg_buffer_size = h->app64 ? 0xc000 : 0x8000;
	return 0;
}

int QSEECom_app_load_query(struct QSEECom_handle *handle, char *app_name)
{
	uint32_t s;
	int fd, r;

	(void)handle;
	pthread_mutex_lock(&qsc_lock);
	fd = ctx_get(false);
	r = fd >= 0 && app_name && !session_open(fd, app_name, &s);
	if (r)
		session_close(fd, s);
	pthread_mutex_unlock(&qsc_lock);
	/* Downstream: QSEECOM_APP_ALREADY_LOADED (2) / QSEECOM_APP_NOT_LOADED (1) */
	return r ? 2 : 1;
}

/* Listener and key management stay with the TEE supplicant. */
#define QSC_UNSUPPORTED(fn)						\
	int fn(void)							\
	{								\
		ALOGE(#fn " is not supported on the TEE driver");	\
		errno = ENOSYS;						\
		return -1;						\
	}

QSC_UNSUPPORTED(QSEECom_register_listener)
QSC_UNSUPPORTED(QSEECom_unregister_listener)
QSC_UNSUPPORTED(QSEECom_receive_req)
QSC_UNSUPPORTED(QSEECom_send_resp)
QSC_UNSUPPORTED(QSEECom_send_modified_resp)
QSC_UNSUPPORTED(QSEECom_send_modified_resp_64)
QSC_UNSUPPORTED(QSEECom_send_service_cmd)
QSC_UNSUPPORTED(QSEECom_load_external_elf)
QSC_UNSUPPORTED(QSEECom_unload_external_elf)
QSC_UNSUPPORTED(QSEECom_create_key)
QSC_UNSUPPORTED(QSEECom_wipe_key)
QSC_UNSUPPORTED(QSEECom_update_key_user_info)
QSC_UNSUPPORTED(QSEECom_clear_key)

int QSEECom_set_bandwidth(struct QSEECom_handle *handle, bool high)
{
	(void)handle;
	(void)high;
	return 0;
}

int QSEECom_scale_bus_bandwidth(struct QSEECom_handle *handle, int mode)
{
	(void)handle;
	(void)mode;
	return 0;
}
