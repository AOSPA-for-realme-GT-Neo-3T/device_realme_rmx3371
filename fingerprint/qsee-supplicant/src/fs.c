// SPDX-License-Identifier: BSD-2-Clause
#include "handle_db.h"
#include "qsee_protocol.h"
#include "qsee_supplicant.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct fs_handle {
	int host_fd;
};

static struct handle_db handles = HANDLE_DB_INITIALIZER;
static int last_error;

#define FS_HANDLE_BASE 3

static int reply(void *buffer, uint32_t command, int32_t result)
{
	struct qs_fs_response *response = buffer;

	response->command = command;
	response->result = result;
	return 0;
}

static int fail(void *buffer, uint32_t command)
{
	last_error = errno;
	return reply(buffer, command, -1);
}

/* MinkIPC fs_msg.h tz_stat / tz_file_fstat_rsp_t (also lstat). */
struct qs_tz_stat {
	uint64_t st_dev;
	unsigned char pad0[4];
	uint32_t st_ino32;
	uint32_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;
	uint32_t st_gid;
	uint64_t st_rdev;
	unsigned char pad3[4];
	int64_t st_size;
	uint32_t st_blksize;
	uint64_t st_blocks;
	uint32_t st_atim, st_atim_nsec;
	uint32_t st_mtim, st_mtim_nsec;
	uint32_t st_ctim, st_ctim_nsec;
	uint64_t st_ino;
} __attribute__((packed));

struct qs_fs_stat_response {
	uint32_t command;
	struct qs_tz_stat buf;
	int32_t ret;
} __attribute__((packed));

_Static_assert(sizeof(struct qs_tz_stat) == 96, "tz_stat layout");

static int stat_reply(void *buffer, uint32_t command, const struct stat *st)
{
	struct qs_fs_stat_response *r = buffer;

	memset(r, 0, sizeof(*r));
	r->command = command;
	if (!st) {
		last_error = errno;
		r->ret = -1;
		return 0;
	}
	r->buf.st_dev = st->st_dev;
	r->buf.st_mode = st->st_mode;
	r->buf.st_nlink = st->st_nlink;
	r->buf.st_uid = st->st_uid;
	r->buf.st_gid = st->st_gid;
	r->buf.st_rdev = st->st_rdev;
	r->buf.st_size = st->st_size;
	r->buf.st_blksize = st->st_blksize;
	r->buf.st_blocks = st->st_blocks;
	r->buf.st_atim = st->st_atim.tv_sec;
	r->buf.st_atim_nsec = st->st_atim.tv_nsec;
	r->buf.st_mtim = st->st_mtim.tv_sec;
	r->buf.st_mtim_nsec = st->st_mtim.tv_nsec;
	r->buf.st_ctim = st->st_ctim.tv_sec;
	r->buf.st_ctim_nsec = st->st_ctim.tv_nsec;
	r->buf.st_ino = st->st_ino;
	r->ret = 0;
	return 0;
}

static struct fs_handle *lookup(int id)
{
	struct fs_handle *handle;

	if (id < FS_HANDLE_BASE)
		handle = NULL;
	else
		handle = handle_lookup(&handles, id - FS_HANDLE_BASE);
	if (!handle)
		errno = EBADF;
	return handle;
}

static int add_handle(int fd)
{
	struct fs_handle *handle;
	int id;

	handle = malloc(sizeof(*handle));
	if (!handle)
		return -1;
	handle->host_fd = fd;
	id = handle_get(&handles, handle);
	if (id < 0) {
		free(handle);
		return -1;
	}
	return id + FS_HANDLE_BASE;
}

static int close_handle(int id)
{
	struct fs_handle *handle;

	if (id < FS_HANDLE_BASE)
		handle = NULL;
	else
		handle = handle_put(&handles, id - FS_HANDLE_BASE);
	if (!handle) {
		errno = EBADF;
		return -1;
	}
	close(handle->host_fd);
	free(handle);
	return 0;
}

static void close_reset_handle(int id, void *ptr, void *arg)
{
	struct fs_handle *handle = ptr;

	(void)id;
	(void)arg;
	close(handle->host_fd);
	free(handle);
}

void qs_fs_reset(void)
{
	handle_foreach_put(&handles, close_reset_handle, NULL);
	handle_db_destroy(&handles);
	last_error = 0;
}

static int normalize(const char *input, char *path, size_t size)
{
	return qs_normalize_path(input, QS_PROTOCOL_NAME_SIZE, path, size);
}

