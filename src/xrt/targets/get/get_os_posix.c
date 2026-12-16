// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, the Linux half (get_os.h; ADR-064 step 5): root as the
 *         elevation, a root-owned download cache, receipts under
 *         /var/lib/displayxr/catalog, the detached Ed25519 signature of each
 *         asset, and `apt-get` for the `deb` installer kind.
 *
 * Nothing here goes through a shell: every child is a fixed argv started
 * with execve, with a fixed environment, stdin from /dev/null and stdout sent
 * to stderr (the engine's stdout carries only its results). Every wait is
 * bounded.
 */

#include "get.h"
#include "get_core.h"
#include "get_os.h"
#include "get_sig.h"
#include "get_store_posix.h"

#include "util/u_sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

//! Where root keeps verified downloads: root-owned and not writable by anyone else.
#define ROOT_CACHE_PARENT "/var/cache/displayxr"
#define ROOT_CACHE_DIR ROOT_CACHE_PARENT "/catalog"
#define STATE_PARENT "/var/lib/displayxr"

#define APT_GET "/usr/bin/apt-get"
#define DPKG_DEB "/usr/bin/dpkg-deb"

//! How long apt-get is waited for. Still running after this: reported as failed, not killed.
#define CHILD_WAIT_MS (60u * 60u * 1000u)
//! #2841: how often a running child is reported.
#define CHILD_HEARTBEAT_MS (30u * 1000u)
//! How long apt-get waits for the dpkg lock another package manager holds.
#define APT_LOCK_TIMEOUT "DPkg::Lock::Timeout=300"

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

bool
dxr_os_is_admin(void)
{
	return geteuid() == 0;
}

void
dxr_os_sleep_ms(unsigned ms)
{
	struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
	}
}

