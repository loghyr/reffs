#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Independent, deterministic FFv2 CHUNK canonical checksum vectors.

Reference data for draft-haynes-nfsv4-flexfiles-v2-chunks.md at e597788.
This script deliberately does not import Reffs encoders or digest helpers.
"""

import hashlib
import json
import struct
import sys
import zlib


VALUE_LENGTH = {
    "NONE": 0,
    "CRC32": 4,
    "CRC32C": 4,
    "FLETCHER4": 32,
    "SHA256": 32,
    "SHA512": 64,
}
ALGORITHM_ID = {name: number for number, name in enumerate(VALUE_LENGTH)}
OWNER = (0x0102030405060708, 9, 10)
PAYLOAD = bytes.fromhex("aabbcc")
PRIOR_GUARD = (0x11223344, 0x55667788)
STORED_GUARD = (0x99AABBCC, 0xDDEEFF00)
RESPONSE_GUARD = (0x99AABBCD, 0xDDEEFF00)


def word(value):
    return struct.pack(">I", value)


def guard(pair):
    return word(pair[0]) + word(pair[1])


def canonical_input(context, algorithm, owner, payload_id, payload,
                    prior_guard=None, current_guard=None):
    if context in ("WRITE", "REPAIR"):
        prefix = word(1) + guard(prior_guard) if prior_guard else word(0)
    elif context in ("STORED", "RESPONSE", "NOENT"):
        prefix = guard(current_guard)
    else:
        raise ValueError(context)
    # The owner triple and checksum are XDR words. Payload is raw and
    # intentionally has neither an opaque length word nor trailing pad.
    header = (prefix + struct.pack(">QII", *owner) + word(payload_id) +
              word(len(payload)) + word(ALGORITHM_ID[algorithm]) +
              word(VALUE_LENGTH[algorithm]) + bytes(VALUE_LENGTH[algorithm]))
    return header + payload, len(header)


def crc32c(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


def fletcher4(data):
    if len(data) % 4:
        raise ValueError("FLETCHER4 canonical input must have whole words")
    a = b = c = d = 0
    for (value,) in struct.iter_unpack("<I", data):
        a = (a + value) & 0xFFFFFFFFFFFFFFFF
        b = (b + a) & 0xFFFFFFFFFFFFFFFF
        c = (c + b) & 0xFFFFFFFFFFFFFFFF
        d = (d + c) & 0xFFFFFFFFFFFFFFFF
    return struct.pack(">QQQQ", a, b, c, d)


def digest(algorithm, data):
    if algorithm == "NONE":
        return b""
    if algorithm == "CRC32":
        return word(zlib.crc32(data))
    if algorithm == "CRC32C":
        return word(crc32c(data))
    if algorithm == "FLETCHER4":
        return fletcher4(data)
    if algorithm == "SHA256":
        return hashlib.sha256(data).digest()
    if algorithm == "SHA512":
        return hashlib.sha512(data).digest()
    raise ValueError(algorithm)


def case(name, context, algorithm, owner=OWNER, payload_id=11,
         payload=PAYLOAD, prior_guard=None, current_guard=None):
    data, header_len = canonical_input(context, algorithm, owner, payload_id,
                                       payload, prior_guard, current_guard)
    return {
        "name": name,
        "context": context,
        "algorithm": algorithm,
        "owner": list(owner),
        "payload_id": payload_id,
        "prior_guard": list(prior_guard) if prior_guard else None,
        "current_guard": list(current_guard) if current_guard else None,
        "payload_hex": payload.hex(),
        "effective_len": len(payload),
        "header_len": header_len,
        "canonical_input_hex": data.hex(),
        "digest_hex": digest(algorithm, data).hex(),
    }


def main():
    vectors = [
        case("write-unchecked-crc32", "WRITE", "CRC32"),
        case("write-checked-sha512", "WRITE", "SHA512",
             prior_guard=PRIOR_GUARD),
        case("repair-unchecked-crc32c", "REPAIR", "CRC32C"),
        case("write-unchecked-fletcher4", "WRITE", "FLETCHER4",
             payload=bytes.fromhex("aabbcc00")),
        case("stored-generation-sha256", "STORED", "SHA256",
             current_guard=STORED_GUARD),
        case("read-response-crc32", "RESPONSE", "CRC32",
             current_guard=RESPONSE_GUARD),
        case("synthetic-noent-crc32", "NOENT", "CRC32",
             owner=(0, 0, 0), payload_id=0, payload=bytes(3),
             current_guard=(0, 0)),
        case("write-unchecked-none", "WRITE", "NONE"),
    ]
    assert vectors[0]["digest_hex"] == "a9e4f7bc"
    assert vectors[1]["digest_hex"] == (
        "f7e9d0a72d1a2dae68704636e377dd1226d00442f6d4073a19d7b00ea0c57858"
        "2d91ec3b1cdda8d40807f68b53fc31cc1beb4bf006ef8956565fa14aa83c895f"
    )
    assert vectors[2]["digest_hex"] == "15f65c57"
    assert vectors[3]["digest_hex"] == (
        "0000000051d6c3b000000003f8703e0b0000001bc35420eb0000008ea5928163"
    )
    assert vectors[5]["digest_hex"] == "a16ea731"
    assert vectors[3]["header_len"] + vectors[3]["effective_len"] == 72
    try:
        digest("FLETCHER4", canonical_input(
            "WRITE", "FLETCHER4", OWNER, 11, PAYLOAD)[0])
    except ValueError:
        pass
    else:
        raise AssertionError("unaligned Fletcher4 input was accepted")
    json.dump({"spec_commit": "e597788be5336d9e013981427cf61ff0fec32e61",
               "vectors": vectors}, sys.stdout, indent=2)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
