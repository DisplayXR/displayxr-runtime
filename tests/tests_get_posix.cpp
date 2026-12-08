// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get's POSIX receipt store, catalog serials and dpkg read
 *         (src/xrt/targets/get/get_store_posix.c; ADR-064 step 5), against
 *         a temporary directory instead of /var/lib/displayxr/catalog.
 */

#include "catch_amalgamated.hpp"

#include "get_store_posix.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct TempDir
{
	std::string path;
	TempDir()
	{
		char tmpl[] = "/tmp/dxr-get-posix-XXXXXX";
		REQUIRE(mkdtemp(tmpl) != nullptr);
		path = tmpl;
	}
	~TempDir()
	{
		std::string cmd = path; // removed file by file: no shell
		for (const char *f : {"a.json", "b.json", ".a.json.tmp", "CatalogSerialV2.serial", "status",
		                      "link.json", "not-a-receipt.txt", "bad.json"}) {
			(void)unlink((path + "/" + f).c_str());
		}
		(void)rmdir(path.c_str());
	}
	void
	write(const char *name, const std::string &data) const
	{
		FILE *f = fopen((path + "/" + name).c_str(), "wb");
		REQUIRE(f != nullptr);
		fwrite(data.data(), 1, data.size(), f);
		fclose(f);
	}
};

dxr_receipt
receipt(const char *id, const char *version, const char *requires_ids = "")
{
	dxr_receipt r = {};
	snprintf(r.id, sizeof(r.id), "%s", id);
	snprintf(r.name, sizeof(r.name), "Item %s", id);
	snprintf(r.item_class, sizeof(r.item_class), "app");
	snprintf(r.publisher, sizeof(r.publisher), "displayxr");
	snprintf(r.version, sizeof(r.version), "%s", version);
	snprintf(r.sha256, sizeof(r.sha256), "%s", std::string(64, 'a').c_str());
	snprintf(r.uninstall, sizeof(r.uninstall), "apt-get remove -y pkg-%s", id);
	snprintf(r.version_path, sizeof(r.version_path), "dpkg:pkg-%s", id);
	snprintf(r.requires_ids, sizeof(r.requires_ids), "%s", requires_ids);
	return r;
}

} // namespace

TEST_CASE("posix receipts: write, read back, list, delete", "[get][posix]")
{
	TempDir d;
	dxr_receipt a = receipt("a", "1.2.0", "runtime"), b = receipt("b", "0.3.0", "a");
	REQUIRE(dxr_posix_receipt_write(d.path.c_str(), &a));
	REQUIRE(dxr_posix_receipt_write(d.path.c_str(), &b));
	struct stat st;
	REQUIRE(stat((d.path + "/a.json").c_str(), &st) == 0);
	CHECK((st.st_mode & 0777) == 0644);
	CHECK(access((d.path + "/.a.json.tmp").c_str(), F_OK) != 0); // the temporary is gone

	dxr_receipt r;
	REQUIRE(dxr_posix_receipt_read(d.path.c_str(), "a", &r));
	CHECK(std::string(r.id) == "a");
	CHECK(std::string(r.version) == "1.2.0");
	CHECK(std::string(r.uninstall) == "apt-get remove -y pkg-a");
	CHECK(std::string(r.version_path) == "dpkg:pkg-a");
	CHECK(std::string(r.requires_ids) == "runtime");

	// Overwritten in place by a newer install.
	a = receipt("a", "1.3.0", "runtime");
	REQUIRE(dxr_posix_receipt_write(d.path.c_str(), &a));
	REQUIRE(dxr_posix_receipt_read(d.path.c_str(), "a", &r));
	CHECK(std::string(r.version) == "1.3.0");

	// Only *.json that parse as receipts are listed.
	d.write("not-a-receipt.txt", "{}");
	d.write("bad.json", "{ not json");
	dxr_receipt all[8];
	CHECK(dxr_posix_receipts_all(d.path.c_str(), all, 8) == 2);
	char deps[128];
	CHECK(dxr_receipt_dependents(all, 2, "a", deps, sizeof(deps)) == 1);
	CHECK(std::string(deps) == "b");

	REQUIRE(dxr_posix_receipt_delete(d.path.c_str(), "a"));
	CHECK_FALSE(dxr_posix_receipt_read(d.path.c_str(), "a", &r));
	CHECK(dxr_posix_receipts_all(d.path.c_str(), all, 8) == 1);
	CHECK(dxr_posix_receipts_all("/nonexistent/dxr-get", all, 8) == 0);
}

TEST_CASE("posix receipts: ids that are not file names, and symbolic links, are refused", "[get][posix]")
{
	TempDir d;
	for (const char *id : {"", "../etc/passwd", "a/b", ".hidden", "x\ny"}) {
		dxr_receipt r = receipt("ok", "1.0.0");
		snprintf(r.id, sizeof(r.id), "%s", id);
		CHECK_FALSE(dxr_posix_receipt_write(d.path.c_str(), &r));
		CHECK_FALSE(dxr_posix_receipt_read(d.path.c_str(), id, &r));
	}
	// A receipt that is a symbolic link is not read (O_NOFOLLOW).
	dxr_receipt b = receipt("b", "1.0.0");
	REQUIRE(dxr_posix_receipt_write(d.path.c_str(), &b));
	REQUIRE(symlink((d.path + "/b.json").c_str(), (d.path + "/link.json").c_str()) == 0);
	dxr_receipt r;
	CHECK_FALSE(dxr_posix_receipt_read(d.path.c_str(), "link", &r));
	CHECK(dxr_posix_receipt_read(d.path.c_str(), "b", &r));
}

