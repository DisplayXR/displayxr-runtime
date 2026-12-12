// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, POSIX: the receipt store and the dpkg database (see
 *         get_store_posix.h).
 */

#include "get_store_posix.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

//! The most this store reads of one file: a receipt is a few hundred bytes.
#define MAX_RECEIPT_BYTES (64 * 1024)

bool
dxr_posix_receipt_id_ok(const char *id)
{
	return id != NULL && id[0] != '\0' && id[0] != '.' && strlen(id) < 96 && strpbrk(id, "/\\") == NULL &&
	       dxr_arg_ok(id);
}

//! Reads at most @p max bytes of a regular file that is not a symbolic link. The caller frees.
static char *
read_small(const char *path, size_t max, size_t *len)
{
	const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > max) {
		close(fd);
		return NULL;
	}
	char *buf = (char *)malloc((size_t)st.st_size + 1);
	size_t got = 0;
	while (buf != NULL && got < (size_t)st.st_size) {
		const ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break;
		}
		got += (size_t)n;
	}
	close(fd);
	if (buf == NULL || got != (size_t)st.st_size) {
		free(buf);
		return NULL;
	}
	buf[got] = '\0';
	*len = got;
	return buf;
}

//! Write @p data to `<dir>/<name>` through `<dir>/.<name>.tmp` and a rename.
static bool
write_atomic(const char *dir, const char *name, const char *data, size_t n)
{
	char tmp[1024], dst[1024];
	if ((size_t)snprintf(tmp, sizeof(tmp), "%s/.%s.tmp", dir, name) >= sizeof(tmp) ||
	    (size_t)snprintf(dst, sizeof(dst), "%s/%s", dir, name) >= sizeof(dst)) {
		return false;
	}
	(void)unlink(tmp);
	const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (fd < 0) {
		return false;
	}
	size_t done = 0;
	while (done < n) {
		const ssize_t w = write(fd, data + done, n - done);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			break;
		}
		done += (size_t)w;
	}
	const bool ok = done == n && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp, dst) != 0) {
		(void)unlink(tmp);
		return false;
	}
	return true;
}

bool
dxr_posix_receipt_read(const char *dir, const char *id, struct dxr_receipt *r)
{
	memset(r, 0, sizeof(*r));
	if (!dxr_posix_receipt_id_ok(id)) {
		return false;
	}
	char path[1024];
	if ((size_t)snprintf(path, sizeof(path), "%s/%s.json", dir, id) >= sizeof(path)) {
		return false;
	}
	size_t len = 0;
	char *text = read_small(path, MAX_RECEIPT_BYTES, &len);
	const bool ok = text != NULL && dxr_receipt_from_json(text, len, id, r);
	free(text);
	return ok;
}

bool
dxr_posix_receipt_write(const char *dir, const struct dxr_receipt *r)
{
	if (!dxr_posix_receipt_id_ok(r->id)) {
		return false;
	}
	char name[128];
	(void)snprintf(name, sizeof(name), "%s.json", r->id);
	char *json = dxr_receipt_to_json(r);
	if (json == NULL) {
		return false;
	}
	const bool ok = write_atomic(dir, name, json, strlen(json));
	cJSON_free(json);
	return ok;
}

bool
dxr_posix_receipt_delete(const char *dir, const char *id)
{
	char path[1024];
	if (!dxr_posix_receipt_id_ok(id) ||
	    (size_t)snprintf(path, sizeof(path), "%s/%s.json", dir, id) >= sizeof(path)) {
		return false;
	}
	return unlink(path) == 0;
}

int
dxr_posix_receipts_all(const char *dir, struct dxr_receipt *out, int max)
{
	DIR *d = opendir(dir);
	int n = 0;
	if (d == NULL) {
		return 0;
	}
	struct dirent *e;
	while (n < max && (e = readdir(d)) != NULL) {
		const size_t l = strlen(e->d_name);
		if (l <= 5 || strcmp(e->d_name + l - 5, ".json") != 0) {
			continue;
		}
		char id[128];
		(void)snprintf(id, sizeof(id), "%.*s", (int)(l - 5), e->d_name);
		if (dxr_posix_receipt_read(dir, id, &out[n])) {
			n++;
		}
	}
	closedir(d);
	return n;
}

