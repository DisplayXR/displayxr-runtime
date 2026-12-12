#!/usr/bin/env python3
# Copyright 2026, The DisplayXR Project
# SPDX-License-Identifier: BSL-1.0
"""Reference signer and verifier for the detached Ed25519 signature of a catalog asset
(ADR-064 step 5; docs/specs/runtime/component-catalog.md, signer `kind: ed25519`).

A Linux asset (a .deb) is listed in the DisplayXR Catalog only with `<asset>.sig` next to
it on the same release: ONE line, standard padded base64 of the 64-byte Ed25519 signature
over the asset's exact bytes, then "\\n" (the encoding of stable.json.sig). dxr-get and
gen_catalog.py check it against the key the publisher's `signers.linux-x86_64` entry
names, recomputing the key id from the public key.

The production key lives with the signing provider (release-signing.md, "Linux: detached
signatures"); this script is what such a step can call, and what a test uses with a
throwaway key. It never generates, prints or stores a private key.

    sign_asset.py sign FILE [--key-file SEED_FILE] [--out FILE.sig]
        The key: --key-file (a file holding base64 of the 32-byte seed), else the
        environment variable DXR_ASSET_ED25519_KEY (the same encoding).
    sign_asset.py verify FILE [--sig FILE.sig] --public-key BASE64 [--key-id HEX8]
        Exit 0 when the signature verifies (and the key id, if given, is the key's).
    sign_asset.py signer-entry [--key-file SEED_FILE]
        The public half as the catalog's publisher signer entry (JSON), from the key.

Needs `cryptography` (the generator's own dependency). The whole file is read into
memory to sign or verify it: pure Ed25519 cannot be computed incrementally.
"""

import argparse
import base64
import hashlib
import json
import os
import sys

ENV_KEY = "DXR_ASSET_ED25519_KEY"


def key_id(raw_pub):
    return hashlib.sha256(raw_pub).hexdigest()[:8]


def load_private(key_file):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    if key_file:
        with open(key_file, "rb") as f:
            b64 = f.read().strip()
    else:
        b64 = os.environ.get(ENV_KEY, "").strip().encode()
        if not b64:
            sys.exit(f"error: no key: pass --key-file or set {ENV_KEY}")
    try:
        seed = base64.b64decode(b64, validate=True)
    except ValueError:
        seed = b""
    if len(seed) != 32:
        sys.exit("error: the key must be base64 of a 32-byte Ed25519 seed")
    return Ed25519PrivateKey.from_private_bytes(seed)


def public_raw(priv):
    from cryptography.hazmat.primitives import serialization

    return priv.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def signer_entry(raw_pub):
    return {"kind": "ed25519", "key_id": key_id(raw_pub), "public_key": base64.b64encode(raw_pub).decode()}


def sig_line(sig):
    """The one-line `.sig` body."""
    return base64.b64encode(sig) + b"\n"


def sign_file(path, priv):
    with open(path, "rb") as f:
        return sig_line(priv.sign(f.read()))


def verify_file(path, sig_text, raw_pub):
    """True when `sig_text` (a .sig body) is a valid signature of the file under `raw_pub`."""
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey

    try:
        sig = base64.b64decode(sig_text.strip(), validate=True)
    except ValueError:
        return False
    if len(sig) != 64:
        return False
    with open(path, "rb") as f:
        data = f.read()
    try:
        Ed25519PublicKey.from_public_bytes(raw_pub).verify(sig, data)
        return True
    except InvalidSignature:
        return False


def cmd_sign(args):
    priv = load_private(args.key_file)
    out = args.out or args.file + ".sig"
    line = sign_file(args.file, priv)
    with open(out, "wb") as f:
        f.write(line)
    print(f"wrote {out} (ed25519 key {key_id(public_raw(priv))})")
    return 0


def cmd_verify(args):
    try:
        raw = base64.b64decode(args.public_key, validate=True)
    except ValueError:
        raw = b""
    if len(raw) != 32:
        print("FAIL: --public-key must be base64 of a 32-byte Ed25519 key", file=sys.stderr)
        return 1
    if args.key_id and args.key_id != key_id(raw):
        print(f"FAIL: key id {args.key_id} is not the id of that public key ({key_id(raw)})", file=sys.stderr)
        return 1
    sig_path = args.sig or args.file + ".sig"
    with open(sig_path, "rb") as f:
        text = f.read(4096)
    if verify_file(args.file, text, raw):
        print(f"OK: {os.path.basename(args.file)} is signed by ed25519 key {key_id(raw)}")
        return 0
    print(f"FAIL: {sig_path} is not a valid signature of {args.file} under key {key_id(raw)}", file=sys.stderr)
    return 1


def cmd_signer_entry(args):
    print(json.dumps(signer_entry(public_raw(load_private(args.key_file)))))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("sign", help="write <file>.sig")
    s.add_argument("file")
    s.add_argument("--key-file", metavar="SEED_FILE")
    s.add_argument("--out", metavar="FILE.sig")
    s.set_defaults(func=cmd_sign)
    v = sub.add_parser("verify", help="check <file>.sig under a public key")
    v.add_argument("file")
    v.add_argument("--sig", metavar="FILE.sig")
    v.add_argument("--public-key", required=True, metavar="BASE64")
    v.add_argument("--key-id", metavar="HEX8")
    v.set_defaults(func=cmd_verify)
    e = sub.add_parser("signer-entry", help="print the catalog publisher signer entry of the key")
    e.add_argument("--key-file", metavar="SEED_FILE")
    e.set_defaults(func=cmd_signer_entry)
    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