int qs_fs_dispatch(struct qs_store *s, void *buffer, size_t size)
{
	struct qs_fs_path_request *path_request = buffer;
	struct qs_fs_open_request *open_request = buffer;
	struct qs_fs_create_request *create_request = buffer;
	struct qs_fs_fd_request *fd_request = buffer;
	struct qs_fs_read_request *read_request = buffer;
	struct qs_fs_read_response *read_response = buffer;
	struct qs_fs_write_request *write_request = buffer;
	struct qs_fs_lseek_request *lseek_request = buffer;
	struct qs_fs_mkdir_request *mkdir_request = buffer;
	struct qs_fs_rename_request *rename_request = buffer;
	struct fs_handle *h;
	uint32_t command, count, flags;
	char path[512], path2[512], leaf[256], leaf2[256];
	int id, fd, rc, parent = -1, parent2 = -1;
	ssize_t n;

	if (!s || !buffer || size < QS_FS_BUFFER_SIZE)
		return -EINVAL;
	command = path_request->command;
	if (getenv("QS_TRACE")) {
		if (command == QS_FS_OPEN || command == QS_FS_CREAT ||
		    command == QS_FS_UNLINK || command == QS_FS_REMOVE ||
		    command == QS_FS_RMDIR || command == QS_FS_MKDIR ||
		    command == QS_FS_RENAME)
			fprintf(stderr, "event=fs cmd=0x%x path=\"%.*s\"%s\n", command,
				(int)QS_PROTOCOL_NAME_SIZE, path_request->pathname,
				command == QS_FS_OPEN ? (open_request->flags & O_CREAT ?
				" create" : "") : "");
		else
			fprintf(stderr, "event=fs cmd=0x%x fd=%d\n", command, fd_request->fd);
	}
	switch (command) {
	case QS_FS_OPEN:
		if (normalize(open_request->pathname, path, sizeof(path)))
			return fail(buffer, command);
		flags = (uint32_t)open_request->flags;
		if (qs_open_parent(s, path, (flags & O_CREAT) != 0,
				   &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		fd = openat(parent, leaf, (int)flags | O_CLOEXEC | O_NOFOLLOW,
			    s->file_mode);
		close(parent);
		if (fd < 0)
			return fail(buffer, command);
		id = add_handle(fd);
		if (id < 0) {
			close(fd);
			return fail(buffer, command);
		}
		return reply(buffer, command, id);
	case QS_FS_CREAT:
		if (normalize(create_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, true, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		fd = openat(parent, leaf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
			    create_request->mode & s->file_mode);
		close(parent);
		if (fd < 0)
			return fail(buffer, command);
		id = add_handle(fd);
		if (id < 0) {
			close(fd);
			return fail(buffer, command);
		}
		return reply(buffer, command, id);
	case QS_FS_READ:
		h = lookup(read_request->fd);
		if (!h)
			return fail(buffer, command);
		count = read_request->count;
		if (count > sizeof(read_response->data))
			count = sizeof(read_response->data);
		n = read(h->host_fd, read_response->data, count);
		if (n < 0)
			last_error = errno;
		read_response->command = command;
		read_response->result = (int32_t)n;
		return 0;
	case QS_FS_WRITE:
		h = lookup(write_request->fd);
		if (!h)
			return fail(buffer, command);
		count = write_request->count;
		if (count > sizeof(write_request->data)) {
			errno = EINVAL;
			return fail(buffer, command);
		}
		n = write(h->host_fd, write_request->data, count);
		if (n < 0)
			return fail(buffer, command);
		return reply(buffer, command, (int32_t)n);
	case QS_FS_CLOSE:
		return close_handle(fd_request->fd) ?
		       fail(buffer, command) : reply(buffer, command, 0);
	case QS_FS_LSEEK:
		h = lookup(lseek_request->fd);
		if (!h)
			return fail(buffer, command);
		n = lseek(h->host_fd, lseek_request->offset, lseek_request->whence);
		return n < 0 ? fail(buffer, command) :
		       reply(buffer, command, (int32_t)n);
	case QS_FS_UNLINK:
	case QS_FS_REMOVE:
		if (normalize(path_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, false, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		rc = unlinkat(parent, leaf, 0);
		close(parent);
		return rc ? fail(buffer, command) : reply(buffer, command, 0);
	case QS_FS_RMDIR:
		if (normalize(path_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, false, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		rc = unlinkat(parent, leaf, AT_REMOVEDIR);
		close(parent);
		return rc ? fail(buffer, command) : reply(buffer, command, 0);
	case QS_FS_MKDIR:
		if (normalize(mkdir_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, true, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		rc = mkdirat(parent, leaf, mkdir_request->mode & s->dir_mode);
		close(parent);
		if (rc && errno == EEXIST)
			rc = 0;
		return rc ? fail(buffer, command) : reply(buffer, command, 0);
	case QS_FS_SYNC:
		h = lookup(fd_request->fd);
		if (!h)
			return fail(buffer, command);
		return fsync(h->host_fd) ? fail(buffer, command) :
		       reply(buffer, command, 0);
	case QS_FS_RENAME:
		if (normalize(rename_request->old_filename, path, sizeof(path)) ||
		    qs_normalize_path(rename_request->new_filename,
				      sizeof(rename_request->new_filename),
				      path2, sizeof(path2)) ||
		    qs_open_parent(s, path, false, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		if (qs_open_parent(s, path2, true, &parent2, leaf2, sizeof(leaf2))) {
			rc = errno;
			close(parent);
			errno = rc;
			return fail(buffer, command);
		}
		rc = renameat(parent, leaf, parent2, leaf2);
		close(parent);
		close(parent2);
		return rc ? fail(buffer, command) : reply(buffer, command, 0);
	case QS_FS_FSTAT:
		h = lookup(fd_request->fd);
		if (!h)
			return stat_reply(buffer, command, NULL);
		{
			struct stat st;

			if (fstat(h->host_fd, &st))
				return stat_reply(buffer, command, NULL);
			return stat_reply(buffer, command, &st);
		}
	case QS_FS_LSTAT:
		if (normalize(path_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, false, &parent, leaf, sizeof(leaf)))
			return stat_reply(buffer, command, NULL);
		{
			struct stat st;

			rc = fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW);
			close(parent);
			return stat_reply(buffer, command, rc ? NULL : &st);
		}
	case QS_FS_TESTDIR:
		if (normalize(path_request->pathname, path, sizeof(path)) ||
		    qs_open_parent(s, path, false, &parent, leaf, sizeof(leaf)))
			return fail(buffer, command);
		fd = openat(parent, leaf, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		close(parent);
		if (fd < 0)
			return fail(buffer, command);
		close(fd);
		return reply(buffer, command, 0);
	case QS_FS_GET_ERRNO:
		return reply(buffer, command, last_error);
	case QS_FS_END:
		return reply(buffer, command, 0);
	default:
		errno = ENOSYS;
		return fail(buffer, command);
	}
}