TEST_CASE("posix: catalog serial and the dpkg status file", "[get][posix]")
{
	TempDir d;
	long long v = 0;
	CHECK_FALSE(dxr_posix_serial_read(d.path.c_str(), "CatalogSerialV2", &v));
	REQUIRE(dxr_posix_serial_write(d.path.c_str(), "CatalogSerialV2", 1796460553LL));
	REQUIRE(dxr_posix_serial_read(d.path.c_str(), "CatalogSerialV2", &v));
	CHECK(v == 1796460553LL);

	d.write("status", "Package: displayxr-model-builder\nStatus: install ok installed\nVersion: 1.2.0\n\n");
	char ver[64];
	REQUIRE(dxr_posix_pkg_version((d.path + "/status").c_str(), "displayxr-model-builder", ver, sizeof(ver)));
	CHECK(std::string(ver) == "1.2.0");
	CHECK_FALSE(dxr_posix_pkg_version((d.path + "/status").c_str(), "displayxr-runtime", ver, sizeof(ver)));
	CHECK_FALSE(dxr_posix_pkg_version("/nonexistent/status", "x1", ver, sizeof(ver)));
}

TEST_CASE("posix: files are written without following links, into directories root owns", "[get][posix]")
{
	TempDir d;
	const std::string target = d.path + "/b.json"; // a file the link points at
	d.write("b.json", "precious");
	const std::string link = d.path + "/link.json";
	REQUIRE(symlink(target.c_str(), link.c_str()) == 0);

	// Appending through a link: refused, the target untouched.
	CHECK(dxr_posix_open_write(link.c_str(), true) == nullptr);
	// A new file: the link itself is replaced, never written through.
	FILE *f = dxr_posix_open_write(link.c_str(), false);
	REQUIRE(f != nullptr);
	fputs("new", f);
	fclose(f);
	struct stat st;
	REQUIRE(lstat(link.c_str(), &st) == 0);
	CHECK(S_ISREG(st.st_mode));
	FILE *t = fopen(target.c_str(), "rb");
	REQUIRE(t != nullptr);
	char buf[16] = {0};
	CHECK(fread(buf, 1, sizeof(buf) - 1, t) == 8);
	fclose(t);
	CHECK(std::string(buf) == "precious");
	// Appending to a regular file works (a resumed download).
	f = dxr_posix_open_write(link.c_str(), true);
	REQUIRE(f != nullptr);
	fclose(f);

	// Only a root-owned directory nobody else can write is trusted.
	CHECK(dxr_posix_dir_root_only("/usr/bin"));
	CHECK_FALSE(dxr_posix_dir_root_only("/tmp")); // writable by everyone
	if (geteuid() != 0) {
		CHECK_FALSE(dxr_posix_dir_root_only(d.path.c_str())); // owned by this user
	}
	CHECK_FALSE(dxr_posix_dir_root_only("/nonexistent/dxr-get"));
}

TEST_CASE("posix: the Package field of a downloaded .deb", "[get][posix]")
{
	if (access("/usr/bin/dpkg-deb", X_OK) != 0) {
		SKIP("no dpkg-deb on this machine");
	}
	TempDir d;
	const std::string root = d.path + "/pkgroot";
	REQUIRE(mkdir(root.c_str(), 0755) == 0);
	REQUIRE(mkdir((root + "/DEBIAN").c_str(), 0755) == 0);
	{
		FILE *c = fopen((root + "/DEBIAN/control").c_str(), "wb");
		REQUIRE(c != nullptr);
		fputs(
		    "Package: displayxr-fixture\nVersion: 1.0.0\nArchitecture: all\nMaintainer: test <t@invalid>\n"
		    "Description: test package\n",
		    c);
		fclose(c);
	}
	const std::string deb = d.path + "/fixture.deb";
	pid_t pid = fork();
	REQUIRE(pid >= 0);
	if (pid == 0) {
		int null_fd = open("/dev/null", O_WRONLY);
		dup2(null_fd, 1);
		dup2(null_fd, 2);
		execl("/usr/bin/dpkg-deb", "dpkg-deb", "--root-owner-group", "--build", root.c_str(), deb.c_str(),
		      (char *)nullptr);
		_exit(127);
	}
	int status = 0;
	REQUIRE(waitpid(pid, &status, 0) == pid);
	REQUIRE((WIFEXITED(status) && WEXITSTATUS(status) == 0));

	char pkg[128];
	REQUIRE(dxr_posix_deb_package("/usr/bin/dpkg-deb", deb.c_str(), pkg, sizeof(pkg)));
	CHECK(std::string(pkg) == "displayxr-fixture");
	d.write("b.json", "not a deb");
	CHECK_FALSE(dxr_posix_deb_package("/usr/bin/dpkg-deb", (d.path + "/b.json").c_str(), pkg, sizeof(pkg)));
	CHECK_FALSE(dxr_posix_deb_package("/nonexistent/dpkg-deb", deb.c_str(), pkg, sizeof(pkg)));

	(void)unlink(deb.c_str());
	(void)unlink((root + "/DEBIAN/control").c_str());
	(void)rmdir((root + "/DEBIAN").c_str());
	(void)rmdir(root.c_str());
}
