#!/usr/bin/env python3
"""Refresh the bundled eD2K Kad nodes.dat from a local profile, without private data.

Usage: scripts/update-kad-nodes.py [--dir DIR] [--out FILE]
Also run by: scripts/publish-release.sh when the committed file is older than a week.

--dir  profile config dir holding nodes.dat   (default: ~/eMuleQt/Config)
--out  file to replace                        (default: data/config/nodes.dat)

Writes MFC's bootstrap edition (version 3, edition 1; DbgWriteBootstrapFile()): clients
probe its contacts one by one instead of all adding them to their routing table. It has
no fields for the UDP keys and our public IP, which the profile's version 2 file carries.
Dropped: unverified, Kad1, non-public contacts, and nodes on our own IP. Sorted by
Kad ID, as the saved order follows the distance to our own ID.
Any problem fails the run, the old file stays as is.
"""

import argparse
import ipaddress
import os
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
NAME = "nodes.dat"

# profile file, RoutingZone::writeFile(): [0][version 2][count], then the contacts
HEADER = struct.Struct("<III")
# id, ip (host order), udp port, tcp port, Kad version, udp key, our ip, verified
CONTACT = struct.Struct("<16sIHHBIIB")
# bundled file, RoutingZone::readBootstrapNodesDat(): [0][version 3][edition 1][count]
OUT_HEADER = struct.Struct("<IIII")
OUT_CONTACT = struct.Struct("<16sIHHB")  # the first five fields only
MIN_KAD_VERSION = 2   # older = Kad1, the loader rejects it
DNS_MAX_VERSION = 5   # loader rejects udp port 53 up to this version
MIN_CONTACTS = 50     # fewer = thin routing table, keep ours


def main():
    ap = argparse.ArgumentParser(description="Refresh the bundled eD2K Kad nodes.dat, without private data.")
    ap.add_argument("--dir", type=Path, default=Path.home() / "eMuleQt/Config",
                    help="config dir to fetch nodes.dat from (default: %(default)s)")
    ap.add_argument("--out", type=Path, default=ROOT / "data/config" / NAME,
                    help="file to replace (default: %(default)s)")
    args = ap.parse_args()

    src = args.dir.expanduser() / NAME
    try:
        data = src.read_bytes()
        age_days = (time.time() - src.stat().st_mtime) / 86400
        contacts = parse(data)
        public = to_public(contacts)
        if len(public) < MIN_CONTACTS:
            raise ValueError(f"only {len(public)} usable contacts, need {MIN_CONTACTS}")
        write(args.out, public)
    except (OSError, ValueError) as e:
        sys.exit(f"error: {src}: {e}; {args.out} not changed")
    print(f"{args.out}: {len(public)} of {len(contacts)} contacts from {src} (saved {age_days:.1f} days ago)")


def parse(data):
    if len(data) < HEADER.size:
        raise ValueError("too short")
    zero, version, count = HEADER.unpack_from(data)
    if zero != 0 or version != 2:
        raise ValueError("not a version 2 nodes.dat")
    if len(data) != HEADER.size + count * CONTACT.size:
        raise ValueError(f"size does not match {count} contacts")
    return list(CONTACT.iter_unpack(data[HEADER.size:]))


def to_public(contacts):
    own_ips = {c[6] for c in contacts if c[6]}
    public = []
    for kad_id, ip, udp, tcp, version, _key, _own_ip, verified in contacts:
        if not verified or version < MIN_KAD_VERSION or udp == 0 or not any(kad_id):
            continue
        if udp == 53 and version <= DNS_MAX_VERSION:
            continue
        if ip in own_ips or not ipaddress.IPv4Address(ip).is_global:
            continue
        public.append((kad_id, ip, udp, tcp, version))
    return sorted(public)


def write(out, contacts):
    tmp = out.with_name(out.name + ".tmp")
    try:
        tmp.write_bytes(OUT_HEADER.pack(0, 3, 1, len(contacts)) + b"".join(OUT_CONTACT.pack(*c) for c in contacts))
        os.replace(tmp, out)
    finally:
        tmp.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
