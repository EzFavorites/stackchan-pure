#!/usr/bin/env python3
"""Build, sign, and verify SCFW OTA images for stackchan firmware-c.

SCFW layout (big-endian header), matching components/app_ota/app_ota.c:

    magic "SCFW" (4) | version u32 BE (4) | payload_len u32 BE (4)
    payload[payload_len] | Ed25519 signature (64)

The signature covers the payload only. The payload is the application
image (build/stackchan_c.bin) and must be < 4 MiB.

Signing uses the local `openssl` CLI (Ed25519). The C verifier
(sc_ed25519_verify in components/app_ota/ed25519_sign.c) is the same
TweetNaCl algorithm, so a host-signed image verifies on the device.

Usage:
    tools/ota_image.py keygen <key.pem>
    tools/ota_image.py pubkey <key.pem>
    tools/ota_image.py sign <key.pem> <payload.bin> <out.scfw>
    tools/ota_image.py verify <pubkey_hex> <file.scfw>

Only Python 3 stdlib + the openssl CLI are required.
"""

import argparse
import os
import struct
import subprocess
import sys
import tempfile

MAGIC = b"SCFW"
VERSION = 1
MAX_PAYLOAD_BYTES = 4 * 1024 * 1024
HEADER_LEN = 12
SIGNATURE_LEN = 64


def run_openssl(args, key=None, key_opt="-in"):
    cmd = ["openssl"] + args
    if key is not None:
        cmd += [key_opt, key]
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", "replace"))
        raise SystemExit(f"openssl failed: {' '.join(cmd)}")
    return proc.stdout


def cmd_keygen(args):
    if os.path.exists(args.key):
        sys.stderr.write(f"error: {args.key} already exists; refusing to overwrite\n")
        raise SystemExit(1)
    run_openssl(["genpkey", "-algorithm", "ED25519", "-out", args.key])
    os.chmod(args.key, 0o600)
    print(f"wrote {args.key}")


def raw_pubkey(key):
    """Return the 32-byte raw Ed25519 public key from a PEM key file."""
    der = run_openssl(["pkey", "-pubout", "-outform", "DER"], key=key)
    # DER SubjectPublicKeyInfo for Ed25519 (OID 1.3.101.112): 12-byte
    # prefix then the 32-byte raw key.
    if len(der) != 44 or der[:12] != bytes.fromhex("302a300506032b6570032100"):
        sys.stderr.write("error: unexpected DER public key length/prefix\n")
        raise SystemExit(1)
    return der[12:]


def cmd_pubkey(args):
    print(raw_pubkey(args.key).hex())


def cmd_sign(args):
    payload = open(args.payload, "rb").read()
    if len(payload) == 0:
        sys.stderr.write("error: empty payload\n")
        raise SystemExit(1)
    if len(payload) > MAX_PAYLOAD_BYTES:
        sys.stderr.write(
            f"error: payload {len(payload)} bytes > {MAX_PAYLOAD_BYTES} (4 MiB) cap\n"
        )
        raise SystemExit(1)

    # Sign the payload raw (Ed25519 is a raw-signature algorithm; no digest).
    sig = run_openssl(
        ["pkeyutl", "-sign", "-rawin", "-in", args.payload],
        key=args.key, key_opt="-inkey",
    )
    if len(sig) != SIGNATURE_LEN:
        sys.stderr.write(f"error: signature {len(sig)} bytes, expected 64\n")
        raise SystemExit(1)

    scfw = (
        MAGIC
        + struct.pack(">I", VERSION)
        + struct.pack(">I", len(payload))
        + payload
        + sig
    )
    with open(args.out, "wb") as f:
        f.write(scfw)
    # Self-verify the exact bytes we are about to emit.
    verify_bytes(raw_pubkey(args.key).hex(), scfw)
    print(f"wrote {args.out}: {len(scfw)} bytes "
          f"(payload {len(payload)} bytes, sig {len(sig)} bytes)")


def verify_bytes(pubkey_hex, data):
    """Return True iff `data` is a valid SCFW for the 64-hex key.

    Frames are checked first; the signature is verified with openssl raw
    Ed25519 over the exact payload bytes. Raises SystemExit on malformed
    frames (the caller wants a hard error), returns False on signature
    mismatch.
    """
    if len(pubkey_hex) != 64:
        sys.stderr.write("error: pubkey hex must be 64 chars\n")
        raise SystemExit(1)
    try:
        pk = bytes.fromhex(pubkey_hex)
    except ValueError:
        sys.stderr.write("error: pubkey hex is not valid hex\n")
        raise SystemExit(1)
    if len(pk) != 32:
        sys.stderr.write("error: pubkey must be 32 bytes\n")
        raise SystemExit(1)

    if len(data) < HEADER_LEN + SIGNATURE_LEN:
        sys.stderr.write("verify: too short\n")
        raise SystemExit(1)
    if data[:4] != MAGIC:
        sys.stderr.write("verify: bad magic\n")
        raise SystemExit(1)
    version = struct.unpack(">I", data[4:8])[0]
    if version != VERSION:
        sys.stderr.write(f"verify: unsupported version {version}\n")
        raise SystemExit(1)
    declared = struct.unpack(">I", data[8:12])[0]
    available = len(data) - HEADER_LEN - SIGNATURE_LEN
    if declared != available:
        sys.stderr.write(f"verify: declared {declared} != available {available}\n")
        raise SystemExit(1)
    payload = data[HEADER_LEN : HEADER_LEN + declared]
    sig = data[HEADER_LEN + declared :]

    with tempfile.NamedTemporaryFile(delete=False) as f:
        payload_path = f.name
        f.write(payload)
    with tempfile.NamedTemporaryFile(delete=False) as f:
        sig_path = f.name
        f.write(sig)
    with tempfile.NamedTemporaryFile(delete=False) as f:
        pub_path = f.name
        f.write(b"\x30\x2a\x30\x05\x06\x03\x2b\x65\x70\x03\x21\x00" + pk)
    try:
        proc = subprocess.run(
            [
                "openssl", "pkeyutl", "-verify", "-rawin",
                "-pubin", "-keyform", "DER",
                "-inkey", pub_path,
                "-in", payload_path,
                "-sigfile", sig_path,
            ],
            capture_output=True,
        )
    finally:
        for p in (payload_path, sig_path, pub_path):
            try:
                os.unlink(p)
            except FileNotFoundError:
                pass
    if proc.returncode != 0:
        sys.stderr.write("verify: signature mismatch\n")
        return False
    return True


def cmd_verify(args):
    data = open(args.scfw, "rb").read()
    if verify_bytes(args.pubkey, data):
        print("verify: OK")
    else:
        raise SystemExit(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("keygen", help="generate an Ed25519 keypair (0600)")
    p.add_argument("key")
    p.set_defaults(fn=cmd_keygen)

    p = sub.add_parser("pubkey", help="print the 64-hex raw public key")
    p.add_argument("key")
    p.set_defaults(fn=cmd_pubkey)

    p = sub.add_parser("sign", help="build a signed SCFW image")
    p.add_argument("key")
    p.add_argument("payload")
    p.add_argument("out")
    p.set_defaults(fn=cmd_sign)

    p = sub.add_parser("verify", help="verify an SCFW image against a 64-hex key")
    p.add_argument("pubkey", help="64-hex Ed25519 public key")
    p.add_argument("scfw")
    p.set_defaults(fn=cmd_verify)

    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
