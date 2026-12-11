// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Stereo camera consent on Android (ADR-043 R3 / spec §7, Android rows):
 *         the consent SUBJECT, the built-in trusted list, and the store view
 *         the policy runs over there.
 *
 * Android has no per-app executable: every app is the zygote's app_process,
 * and another uid's /proc entry is hidden. So the u_camera_consent policy is
 * given, in place of an executable path, a SUBJECT that names the peer's
 * package and the SHA-256 of its APK signing certificate:
 *
 *     android:<package>@<64 lowercase hex>
 *
 * The platform (the runtime service's Java side, from the SO_PEERCRED uid of
 * the connection) supplies the package and digest; @ref
 * u_camera_consent_android_identity turns them into a subject or refuses.
 * Everything else — stored Allow / Deny, Allow once, the prompt, the keyed
 * persistentId — is the platform-neutral policy, unchanged, keyed on the
 * subject. A reinstall signed by someone else is therefore a different
 * subject: it inherits no stored decision.
 *
 * The delegating list on Android is BUILT INTO THE RUNTIME (an APK cannot be
 * edited by another installer, and there is no `camera trust`): an entry is a
 * package AND a certificate digest. A package that is on the list but signed
 * by anyone else is not "another app" — it is refused outright (no prompt), so
 * a rebuild under the same package name can never pass for the listed client.
 * Matching entries delegate at SYSTEM scope (no first-use notice). Nothing
 * here names a display vendor: the list names consumer applications.
 *
 * Pure (no OS calls): unit-tested on every OS.
 *
 * @ingroup aux_util
 */

#pragma once

#include "util/u_camera_consent.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define U_CAMERA_CONSENT_ANDROID_PREFIX "android:"
//! Longest package name accepted (Android caps it well below this).
#define U_CAMERA_CONSENT_ANDROID_PACKAGE_MAX 256
//! SHA-256 as lowercase hex, NUL included.
#define U_CAMERA_CONSENT_ANDROID_DIGEST_SIZE 65

//! One built-in trusted (consent-delegating) client.
struct u_camera_consent_android_trusted
{
	const char *package;     //!< e.g. "org.chromium.chrome"
	const char *cert_sha256; //!< 64 hex chars (either case)
	const char *what;        //!< for the log line, e.g. "DisplayXR Browser (release)"
};

//! What @ref u_camera_consent_android_identity decided.
enum u_camera_consent_android_identity_result
{
	U_CAMERA_CONSENT_ANDROID_ID_OK = 0,        //!< a subject was written
	U_CAMERA_CONSENT_ANDROID_ID_NO_PACKAGE,    //!< no (single, valid) package for the uid
	U_CAMERA_CONSENT_ANDROID_ID_NO_CERT,       //!< no usable signing-certificate digest
	U_CAMERA_CONSENT_ANDROID_ID_CERT_MISMATCH, //!< a trusted package name, signed by someone else
};

/*!
 * Is @p pkg a syntactically valid Android package name for a subject
 * ([A-Za-z0-9_.] plus ':' for a shared-uid name, non-empty, bounded)? Rejects
 * '@' and anything a JSON key or a log line could be confused by.
 */
bool
u_camera_consent_android_package_valid(const char *pkg);

/*!
 * Normalise a SHA-256 digest given as 64 hex chars (optionally with ':'
 * separators, as `apksigner` / `keytool` print it) into 64 lowercase hex
 * chars in @p out. false if it is not exactly 32 bytes of hex.
 */
bool
u_camera_consent_android_digest_normalize(const char *in, char out[U_CAMERA_CONSENT_ANDROID_DIGEST_SIZE]);

//! "android:<pkg>@<digest>" into @p out. false on an invalid package / digest or no room.
bool
u_camera_consent_android_subject_format(const char *pkg, const char *digest, char *out, size_t cap);

/*!
 * Split a subject back into package and digest. false if @p subject is not
 * an Android subject. Either output may be NULL.
 */
bool
u_camera_consent_android_subject_parse(const char *subject,
                                       char *pkg,
                                       size_t pkg_cap,
                                       char digest[U_CAMERA_CONSENT_ANDROID_DIGEST_SIZE]);

//! The trusted list built into this runtime (never NULL; @p out_count may be 0).
const struct u_camera_consent_android_trusted *
u_camera_consent_android_builtin_trusted(uint32_t *out_count);

//! Lookup result in a trusted list.
enum u_camera_consent_android_trust
{
	U_CAMERA_CONSENT_ANDROID_NOT_LISTED = 0, //!< package not on the list
	U_CAMERA_CONSENT_ANDROID_TRUSTED,        //!< package AND certificate match an entry
	U_CAMERA_CONSENT_ANDROID_PACKAGE_ONLY,   //!< listed package, other certificate
};

//! Look (@p pkg, @p digest) up in @p list (@p n entries). @p hit (may be NULL) gets the matching entry.
enum u_camera_consent_android_trust
u_camera_consent_android_trust_lookup(const struct u_camera_consent_android_trusted *list,
                                      uint32_t n,
                                      const char *pkg,
                                      const char *digest,
                                      const struct u_camera_consent_android_trusted **hit);

/*!
 * Turn what the platform resolved for the peer uid into the consent subject.
 * @p pkg / @p digest may be NULL or "" (unknown). A listed package with a
 * different certificate is CERT_MISMATCH: the caller refuses it as an
 * unverifiable peer (spec §7.1 step 3), never prompts for it.
 * @p subject is "" unless OK.
 */
