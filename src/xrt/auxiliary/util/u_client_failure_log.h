// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The clients' pre-connect failure log (`client_failures.jsonl`).
 *
 * A client that never reaches the service (the client/service version gate,
 * an IPC connect failure, an `xrCreateInstance` failure in the runtime) leaves
 * nothing in the service's failure ring, and a process with no UI (a browser's
 * GPU process) leaves nothing a user sees either. The runtime therefore
 * appends ONE JSON line per such failure to a per-user file:
 *
 *  - Windows: `%LOCALAPPDATA%\DisplayXR\client_failures.jsonl` (a sandboxed
 *    process that cannot write there falls back to its own `%TEMP%`, which
 *    another process cannot read; the service grants AppContainer write
 *    access to the DisplayXR folder, so this is the exception)
 *  - macOS: `~/Library/Logs/DisplayXR/client_failures.jsonl`
 *  - Linux: `$XDG_STATE_HOME/displayxr/client_failures.jsonl`
 *    (`~/.local/state/displayxr/...`)
 *  - Android: none (the functions are no-ops)
 *
 * Bounded by rotation: past @ref U_CLIENT_FAILURE_LOG_MAX_BYTES the file is
 * renamed to `client_failures.jsonl.1` (replacing the previous one). One line
 * is one `struct xrt_status_failure` as JSON (`u_status_failure_to_cjson`).
 *
 * Cheap and never on a hot path: written only when instance creation fails.
 * `displayxr-cli status` reads the tail into the snapshot's `client_failures`.
 *
 * @ingroup aux_util
 */

#pragma once

#include "xrt/xrt_display_status.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Rotate the log past this size (bytes).
#define U_CLIENT_FAILURE_LOG_MAX_BYTES (256u * 1024u)

/*!
 * Remember WHY the connection this thread is making failed (a token such as
 * `tag_mismatch` and one human line), for the next
 * @ref u_client_failure_record on the same thread. Set by the IPC client
 * library at the point it knows the cause. Thread-local; NULL clears.
 */
void
u_client_failure_set_cause(const char *code, const char *text);

//! Forget this thread's cause (call before an attempt, so a stale one never attaches).
void
u_client_failure_clear_cause(void);

/*!
 * Append one line for a failed @p stage (e.g. "xrCreateInstance") with
 * @p result: code = this thread's cause if set, else @p fallback_code; text =
 * the cause's text if set, else @p text. Consumes the cause. Fills time, pid,
 * exe. Best effort: a log that cannot be written is skipped silently.
 */
void
u_client_failure_record(const char *stage, const char *fallback_code, int32_t result, const char *text);

/*!
 * The default log path for this user (see the file comment). False (and "")
 * where there is none (Android) or the location cannot be resolved.
 */
bool
u_client_failure_log_path(char *out, size_t cap);

/*!
 * Append @p f to @p path as one JSON line, rotating to `<path>.1` first when
 * the file would grow past @p max_bytes. Testable form of the writer.
 */
bool
u_client_failure_append_to(const char *path, const struct xrt_status_failure *f, size_t max_bytes);

/*!
 * Read the newest @p max lines of @p path (and of `<path>.1` when the current
 * file holds fewer) into @p out, newest first. Lines that do not parse are
 * skipped. Returns the count.
 */
uint32_t
u_client_failure_read_tail(const char *path, struct xrt_status_failure *out, uint32_t max);

#ifdef __cplusplus
}
#endif
