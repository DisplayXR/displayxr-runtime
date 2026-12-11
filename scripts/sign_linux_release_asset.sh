#!/usr/bin/env bash
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
#
# Attach a detached Ed25519 signature (<asset>.sig) to a Linux release asset.
#
# Linux packages carry no embedded signature, so the Linux catalog install engine accepts
# an asset only when <asset>.sig verifies against a key listed for the asset's publisher
# in the signed catalog. The signing provider ($DXR_SIGN_REPO) holds that key and signs
# through its `sign-detached` workflow; this script dispatches it, checks what comes back
# and uploads the .sig next to the asset. Contract: docs/specs/runtime/release-signing.md
# § "Linux: detached signatures".
#
#   scripts/sign_linux_release_asset.sh <owner/repo> <tag> <asset> [--key-id <8 hex>]
#
# Exit codes: 0 = <asset>.sig attached; 3 = no signing provider reachable (nothing done,
# the asset simply stays out of the catalog); 1 = anything else (nothing uploaded).
set -euo pipefail

usage() { sed -n '5,17p' "$0" | sed 's/^# \{0,1\}//'; exit 2; }
[ $# -ge 3 ] || usage
REPO=$1; TAG=$2; ASSET=$3; shift 3
WANT_KEY_ID=""
while [ $# -gt 0 ]; do
	case "$1" in
	--key-id) WANT_KEY_ID=${2:?}; shift 2 ;;
	*) usage ;;
	esac
done

SIGN_REPO="${DXR_SIGN_REPO:-}" # local env only; this repo names no provider
if [ -z "$SIGN_REPO" ] || ! gh workflow view sign-detached.yml -R "$SIGN_REPO" >/dev/null 2>&1; then
	echo "No signing provider with a sign-detached workflow is reachable (DXR_SIGN_REPO)."
	echo "$ASSET stays unsigned, so the catalog does not list it."
	exit 3
fi

# The asset as the release holds it: name, size and GitHub's own digest.
META=$(gh api "repos/$REPO/releases/tags/$TAG" --jq \
	".assets[] | select(.name==\"$ASSET\") | \"\(.size) \(.digest // \"\")\"")
[ -n "$META" ] || { echo "error: $ASSET is not on $REPO@$TAG"; exit 1; }
REL_SIZE=${META%% *}
REL_SHA=${META#* }; REL_SHA=${REL_SHA#sha256:}

WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT

# Track the run this dispatch created, never "the newest run" (release-signing.md,
# "Concurrency"). Recent gh prints the run URL; otherwise match the run-name, which
# carries repo, tag and asset.
MARK="sign-detached $REPO @ $TAG : $ASSET"
SINCE=$(date -u +%Y-%m-%dT%H:%M:%SZ)
OUT=$(gh workflow run sign-detached.yml -R "$SIGN_REPO" -f repo="$REPO" -f tag="$TAG" -f asset="$ASSET" 2>&1) ||
	{ echo "error: dispatch failed: $OUT"; exit 1; }
RUN=$(printf '%s\n' "$OUT" | grep -Eo 'actions/runs/[0-9]+' | head -1 | grep -Eo '[0-9]+' || true)
for _ in 1 2 3 4 5 6 7 8 9 10; do
	[ -n "$RUN" ] && break
	sleep 3
	RUN=$(gh run list -R "$SIGN_REPO" -w sign-detached.yml -e workflow_dispatch --created ">=$SINCE" \
		--json databaseId,displayTitle --jq "[.[] | select(.displayTitle==\"$MARK\")][0].databaseId // empty")
done
[ -n "$RUN" ] || { echo "error: could not identify the signing run"; exit 1; }
echo "Signing run: $RUN"
gh run watch "$RUN" -R "$SIGN_REPO" --exit-status >/dev/null ||
	{ echo "error: signing run $RUN did not succeed (is the production key set on the provider?)"; exit 1; }

gh run download "$RUN" -R "$SIGN_REPO" -n signature -D "$WORK"
SIG="$WORK/$ASSET.sig"; INFO="$WORK/$ASSET.sig.json"
[ -f "$SIG" ] && [ -f "$INFO" ] || { echo "error: the run returned no $ASSET.sig"; exit 1; }

# The signature must be for the bytes on the release, not for some other file.
read -r GOT_SIZE GOT_SHA GOT_KEY <<EOF2
$(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["size"], d["sha256"], d["key_id"])' "$INFO")
EOF2
[ "$GOT_SIZE" = "$REL_SIZE" ] || { echo "error: signed $GOT_SIZE bytes, the release asset is $REL_SIZE"; exit 1; }
if [ -n "$REL_SHA" ]; then
	[ "$GOT_SHA" = "$REL_SHA" ] || { echo "error: signed sha256 $GOT_SHA, the release asset is $REL_SHA"; exit 1; }
else
	echo "note: GitHub reports no digest for this asset; size checked only"
fi
if [ -n "$WANT_KEY_ID" ] && [ "$GOT_KEY" != "$WANT_KEY_ID" ]; then
	echo "error: signed with key $GOT_KEY, expected $WANT_KEY_ID"; exit 1
fi
[ "$(tr -d '\n' <"$SIG" | wc -c | tr -d ' ')" = 88 ] || { echo "error: $ASSET.sig is not a 64-byte signature in base64"; exit 1; }

gh release upload "$TAG" "$SIG" -R "$REPO" --clobber
echo "Attached $ASSET.sig to $REPO@$TAG (key_id $GOT_KEY, sha256 $GOT_SHA)"