enum u_camera_consent_android_identity_result
u_camera_consent_android_identity(const struct u_camera_consent_android_trusted *list,
                                  uint32_t n,
                                  const char *pkg,
                                  const char *digest,
                                  char *subject,
                                  size_t cap);

//! Human-readable @ref u_camera_consent_android_identity_result.
const char *
u_camera_consent_android_identity_str(enum u_camera_consent_android_identity_result r);

/*!
 * The store the policy runs over on Android: decisions, sharing toggle and
 * secret come from @p base (the runtime's private-storage JSON store); the
 * delegating list is @p list ONLY (the built-in one), at SYSTEM scope. A
 * delegating list in @p base is ignored on Android.
 */
struct u_camera_consent_store_android
{
	struct u_camera_consent_store_ops ops; //!< pass &this->ops with ctx = this
	const struct u_camera_consent_store_ops *base;
	void *base_ctx;
	const struct u_camera_consent_android_trusted *list;
	uint32_t list_count;
};

void
u_camera_consent_store_android_init(struct u_camera_consent_store_android *s,
                                    const struct u_camera_consent_store_ops *base,
                                    void *base_ctx,
                                    const struct u_camera_consent_android_trusted *list,
                                    uint32_t list_count);

/*!
 * Spec §7.2a (Android, option R): may a USER_FACING camera start for a peer?
 * Only while that peer's package presents woven 3D in this service process
 * (a live weave, a visible session, or a weave present-owner while its app
 * is on top), so an app in the background can never
 * take the camera the display's head tracking depends on. Any other camera:
 * always. Pure — the caller supplies @p presenting.
 */
static inline bool
u_camera_consent_user_facing_gate(bool gate_enabled, bool camera_user_facing, bool presenting)
{
	return !gate_enabled || !camera_user_facing || presenting;
}

/*
 *
 * "May this process open a camera now?" (the plug-in host slot
 * xrt_plugin_host_iface::android_camera_access).
 *
 */

/*!
 * Answers. The values are those of `XRT_PLUGIN_ANDROID_CAMERA_ACCESS_*`
 * (xrt/xrt_plugin.h): one number on both sides.
 */
enum u_camera_access_android
{
	U_CAMERA_ACCESS_ANDROID_UNKNOWN = 0, //!< nobody can answer here
	U_CAMERA_ACCESS_ANDROID_ALLOWED = 1, //!< the camera app-op is allowed now
	U_CAMERA_ACCESS_ANDROID_WAITING = 2, //!< "only while in use", and the uid's state does not allow it now
	U_CAMERA_ACCESS_ANDROID_DENIED = 3,  //!< the permission or the app-op itself says no
};

//! AppOpsManager.MODE_ALLOWED (public API constant).
#define U_CAMERA_ACCESS_ANDROID_MODE_ALLOWED 0
//! AppOpsManager.MODE_FOREGROUND, "only while in use" (public API constant, API 29).
#define U_CAMERA_ACCESS_ANDROID_MODE_FOREGROUND 4

/*!
 * The answer for the camera app-op of the runtime's own uid. Pure.
 *
 * The camera service opens a camera only if the app-op, evaluated for the
 * uid's state as the app-op service has COMMITTED it, is allowed. A runtime
 * that holds the camera "only while in use" has raw mode FOREGROUND, and the
 * evaluated mode follows the uid state: allowed in a foreground state that
 * carries the camera capability, ignored otherwise. Up to Android 13 the
 * app-op service holds a change from "foreground service" to "bound to the top
 * app" back for its settle time (5 s by default), so the evaluated mode can
 * stay "ignored" for seconds after the consumer's app came forward: WAITING.
 *
 * @param permission_granted the process holds android.permission.CAMERA
 * @param evaluated_mode     AppOpsManager.unsafeCheckOpNoThrow for the uid
 * @param raw_mode           AppOpsManager.unsafeCheckOpRawNoThrow for the uid
 */
enum u_camera_access_android
u_camera_access_android_classify(bool permission_granted, int evaluated_mode, int raw_mode);

/*!
 * One wait step of the host slot, as a pure decision: given the answer just
 * read and the time spent, is the call over? Over when the answer is anything
 * but WAITING, or when @p waited_ms reached @p wait_ms.
 */
static inline bool
u_camera_access_android_wait_done(enum u_camera_access_android now, uint32_t waited_ms, uint32_t wait_ms)
{
	return now != U_CAMERA_ACCESS_ANDROID_WAITING || waited_ms >= wait_ms;
}

//! Blocks for up to @p wait_ms while the answer is WAITING; see the host slot.
typedef int32_t (*u_camera_access_android_fn)(uint32_t wait_ms);

/*!
 * Register who answers (the service target, once its Java half is resolved);
 * NULL unregisters. Set once at start-up, before a plug-in opens a camera.
 */
void
u_camera_access_android_set_provider(u_camera_access_android_fn fn);

//! Ask the registered provider; U_CAMERA_ACCESS_ANDROID_UNKNOWN without one.
int32_t
u_camera_access_android_query(uint32_t wait_ms);

/*!
 * A short display label for a consent subject or executable path: the
 * package for an Android subject, the base name for a path ("" -> "").
 */
void
u_camera_consent_subject_label(const char *subject, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