bool
dxr_posix_serial_read(const char *dir, const char *name, long long *out)
{
	char path[1024];
	if ((size_t)snprintf(path, sizeof(path), "%s/%s.serial", dir, name) >= sizeof(path)) {
		return false;
	}
	size_t len = 0;
	char *text = read_small(path, 64, &len);
	if (text == NULL) {
		return false;
	}
	char *end = NULL;
	const long long v = strtoll(text, &end, 10);
	const bool ok = end != text;
	free(text);
	if (ok) {
		*out = v;
	}
	return ok;
}

bool
dxr_posix_serial_write(const char *dir, const char *name, long long v)
{
	char file[128], body[32];
	(void)snprintf(file, sizeof(file), "%s.serial", name);
	const int n = snprintf(body, sizeof(body), "%lld\n", v);
	return n > 0 && write_atomic(dir, file, body, (size_t)n);
}

bool
dxr_posix_pkg_version(const char *status_path, const char *package, char *out, size_t out_size)
{
	out[0] = '\0';
	// The status database of a desktop is a few MB; 64 MB is far beyond any.
	size_t len = 0;
	char *text = read_small(status_path, 64u * 1024u * 1024u, &len);
	if (text == NULL) {
		return false;
	}
	const bool ok = dxr_dpkg_status_version(text, len, package, out, out_size);
	free(text);
	return ok;
}

FILE *
dxr_posix_open_write(const char *path, bool append)
{
	int fd;
	if (append) {
		fd = open(path, O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
	} else {
		(void)unlink(path); // removes a symbolic link itself, never what it points at
		fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
	}
	if (fd < 0) {
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return NULL;
	}
	FILE *f = fdopen(fd, append ? "ab" : "wb");
	if (f == NULL) {
		close(fd);
	}
	return f;
}

bool
dxr_posix_dir_root_only(const char *path)
{
	struct stat st;
	return path != NULL && lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 &&
	       (st.st_mode & 022) == 0;
}

bool
dxr_posix_deb_package(const char *dpkg_deb, const char *path, char *out, size_t out_size)
{
	out[0] = '\0';
	int fds[2];
	if (pipe(fds) != 0) {
		return false;
	}
	(void)fflush(NULL);
	const pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return false;
	}
	if (pid == 0) {
		const int null_fd = open("/dev/null", O_RDWR);
		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			(void)dup2(null_fd, STDERR_FILENO);
			close(null_fd);
		}
		(void)dup2(fds[1], STDOUT_FILENO);
		close(fds[0]);
		close(fds[1]);
		char *const argv[] = {(char *)dpkg_deb, (char *)"-f", (char *)path, (char *)"Package", NULL};
		char *const envp[] = {(char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin", (char *)"LANG=C", NULL};
		execve(dpkg_deb, argv, envp);
		_exit(127);
	}
	close(fds[1]);
	(void)fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
	char buf[256];
	size_t len = 0;
	int status = 0;
	bool done = false;
	for (int waited = 0; waited < 60000; waited += 10) {
		for (;;) {
			const ssize_t n = read(fds[0], buf + len, sizeof(buf) - 1 - len);
			if (n <= 0) {
				break;
			}
			len += (size_t)n;
			if (len >= sizeof(buf) - 1) {
				break;
			}
		}
		const pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == pid) {
			done = true;
			ssize_t n;
			while (len < sizeof(buf) - 1 && (n = read(fds[0], buf + len, sizeof(buf) - 1 - len)) > 0) {
				len += (size_t)n;
			}
			break;
		}
		struct timespec nap = {0, 10 * 1000 * 1000};
		(void)nanosleep(&nap, NULL);
	}
	close(fds[0]);
	if (!done) {
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, &status, 0);
		return false;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		return false;
	}
	buf[len] = '\0';
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ')) {
		buf[--len] = '\0';
	}
	if (!dxr_deb_package_ok(buf)) {
		return false;
	}
	(void)snprintf(out, out_size, "%s", buf);
	return true;
}
