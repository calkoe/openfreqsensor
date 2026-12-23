"""Builds data/x509_crt_bundle.bin (root certificates for MQTT over verified TLS).

Format of the ESP-IDF certificate bundle: u16 count, then per certificate
u16 subject length, u16 public key length, subject DER, public key DER;
big endian, sorted by subject. Refresh it now and then:

    uv run --with certifi --with cryptography tools/gen_ca_bundle.py
"""
import os
import struct

import certifi
from cryptography import x509
from cryptography.hazmat.primitives import serialization

OUT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "data", "x509_crt_bundle.bin")

with open(certifi.where(), "rb") as f:
    certs = x509.load_pem_x509_certificates(f.read())
items = {}
for c in certs:
    subject = c.subject.public_bytes(serialization.Encoding.DER)
    key = c.public_key().public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    items.setdefault(subject, key)
blob = struct.pack(">H", len(items))
for subject in sorted(items):
    blob += struct.pack(">HH", len(subject), len(items[subject])) + subject + items[subject]
with open(OUT, "wb") as f:
    f.write(blob)
print(f"{len(items)} certificates, {len(blob)} bytes")