static uint64_t
now_ms(void)
{
	struct timespec ts;
	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/*
 * Directories.
 */

//! A directory root owns that nobody else may write: what root may verify a file in and then install it from.
static bool
root_dir_ok(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == 0 && (st.st_mode & 022) == 0;
}

//! Make @p path (0755) when absent, then require root_dir_ok when @p root.
static bool
ensure_dir(const char *path, bool root)
{
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	if (root) {
		return root_dir_ok(path);
	}
	struct stat st;
	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

//! The non-root cache: $XDG_CACHE_HOME/displayxr/catalog, else ~/.cache/displayxr/catalog.
static bool
user_cache_dir(char *out, size_t cap, bool create)
{
	const char *xdg = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char base[3072];
	if (xdg != NULL && xdg[0] == '/') {
		(void)snprintf(base, sizeof(base), "%s", xdg);
	} else if (home != NULL && home[0] == '/') {
		(void)snprintf(base, sizeof(base), "%s/.cache", home);
	} else {
		return false;
	}
	char mid[3200];
	(void)snprintf(mid, sizeof(mid), "%s/displayxr", base);
	if ((size_t)snprintf(out, cap, "%s/catalog", mid) >= cap) {
		return false;
	}
	if (!create) {
		return true;
	}
	return ensure_dir(base, false) && ensure_dir(mid, false) && ensure_dir(out, false);
}

bool
dxr_os_downloads_dir(char *out, size_t cap, bool create)
{
	if (geteuid() != 0) {
		return user_cache_dir(out, cap, create);
	}
	(void)snprintf(out, cap, "%s", ROOT_CACHE_DIR);
	if (!create) {
		return true;
	}
	// The file verified here is the file apt-get installs: nobody but root may
	// be able to replace it in between, so neither directory may be writable
	// by anyone else (or be a symbolic link someone else planted).
	if (!ensure_dir(ROOT_CACHE_PARENT, true) || !ensure_dir(ROOT_CACHE_DIR, true)) {
		dxr_log("download cache %s is not a root-owned directory only root can write -- refusing to use it\n",
		        ROOT_CACHE_DIR);
		return false;
	}
	return true;
}

void
dxr_os_asset_path(char *out, size_t cap, const char *dir, const char *sha, const char *file, const char *suffix)
{
	(void)snprintf(out, cap, "%s/%s-%s%s", dir, sha, file, suffix);
}

bool
dxr_os_out_dir(const char *utf8, char *out, size_t cap)
{
	if ((size_t)snprintf(out, cap, "%s", utf8) >= cap) {
		return false;
	}
	if (mkdir(out, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	// As root, write only where nobody else can plant a file or a link under
	// the name dxr-get is about to use (the .part and the finished file are
	// opened without following links as well, get_http_curl.c).
	if (geteuid() == 0 && !dxr_posix_dir_root_only(out)) {
		dxr_log(
		    "--out %s: as root dxr-get writes only into a directory owned by root that nobody else can "
		    "write (and that is not a symbolic link)\n",
		    out);
		return false;
	}
	struct stat st;
	return stat(out, &st) == 0 && S_ISDIR(st.st_mode);
}

uint64_t
dxr_os_file_size(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0 && S_ISREG(st.st_mode) ? (uint64_t)st.st_size : 0;
}

bool
dxr_os_path_exists(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}

void
dxr_os_delete(const char *path)
{
	(void)unlink(path);
}

bool
dxr_os_rename(const char *from, const char *to)
{
	return rename(from, to) == 0;
}

bool
dxr_os_read_whole_file(const char *path, char **out, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return false;
	}
	(void)fseek(f, 0, SEEK_END);
	long n = ftell(f);
	(void)fseek(f, 0, SEEK_SET);
	if (n < 0 || n > 8 * 1024 * 1024) {
		fclose(f);
		return false;
	}
	*out = (char *)malloc((size_t)n + 1);
	if (*out == NULL) {
		fclose(f);
		return false;
	}
	*len = fread(*out, 1, (size_t)n, f);
	(*out)[*len] = '\0';
	fclose(f);
	return *len == (size_t)n;
}

/*
 * Receipts and serials: /var/lib/displayxr/catalog, written by root only.
 */

//! The state directory, made when root and absent. false when it cannot be trusted.
static bool
state_dir_for_write(void)
{
	if (geteuid() != 0) {
		return false;
	}
	return ensure_dir(STATE_PARENT, true) && ensure_dir(DXR_POSIX_STATE_DIR, true);
}

bool
dxr_os_receipt_read(const char *id, struct dxr_receipt *r)
{
	return dxr_posix_receipt_read(DXR_POSIX_STATE_DIR, id, r);
}

bool
dxr_os_receipt_write(const struct dxr_receipt *r)
{
	return state_dir_for_write() && dxr_posix_receipt_write(DXR_POSIX_STATE_DIR, r);
}

void
dxr_os_receipt_delete(const char *id)
{
	if (geteuid() == 0) {
		(void)dxr_posix_receipt_delete(DXR_POSIX_STATE_DIR, id);
	}
}

int
dxr_os_receipts_all(struct dxr_receipt *out, int max)
{
	return dxr_posix_receipts_all(DXR_POSIX_STATE_DIR, out, max);
}

bool
dxr_os_serial_read(const char *name, long long *out)
{
	return dxr_posix_serial_read(DXR_POSIX_STATE_DIR, name, out);
}

void
dxr_os_serial_write(const char *name, long long v)
{
	// As on Windows: a process that may not write it (not root) leaves it.
	if (state_dir_for_write()) {
		(void)dxr_posix_serial_write(DXR_POSIX_STATE_DIR, name, v);
	}
}

/*
 * The machine, as get_core.c sees it: files and dpkg. No registry, no
 * services: rules of those kinds never match here.
 */

static bool
env_file_exists(void *u, const char *path)
{
	(void)u;
	return dxr_file_exists(path);
}

static bool
env_pkg_version(void *u, const char *package, char *out, size_t n)
{
	(void)u;
	return dxr_posix_pkg_version(DXR_POSIX_DPKG_STATUS, package, out, n);
}

void
dxr_os_env_init(struct dxr_env *env)
{
	env->file_exists = env_file_exists;
	env->pkg_version = env_pkg_version;
}

/*
 * The detached signature.
 */

/*!
 * The body of `<url>.sig` for the first of the asset's URLs that has one. A
 * URL under api.github.com is skipped: an API asset URL has no `.sig` beside
 * it. @p network_only: every attempt failed for a transport reason.
 */
static char *
fetch_sig(const cJSON *asset, bool *network_only)
{
	*network_only = true;
	bool tried = false;
	const cJSON *u;
	cJSON_ArrayForEach(u, cJSON_GetObjectItemCaseSensitive(asset, "urls"))
	{
		if (!cJSON_IsString(u) || strstr(u->valuestring, "api.github.com") != NULL) {
			continue;
		}
		char url[2100];
		if ((size_t)snprintf(url, sizeof(url), "%s.sig", u->valuestring) >= sizeof(url)) {
			continue;
		}
		tried = true;
		char *body = NULL;
		size_t len = 0;
		const int st = dxr_http_get_mem(url, &body, &len, 4096);
		if (st == 200 && body != NULL) {
			*network_only = false;
			return body;
		}
		free(body);
		if (st >= 0) {
			*network_only = false; // the server answered: there is no signature there
		}
	}
	if (!tried) {
		*network_only = false;
	}
	return NULL;
}

int
dxr_os_verify_signature(const struct dxr_catalog *c,
                        const cJSON *item,
                        const cJSON *asset,
                        const char *path,
                        const char *name,
                        bool allow_unsigned)
{
	char why[256];
	if (allow_unsigned) { // a test-root-key build only (dxr_dev_switches_resolve)
		dxr_log("%s: WARNING detached signature check skipped (DXR_GET_ALLOW_UNSIGNED, test-root-key build)\n",
		        name);
		return DXR_GET_OK;
	}
	uint8_t pub[32];
	char kid[9];
	if (dxr_asset_ed25519_key(c, item, asset, pub, kid, why, sizeof(why)) != DXR_GET_OK) {
		dxr_log("%s: %s -- refusing\n", name, why);
		return DXR_GET_VERIFY;
	}
	bool network_only = false;
	char *sig = fetch_sig(asset, &network_only);
	if (sig == NULL && network_only) {
		dxr_log("%s: its detached signature (.sig) could not be downloaded -- nothing was installed\n", name);
		return DXR_GET_DOWNLOAD;
	}
	const int r = dxr_asset_verify_detached(c, item, asset, path, sig, why, sizeof(why));
	free(sig);
	if (r != DXR_GET_OK) {
		dxr_log("%s: %s -- refusing\n", name, why);
		return DXR_GET_VERIFY;
	}
	char signed_by[256];
	(void)snprintf(signed_by, sizeof(signed_by), "%s", why);
	// The package the file itself declares, read before any installer runs:
	// it must be the one the catalog says the asset installs (and removes).
	char file_pkg[128];
	if (!dxr_posix_deb_package(DPKG_DEB, path, file_pkg, sizeof(file_pkg))) {
		dxr_log("%s: the downloaded file's Package field cannot be read (%s -f) -- refusing\n", name, DPKG_DEB);
		return DXR_GET_VERIFY;
	}
	if (dxr_deb_asset_rules(item, asset, file_pkg, why, sizeof(why)) != DXR_GET_OK) {
		dxr_log("%s: %s -- refusing\n", name, why);
		return DXR_GET_VERIFY;
	}
	dxr_log("%s: verified (sha256 ok, Ed25519 %s, package %s)\n", name, signed_by, file_pkg);
	return DXR_GET_OK;
}

/*
 * Children: a fixed argv, a fixed environment, no shell.
 */

static char *const k_child_env[] = {
    "PATH=/usr/sbin:/usr/bin:/sbin:/bin",
    "DEBIAN_FRONTEND=noninteractive",
    "LANG=C.UTF-8",
    NULL,
};

//! Runs @p argv and waits a bounded time. @p what: "installer" / "uninstaller".
static int
run_child(const char *name, char *const argv[], const char *what)
{
	char line[1024];
	size_t l = 0;
	for (int i = 0; argv[i] != NULL && l < sizeof(line); i++) {
		l += (size_t)snprintf(line + l, sizeof(line) - l, "%s%s", i ? " " : "", argv[i]);
	}
	dxr_log("%s: running %s %s\n", name, what, line);
	(void)fflush(NULL);
	const pid_t pid = fork();
	if (pid < 0) {
		dxr_log("%s: cannot start the %s (%s)\n", name, what, strerror(errno));
		return DXR_GET_CHILD;
	}
	if (pid == 0) {
		const int null_fd = open("/dev/null", O_RDONLY);
		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			close(null_fd);
		}
		(void)dup2(STDERR_FILENO, STDOUT_FILENO); // the engine's stdout is for its results only
		execve(argv[0], argv, k_child_env);
		_exit(127);
	}
	// #2841: a line every CHILD_HEARTBEAT_MS while the child runs, so a caller
	// that bounds its wait by time without output can tell "busy" from "hung".
	const uint64_t start = now_ms();
	uint64_t next_beat = start + CHILD_HEARTBEAT_MS;
	int status = 0;
	for (;;) {
		const pid_t done = waitpid(pid, &status, WNOHANG);
		if (done == pid) {
			break;
		}
		if (done < 0 && errno != EINTR) {
			dxr_log("%s: lost the %s (%s)\n", name, what, strerror(errno));
			return DXR_GET_CHILD;
		}
		const uint64_t now = now_ms();
		if (now - start >= CHILD_WAIT_MS) {
			dxr_log("%s: the %s is still running after %u minutes -- not waiting any longer\n", name, what,
			        CHILD_WAIT_MS / 60000u);
			return DXR_GET_CHILD;
		}
		if (now >= next_beat) {
			dxr_log("%s: the %s is still running (%u s)\n", name, what, (unsigned)((now - start) / 1000u));
			next_beat += CHILD_HEARTBEAT_MS;
		}
		dxr_os_sleep_ms(100);
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
			dxr_log("%s: the %s could not be started (%s)\n", name, what, argv[0]);
		} else {
			dxr_log("%s: %s exited with %d\n", name, what,
			        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
		}
		return DXR_GET_CHILD;
	}
	return DXR_GET_OK;
}

int
dxr_os_run_installer(const char *name, const char *path, const cJSON *asset, bool reinstall)
{
	// dxr_asset_check let only `deb` through; checked again because the next
	// line hands the file to the package manager as root.
	const char *kind = jstr(cJSON_GetObjectItemCaseSensitive(asset, "installer"), "kind");
	if (kind == NULL || strcmp(kind, "deb") != 0 || path[0] != '/') {
		dxr_log("%s: installer kind \"%s\" is not run by this dxr-get\n", name, kind ? kind : "(none)");
		return DXR_GET_CHILD;
	}
	// `apt-get install <local .deb>`: dependencies resolve from the system's
	// repositories, as `apt install ./x.deb` does. A path with a '/' is a file
	// to apt. `--reinstall` for a rebuild: the same version, other bytes.
	char *argv[16];
	int n = 0;
	argv[n++] = (char *)APT_GET;
	argv[n++] = (char *)"install";
	argv[n++] = (char *)"-y";
	argv[n++] = (char *)"-q";
	argv[n++] = (char *)"-o";
	argv[n++] = (char *)APT_LOCK_TIMEOUT;
	argv[n++] = (char *)"-o";
	argv[n++] = (char *)"Dpkg::Options::=--force-confdef";
	argv[n++] = (char *)"-o";
	argv[n++] = (char *)"Dpkg::Options::=--force-confold";
	if (reinstall) {
		argv[n++] = (char *)"--reinstall";
	}
	argv[n++] = (char *)path;
	argv[n] = NULL;
	int r = run_child(name, argv, "installer");
	if (r == DXR_GET_OK) {
		dxr_log("%s: installed\n", name);
	}
	return r;
}

void
dxr_os_uninstall_command(const cJSON *asset, char *out, size_t cap)
{
	// `{ "kind": "package", "name" }`: what the receipt records is the exact
	// command dxr_os_run_uninstaller accepts back, nothing else.
	(void)dxr_package_uninstall_command(asset, out, cap);
}

int
dxr_os_run_uninstaller(const char *name, const char *command)
{
	char pkg[128];
	if (!dxr_package_of_uninstall_command(command, pkg, sizeof(pkg))) {
		dxr_log("%s: the recorded uninstall command is not one this dxr-get runs: %s\n", name, command);
		return DXR_GET_CHILD;
	}
	char *argv[] = {
	    (char *)APT_GET, (char *)"remove",         (char *)"-y", (char *)"-q",
	    (char *)"-o",    (char *)APT_LOCK_TIMEOUT, pkg,          NULL,
	};
	return run_child(name, argv, "uninstaller");
}

/*
 * The `probe` detect rule (get_os.h; dxr-get.md § Detection). The program is
 * started from the bytes that were checked: the file is opened once, hashed
 * through that descriptor and started from it with fexecve, so nothing that
 * renames or replaces the path in between is run. As root the file sits in
 * the root-owned cache (root_dir_ok); as a user, in that user's own cache.
 */

bool
dxr_os_native_arm64(void)
{
	return false;
}

int
dxr_os_probe_verify(const struct dxr_catalog *c,
                    const cJSON *item,
                    const cJSON *asset,
                    const char *path,
                    bool allow_unsigned,
                    char *reason,
                    size_t reason_size)
{
	if (allow_unsigned) { // a test-root-key build only (dxr_dev_switches_resolve)
		dxr_log(
		    "probe: WARNING detached signature check skipped (DXR_GET_ALLOW_UNSIGNED, test-root-key build)\n");
		return DXR_GET_OK;
	}
	// The detached Ed25519 signature travels inline in the signed catalog
	// (`signature.sig`): the probe's release is the vendor's, with no `.sig`.
	const char *sig = jstr(cJSON_GetObjectItemCaseSensitive(asset, "signature"), "sig");
	const int r = dxr_asset_verify_detached(c, item, asset, path, sig, reason, reason_size);
	return r == DXR_GET_OK ? DXR_GET_OK : DXR_GET_VERIFY;
}

int
dxr_os_probe_run(const char *path,
                 const cJSON *asset,
                 const char *signer,
                 bool allow_unsigned,
                 unsigned timeout_ms,
                 char *out,
                 size_t max_out,
                 size_t *out_len,
                 bool *truncated,
                 bool *timed_out,
                 int *exit_code,
                 char *reason,
                 size_t reason_size)
{
	(void)signer; // no OS signer check here: dxr_os_probe_verify checked the Ed25519 signature
	(void)allow_unsigned;
	*out_len = 0;
	*truncated = false;
	*timed_out = false;
	*exit_code = -1;
	reason[0] = '\0';
	const char *sha = jstr(asset, "sha256");
	if (sha == NULL) {
		(void)snprintf(reason, reason_size, "malformed probe entry");
		return DXR_GET_VERIFY;
	}
	const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		(void)snprintf(reason, reason_size, "cannot open the downloaded probe (%s)", strerror(errno));
		return DXR_GET_CHILD;
	}
	// The bytes about to start: hashed through the descriptor they start from.
	struct u_sha256 h;
	u_sha256_init(&h);
	static unsigned char buf[64 * 1024];
	for (;;) {
		const ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break;
		}
		u_sha256_update(&h, buf, (size_t)n);
	}
	uint8_t d[32];
	u_sha256_final(&h, d);
	char got[65];
	for (int i = 0; i < 32; i++) {
		(void)snprintf(got + 2 * i, 3, "%02x", d[i]);
	}
	if (strcmp(got, sha) != 0) {
		close(fd);
		(void)snprintf(reason, reason_size, "SHA-256 of the probe does not match the catalog");
		return DXR_GET_VERIFY;
	}
	// The cache keeps 0644 files: the owner (root, or the user in its own
	// cache) makes this one executable to start it.
	(void)fchmod(fd, 0755);

	int pipefd[2];
	if (pipe(pipefd) != 0) {
		close(fd);
		(void)snprintf(reason, reason_size, "cannot create a pipe (%s)", strerror(errno));
		return DXR_GET_CHILD;
	}
	(void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
	(void)fflush(NULL);
	const pid_t pid = fork();
	if (pid < 0) {
		close(fd);
		close(pipefd[0]);
		close(pipefd[1]);
		(void)snprintf(reason, reason_size, "cannot start the probe (%s)", strerror(errno));
		return DXR_GET_CHILD;
	}
	if (pid == 0) {
		(void)setpgid(0, 0); // its own group: a timeout stops everything it started
		const int null_fd = open("/dev/null", O_RDWR);
		if (null_fd >= 0) {
			(void)dup2(null_fd, STDIN_FILENO);
			(void)dup2(null_fd, STDERR_FILENO);
		}
		(void)dup2(pipefd[1], STDOUT_FILENO);
		char *argv[] = {(char *)"probe", NULL};
		fexecve(fd, argv, k_child_env);
		_exit(127);
	}
	(void)setpgid(pid, pid);
	close(pipefd[1]);
	close(fd);

	const uint64_t start = now_ms();
	for (;;) {
		const uint64_t spent = now_ms() - start;
		if (spent >= timeout_ms) {
			*timed_out = true;
			break;
		}
		const uint64_t left = timeout_ms - spent;
		struct pollfd p = {pipefd[0], POLLIN, 0};
		const int pr = poll(&p, 1, left < 100 ? (int)left : 100);
		if (pr < 0 && errno != EINTR) {
			break;
		}
		if (pr <= 0) {
			continue;
		}
		char chunk[4096];
		const ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break; // every writer closed: it exited (or closed its stdout)
		}
		if (*out_len + (size_t)n > max_out) {
			*truncated = true;
			break;
		}
		memcpy(out + *out_len, chunk, (size_t)n);
		*out_len += (size_t)n;
	}
	close(pipefd[0]);
	if (*timed_out || *truncated) {
		(void)kill(-pid, SIGKILL);
		(void)kill(pid, SIGKILL);
	}
	// Stdout is closed: it has the rest of its time to exit, then it is stopped.
	int status = 0;
	bool reaped = false;
	for (;;) {
		const pid_t w = waitpid(pid, &status, WNOHANG);
		if (w == pid) {
			reaped = true;
			break;
		}
		if (w < 0 && errno != EINTR) {
			break;
		}
		if (now_ms() - start >= timeout_ms) {
			if (!*truncated) {
				*timed_out = true;
			}
			(void)kill(-pid, SIGKILL);
			(void)kill(pid, SIGKILL);
			reaped = waitpid(pid, &status, 0) == pid;
			break;
		}
		dxr_os_sleep_ms(10);
	}
	out[*out_len] = '\0';
	if (!*timed_out && !*truncated && reaped && WIFEXITED(status)) {
		*exit_code = WEXITSTATUS(status);
		if (*exit_code == 127 && *out_len == 0) {
			(void)snprintf(reason, reason_size, "the probe could not be started");
			return DXR_GET_CHILD;
		}
	}
	return DXR_GET_OK;
}

