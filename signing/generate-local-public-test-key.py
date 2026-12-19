#!/usr/bin/env python3
"""Reproducible, intentionally public, test-only APK signing identity.
No secret inputs or external dependencies. Never use for production apps.
"""
import base64
import hashlib
import math
import pathlib
import sys

SEED = b"Sheidy007/SculptForge/public-development-signing/v1"
E = 65537

def prime(label):
    trial = (3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53,
             59, 61, 67, 71, 73, 79, 83, 89, 97, 101, 103, 107, 109, 113)
    for counter in range(1000000):
        n = int.from_bytes(hashlib.shake_256(SEED + label + counter.to_bytes(8, "big")).digest(128), "big")
        n |= (3 << 1022) | 1
        if math.gcd(n - 1, E) != 1 or any(n % p == 0 for p in trial):
            continue
        d, s = n - 1, 0
        while d % 2 == 0:
            d //= 2
            s += 1
        for i in range(40):
            a = 2 + int.from_bytes(hashlib.sha256(n.to_bytes(128, "big") + bytes([i])).digest(), "big") % (n - 3)
            x = pow(a, d, n)
            if x == 1 or x == n - 1:
                continue
            for _ in range(s - 1):
                x = pow(x, 2, n)
                if x == n - 1:
                    break
            else:
                break
        else:
            return n
    raise RuntimeError("Prime search exhausted")

def der(tag, value):
    n = len(value)
    if n < 128:
        length = bytes([n])
    else:
        b = n.to_bytes((n.bit_length() + 7) // 8, "big")
        length = bytes([128 | len(b)]) + b
    return bytes([tag]) + length + value

def integer(n):
    b = n.to_bytes(max(1, (n.bit_length() + 7) // 8), "big")
    return der(2, (b"\x00" if b[0] & 128 else b"") + b)

def sequence(*parts):
    return der(0x30, b"".join(parts))

def pem(label, blob):
    encoded = base64.b64encode(blob).decode("ascii")
    return "-----BEGIN " + label + "-----\n" + "\n".join(encoded[i:i+64] for i in range(0, len(encoded), 64)) + "\n-----END " + label + "-----\n"

def main():
    out = pathlib.Path(sys.argv[1]); out.mkdir(parents=True, exist_ok=True)
    p, q = prime(b"p"), prime(b"q")
    if p == q:
        raise RuntimeError("Identical primes")
    n = p * q
    d = pow(E, -1, math.lcm(p - 1, q - 1))
    rsa_alg = bytes.fromhex("300d06092a864886f70d0101010500")
    sig_alg = bytes.fromhex("300d06092a864886f70d01010b0500")
    rsa_private = sequence(*(integer(x) for x in (0, n, E, d, p, q, d % (p - 1), d % (q - 1), pow(q, -1, p))))
    pkcs8 = sequence(integer(0), rsa_alg, der(4, rsa_private))
    pub = sequence(rsa_alg, der(3, b"\x00" + sequence(integer(n), integer(E))))
    name = sequence(der(0x31, sequence(bytes.fromhex("0603550403"), der(0x0c, b"SculptForge Local Public Test v1"))))
    validity = sequence(der(0x18, b"20260101000000Z"), der(0x18, b"20560101000000Z"))
    serial = int.from_bytes(hashlib.sha256(SEED + b"certificate").digest()[:16], "big")
    tbs = sequence(der(0xa0, integer(2)), integer(serial), sig_alg, name, validity, name, pub)
    digest_info = bytes.fromhex("3031300d060960864801650304020105000420") + hashlib.sha256(tbs).digest()
    size = (n.bit_length() + 7) // 8
    em = b"\x00\x01" + b"\xff" * (size - len(digest_info) - 3) + b"\x00" + digest_info
    sig = pow(int.from_bytes(em, "big"), d, n).to_bytes(size, "big")
    cert = sequence(tbs, sig_alg, der(3, b"\x00" + sig))
    (out / "public-test.pk8").write_bytes(pkcs8)
    (out / "public-test.x509.pem").write_text(pem("CERTIFICATE", cert), encoding="ascii")
    print("Certificate SHA-256:", hashlib.sha256(cert).hexdigest())

if __name__ == "__main__":
    main()