/*
 * The service. On Linux it is a per-user systemd unit (socket-activated), not
 * a machine service root can stop and restart for every session. A package
 * of a class the service loads is picked up when the user's service next
 * starts; dxr-get says so instead of reaching into user sessions.
 */

bool
dxr_os_stop_service(void)
{
	dxr_log(
	    "note: the DisplayXR service runs per user; to load the new component now, run "
	    "`systemctl --user restart displayxr.service` in your session\n");
	return false;
}

void
dxr_os_start_service(void)
{}

bool
dxr_os_quiesce_service(void)
{
	return dxr_os_stop_service();
}

bool
dxr_os_files_in_use(const char *dir, char *which, size_t cap)
{
	(void)dir;
	(void)which;
	(void)cap;
	return false;
}

//! No update is ever started here, so none can be remembered; there is nothing to forget either.
bool
dxr_os_update_mark(const char *name, const char *build)
{
	(void)name;
	return build == NULL;
}

/*
 * Third-party licence acceptance: Windows only for now. Nothing here keeps the
 * evidence of an acceptance, so a prerequisite that names a licence is refused
 * (get_main.c, exit 44) rather than installed without it.
 */

bool
dxr_os_terms_supported(void)
{
	return false;
}

bool
dxr_os_terms_keep_copy(
    const char *sha256, const void *text, size_t len, char *path_out, size_t path_cap, char *why, size_t why_cap)
{
	(void)sha256;
	(void)text;
	(void)len;
	if (path_cap > 0) {
		path_out[0] = '\0';
	}
	(void)snprintf(why, why_cap, "%s", "keeping an accepted licence text is not supported on this platform yet");
	return false;
}

int
dxr_os_terms_record(
    const struct dxr_terms_evidence *e, char *who, size_t who_cap, const char **source, uint32_t *session)
{
	(void)e;
	if (who_cap > 0) {
		who[0] = '\0';
	}
	*source = "none";
	*session = 0;
	return -1;
}

int
main(int argc, char **argv)
{
	// What root writes (the cache, receipts) is readable by everyone and writable by root only.
	(void)umask(022);
	return dxr_main(argc, argv);
}

int
dxr_os_vendor_setup(const struct dxr_vendor_setup *s, bool (*present)(void *user), void *user)
{
	(void)present;
	(void)user;
	dxr_log("%s: a vendor's own installer is run on Windows only\n", s->rule->id);
	return DXR_GET_NOT_FETCHABLE;
}

void
dxr_os_vendor_sweep(void)
{}
