#!/usr/bin/env python3
"""Watch Kad searches of a running emulecored over IPC, then rate Kad health.

Polls for a given time:
  eD2K Kad: GetKadStatus 211, GetKadSearches 216 (outgoing), GetKadIncoming 227 (incoming)
  ed3k Kad: GetEd3kKadContacts 1200, GetEd3kKadLookups 1201, GetEd3kKadIncoming 1206
Rows seen at the first poll are the baseline: only searches/requests that show up later count.

Usage:
  scripts/kad-search-monitor.py 300                 # 5 min, both networks
  scripts/kad-search-monitor.py 10m --network ed2k --json out.json
  scripts/kad-search-monitor.py 120 --host 10.0.0.5 --token <ipc token>   # remote: TLS

No third-party modules. Localhost + no token = plain TCP session (IpcClientHandler).
Exit code: 0 healthy, 1 warnings, 2 bad, 3 no connection.
"""

from __future__ import annotations

import argparse
import json
import re
import socket
import ssl
import struct
import sys
import time
from collections import Counter, defaultdict
from dataclasses import dataclass, field

# IPC types (src/ipc/IpcProtocol.h)
HANDSHAKE, HANDSHAKE_OK, RESULT, ERROR = 100, 300, 301, 302
GET_KAD_STATUS, GET_KAD_SEARCHES, GET_KAD_INCOMING = 211, 216, 227
GET_ED3K_KAD_CONTACTS, GET_ED3K_KAD_LOOKUPS, GET_ED3K_KAD_INCOMING = 1200, 1201, 1206

ED2K_IN_TYPES = {0: "Bootstrap", 1: "Node Lookup", 2: "Keyword Search", 3: "Source Search",
                 4: "Notes Search", 5: "Store Keyword", 6: "Store Source", 7: "Store Notes",
                 8: "Firewall Check", 9: "Find Buddy", 10: "Callback"}
ED2K_REFUSALS = {1: "malformed", 2: "we are firewalled", 3: "own buddy", 4: "buddy slots full",
                 5: "ourselves", 6: "fw check running", 7: "silent cool-off", 8: "IP served",
                 9: "known client"}
ED3K_KINDS = {0: "Nodes", 1: "Source", 2: "Keyword", 3: "Note", 4: "Set head", 5: "Set member",
              6: "Live", 7: "Subscription", 8: "Hidden set", 9: "Part", 10: "Friend",
              11: "Anonymous", 12: "Gate", 13: "Alias", 14: "Name", 15: "Name claim",
              16: "Mail", 17: "Proxy", 18: "Service"}
# eD2K search types that look up content (results expected) vs. publish (load expected)
ED2K_FIND = {"File", "Keyword", "Notes", "FindSource"}
ED2K_STORE = {"StoreFile", "StoreKeyword", "StoreNotes"}

OK, WARN, BAD = 0, 1, 2
MARK = {OK: "ok  ", WARN: "WARN", BAD: "BAD "}


def ed3k_in_type(t: int) -> str:
    kind = ED3K_KINDS.get(t % 100, f"Kind {t % 100}")
    return {0: "Node Lookup", 1: f"Search {kind}", 2: f"Store {kind}"}.get(t // 100, kind)


# --------------------------------------------------------------------------- tiny CBOR

def cbor_dumps(v) -> bytes:
    if v is None:
        return b"\xf6"
    if v is True:
        return b"\xf5"
    if v is False:
        return b"\xf4"
    if isinstance(v, int):
        return _head(0, v) if v >= 0 else _head(1, -1 - v)
    if isinstance(v, bytes):
        return _head(2, len(v)) + v
    if isinstance(v, str):
        b = v.encode()
        return _head(3, len(b)) + b
    if isinstance(v, (list, tuple)):
        return _head(4, len(v)) + b"".join(cbor_dumps(x) for x in v)
    if isinstance(v, dict):
        return _head(5, len(v)) + b"".join(cbor_dumps(k) + cbor_dumps(x) for k, x in v.items())
    if isinstance(v, float):
        return b"\xfb" + struct.pack(">d", v)
    raise TypeError(type(v))


def _head(major: int, n: int) -> bytes:
    if n < 24:
        return bytes([major << 5 | n])
    for ai, fmt in ((24, ">B"), (25, ">H"), (26, ">I"), (27, ">Q")):
        if n < 1 << (8 * struct.calcsize(fmt)):
            return bytes([major << 5 | ai]) + struct.pack(fmt, n)
    raise ValueError(n)


def cbor_loads(b: bytes):
    return _dec(b, 0)[0]


def _dec(b: bytes, i: int):
    ib = b[i]
    major, ai = ib >> 5, ib & 31
    i += 1
    if major == 7:
        if ai in (20, 21):
            return ai == 21, i
        if ai == 25:   # half float
            h = struct.unpack(">H", b[i:i + 2])[0]
            return struct.unpack(">e", struct.pack(">H", h))[0], i + 2
        if ai == 26:
            return struct.unpack(">f", b[i:i + 4])[0], i + 4
        if ai == 27:
            return struct.unpack(">d", b[i:i + 8])[0], i + 8
        return None, i
    if ai < 24:
        n = ai
    elif ai == 31:
        n = None
    else:
        size = {24: 1, 25: 2, 26: 4, 27: 8}[ai]
        n = int.from_bytes(b[i:i + size], "big")
        i += size
    if major == 0:
        return n, i
    if major == 1:
        return -1 - n, i
    if major in (2, 3):
        if n is None:
            parts = []
            while b[i] != 0xFF:
                p, i = _dec(b, i)
                parts.append(p)
            return (b"".join(parts) if major == 2 else "".join(parts)), i + 1
        raw = b[i:i + n]
        return (bytes(raw) if major == 2 else raw.decode("utf-8", "replace")), i + n
    if major == 4:
        out = []
        while (n is None and b[i] != 0xFF) or (n is not None and len(out) < n):
            x, i = _dec(b, i)
            out.append(x)
        return out, (i + 1 if n is None else i)
    if major == 5:
        out, count = {}, 0
        while (n is None and b[i] != 0xFF) or (n is not None and count < n):
            k, i = _dec(b, i)
            x, i = _dec(b, i)
            out[k if isinstance(k, (str, int)) else str(k)] = x
            count += 1
        return out, (i + 1 if n is None else i)
    if major == 6:   # tag: wrapped value
        return _dec(b, i)
    raise ValueError(f"bad CBOR major {major}")


# --------------------------------------------------------------------------- IPC

class IpcError(Exception):
    pass


class Ipc:
    def __init__(self, host: str, port: int, token: str, tls: bool, timeout: float = 10):
        raw = socket.create_connection((host, port), timeout=timeout)
        if tls:
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE   # self-signed core cert
            raw = ctx.wrap_socket(raw)
        self.sock = raw
        self.sock.settimeout(timeout)
        self.seq = 1
        self._send([HANDSHAKE, self.seq, "1.1", token])
        while True:
            f = self._recv()
            if f[0] == HANDSHAKE_OK:
                self.hello = f
                return
            if f[0] == ERROR:
                raise IpcError(f"handshake refused: {f[3] if len(f) > 3 else f}")

    def request(self, mtype: int, *fields):
        """(ok, payload); pushes (seq 0) are skipped."""
        self.seq += 1
        seq = self.seq
        self._send([mtype, seq, *fields])
        while True:
            f = self._recv()
            if len(f) < 2 or f[1] != seq:
                continue
            if f[0] == ERROR:
                return False, f[3] if len(f) > 3 else f
            return bool(f[2]) if len(f) > 2 else False, f[3] if len(f) > 3 else None

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _send(self, value):
        body = cbor_dumps(value)
        self.sock.sendall(struct.pack(">I", len(body)) + body)

    def _recv(self) -> list:
        n = struct.unpack(">I", self._exact(4))[0]
        if n > 64 * 1024 * 1024:
            raise IpcError(f"oversized frame {n}")
        v = cbor_loads(self._exact(n))
        return v if isinstance(v, list) else [v]

    def _exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise IpcError("connection closed")
            buf += chunk
        return bytes(buf)


# --------------------------------------------------------------------------- tracking

@dataclass
class Outgoing:
    """One outgoing search/lookup over its lifetime; counters keep their max."""
    key: int
    type: str
    name: str
    first: float
    last: float
    baseline: bool
    ended: bool = False
    stats: dict = field(default_factory=dict)

    def merge(self, row: dict, keys: tuple[str, ...], now: float):
        self.last = now
        for k in keys:
            v = row.get(k)
            if isinstance(v, (int, float)) and not isinstance(v, bool):
                self.stats[k] = max(self.stats.get(k, v), v)
        if row.get("name"):
            self.name = row["name"]

    @property
    def life(self) -> float:
        return self.last - self.first


@dataclass
class NetTrack:
    name: str
    available: bool = False
    polls: int = 0
    failed_polls: int = 0
    status: list = field(default_factory=list)      # (t, dict) samples
    contacts: list = field(default_factory=list)    # (t, count)
    out: dict = field(default_factory=dict)         # key -> Outgoing
    inc: dict = field(default_factory=dict)         # id -> row (new only)
    inc_base: set = field(default_factory=set)      # ids seen at first poll
    inc_max_base: int = 0
    first_poll: bool = True
    errors: list = field(default_factory=list)


ED2K_OUT_KEYS = ("load", "loadResponses", "loadTotal", "packetsSent", "requestAnswers", "responses")
ED3K_OUT_KEYS = ("answered", "asked", "candidates", "sent", "load")


def poll_ed2k(ipc: Ipc, t: NetTrack, now: float):
    ok, st = ipc.request(GET_KAD_STATUS)
    if not ok or not isinstance(st, dict):
        t.failed_polls += 1
        t.errors.append(f"status: {st}")
        return
    t.available = True
    t.polls += 1
    t.status.append((now, st))
    t.contacts.append((now, st.get("contactCount", 0)))

    ok, rows = ipc.request(GET_KAD_SEARCHES)
    live = set()
    if ok and isinstance(rows, list):
        for r in rows:
            sid = r.get("searchId")
            live.add(sid)
            o = t.out.get(sid)
            if o is None:
                o = t.out[sid] = Outgoing(sid, r.get("type", "?"), r.get("name", ""), now, now, t.first_poll)
            o.merge(r, ED2K_OUT_KEYS, now)
            o.ended = False
    for sid, o in t.out.items():
        if sid not in live and not o.ended:
            o.ended = True   # gone from the list: done (lifetime ±1 poll interval)

    ok, rows = ipc.request(GET_KAD_INCOMING)
    if ok and isinstance(rows, list):
        _take_incoming(t, rows)
    t.first_poll = False


def poll_ed3k(ipc: Ipc, t: NetTrack, now: float):
    ok, rows = ipc.request(GET_ED3K_KAD_CONTACTS)
    if not ok:
        t.failed_polls += 1   # node off: failure [false, {error}] with code 0
        if not t.errors:
            t.errors.append(f"contacts: {rows}")
        return
    t.available = True
    t.polls += 1
    t.contacts.append((now, len(rows) if isinstance(rows, list) else 0))

    ok, rows = ipc.request(GET_ED3K_KAD_LOOKUPS)
    if ok and isinstance(rows, list):
        for r in rows:
            lid = r.get("id")
            o = t.out.get(lid)
            if o is None:
                kind = ED3K_KINDS.get(r.get("kind", -1), f"Kind {r.get('kind')}")
                label = ("Store " if r.get("store") else "Find ") + kind
                o = t.out[lid] = Outgoing(lid, label, r.get("purpose", ""), now, now, t.first_poll)
                o.stats["purpose"] = r.get("purpose", "")
            if not o.ended:
                o.merge(r, ED3K_OUT_KEYS, now)
            if r.get("ended") and not o.ended:
                o.ended = True
                # ended before we first saw it running: life unknown
                o.stats["endedAgoMs"] = r.get("endedAgoMs", 0)

    ok, rows = ipc.request(GET_ED3K_KAD_INCOMING)
    if ok and isinstance(rows, list):
        _take_incoming(t, rows)
    t.first_poll = False


def _take_incoming(t: NetTrack, rows: list):
    for r in rows:
        rid = r.get("id")
        if rid is None:
            continue
        if t.first_poll:
            t.inc_base.add(rid)
            t.inc_max_base = max(t.inc_max_base, rid)
        elif rid not in t.inc_base and rid not in t.inc:
            t.inc[rid] = r


# --------------------------------------------------------------------------- evaluation

@dataclass
class Finding:
    level: int
    text: str


def pct(a: float, b: float) -> str:
    return f"{100 * a / b:.0f}%" if b else "-"


def evaluate(t: NetTrack, duration: float, ed2k: bool) -> tuple[list[str], list[Finding]]:
    lines: list[str] = []
    f: list[Finding] = []
    mins = max(duration / 60, 1e-9)

    if not t.available:
        f.append(Finding(WARN if not ed2k else BAD, "not reachable: " + (t.errors[0] if t.errors else "no data")))
        return lines, f

    # --- status / contacts
    counts = [c for _, c in t.contacts]
    cmin, cmax, clast = min(counts), max(counts), counts[-1]
    lines.append(f"contacts: last {clast}, min {cmin}, max {cmax}  ({t.polls} polls, {t.failed_polls} failed)")
    if ed2k:
        st = t.status[-1][1]
        conn_share = sum(1 for _, s in t.status if s.get("connected")) / len(t.status)
        fw = st.get("firewalled")
        lines.append(f"status: running={st.get('running')} connected={st.get('connected')} "
                     f"firewalled={fw} udpFirewalled={st.get('udpFirewalled')} "
                     f"users={st.get('users')} files={st.get('files')}")
        if not st.get("running"):
            f.append(Finding(BAD, "Kad not running"))
            return lines, f
        if conn_share < 1:
            f.append(Finding(BAD if conn_share < 0.5 else WARN, f"connected only {conn_share:.0%} of polls"))
        if fw:
            f.append(Finding(WARN, "TCP firewalled (LowID on Kad) - incoming searches will be few"))
        if st.get("udpFirewalled"):
            f.append(Finding(WARN, "UDP firewalled - other nodes can't route requests to us"))
    if clast < 10:
        f.append(Finding(BAD, f"only {clast} contacts in routing table"))
    elif clast < (50 if ed2k else 20):
        f.append(Finding(WARN, f"few contacts ({clast})"))
    if cmax and cmin < cmax * 0.5:
        f.append(Finding(WARN, f"contact count unstable ({cmin}..{cmax})"))

    # --- outgoing
    new_out = [o for o in t.out.values() if not o.baseline]
    ended = [o for o in t.out.values() if o.ended and not o.baseline]
    lines.append(f"outgoing: {len(new_out)} new ({len(new_out) / mins:.1f}/min), {len(ended)} ended, "
                 f"{sum(1 for o in t.out.values() if o.baseline)} running at start")
    by_type: dict[str, list[Outgoing]] = defaultdict(list)
    for o in t.out.values():
        if not o.baseline or o.ended:
            by_type[o.type].append(o)
    if by_type:
        lines.append(f"  {'type':<22}{'n':>4}{'ended':>6}{'answer%':>9}{'zero-ans':>9}{'results':>9}{'load':>6}{'life s':>8}")
    for typ, os_ in sorted(by_type.items(), key=lambda kv: -len(kv[1])):
        done = [o for o in os_ if o.ended] or os_
        if ed2k:
            sent = sum(o.stats.get("packetsSent", 0) for o in done)
            ans = sum(o.stats.get("requestAnswers", 0) for o in done)
            zero = sum(1 for o in done if o.stats.get("requestAnswers", 0) == 0)
            res = sum(o.stats.get("responses", 0) for o in done)
        else:
            sent = sum(o.stats.get("asked", 0) for o in done)
            ans = sum(o.stats.get("answered", 0) for o in done)
            zero = sum(1 for o in done if o.stats.get("asked", 0) and o.stats.get("answered", 0) == 0)
            res = sum(o.stats.get("candidates", 0) for o in done)
        loads = [o.stats["load"] for o in done if o.stats.get("load", -1) > 0]
        lives = [o.life for o in os_ if o.ended and not o.baseline]
        lines.append(f"  {typ[:21]:<22}{len(os_):>4}{sum(o.ended for o in os_):>6}{pct(ans, sent):>9}"
                     f"{zero:>9}{res:>9}{(sum(loads) / len(loads) if loads else 0):>6.0f}"
                     f"{(sum(lives) / len(lives) if lives else 0):>8.0f}")

    eval_out = [o for o in t.out.values() if o.ended and not o.baseline] or new_out
    if ed2k:
        sent = sum(o.stats.get("packetsSent", 0) for o in eval_out)
        ans = sum(o.stats.get("requestAnswers", 0) for o in eval_out)
        dead = [o for o in eval_out if o.stats.get("packetsSent", 0) > 0 and o.stats.get("requestAnswers", 0) == 0]
        finds = [o for o in eval_out if o.type in ED2K_FIND and o.ended]
        empty_finds = [o for o in finds if o.stats.get("responses", 0) == 0]
        stores = [o for o in eval_out if o.type in ED2K_STORE and o.ended]
        empty_stores = [o for o in stores if o.stats.get("loadTotal", 0) == 0 and o.stats.get("requestAnswers", 0) == 0]
    else:
        sent = sum(o.stats.get("asked", 0) for o in eval_out)
        ans = sum(o.stats.get("answered", 0) for o in eval_out)
        dead = [o for o in eval_out if o.stats.get("asked", 0) > 0 and o.stats.get("answered", 0) == 0]
        finds, empty_finds = [], []
        stores = [o for o in eval_out if o.type.startswith("Store") and o.ended]
        empty_stores = [o for o in stores if o.stats.get("answered", 0) == 0]
    if sent:
        ratio = ans / sent
        lines.append(f"outgoing answer rate: {ans}/{sent} = {ratio:.0%}")
        if ratio < 0.15:
            f.append(Finding(BAD, f"outgoing answer rate {ratio:.0%} - peers don't reply (UDP blocked/obfuscation?)"))
        elif ratio < 0.35:
            f.append(Finding(WARN, f"outgoing answer rate low ({ratio:.0%})"))
    elif duration >= 120 and not new_out:
        f.append(Finding(WARN, "no outgoing searches started"))
    if eval_out and len(dead) / len(eval_out) > 0.3:
        f.append(Finding(WARN, f"{len(dead)}/{len(eval_out)} searches got no answer at all"))
    if finds and len(empty_finds) / len(finds) > 0.7:
        f.append(Finding(WARN, f"{len(empty_finds)}/{len(finds)} find searches ended without results"))
    if stores and len(empty_stores) / len(stores) > 0.5:
        f.append(Finding(WARN, f"{len(empty_stores)}/{len(stores)} publish searches stored nowhere"))
    stuck_after = 300 if ed2k else 180
    stuck = [o for o in t.out.values() if not o.ended and o.life > stuck_after]
    if stuck:
        f.append(Finding(WARN, f"{len(stuck)} searches running > {stuck_after}s: "
                               + ", ".join(f"{o.type} #{o.key}" for o in stuck[:5])))

    # --- incoming
    inc = list(t.inc.values())
    ids = sorted(t.inc)
    lines.append(f"incoming: {len(inc)} new requests ({len(inc) / mins:.1f}/min)")
    if ids:
        span = ids[-1] - t.inc_max_base if t.inc_max_base else ids[-1] - ids[0] + 1
        missed = max(0, span - len(ids))
        if missed:
            lines.append(f"  ~{missed} requests rolled out of the core's ring between polls (lower --interval)")
    if inc:
        type_name = (lambda x: ED2K_IN_TYPES.get(x, f"Type {x}")) if ed2k else ed3k_in_type
        lines.append(f"  {'type':<24}{'n':>6}{'answered':>10}{'refused':>9}{'results':>9}{'stored':>8}")
        groups: dict[int, list[dict]] = defaultdict(list)
        for r in inc:
            groups[r.get("type", -1)].append(r)
        for typ, rs in sorted(groups.items(), key=lambda kv: -len(kv[1])):
            answered = sum(1 for r in rs if r.get("answered"))
            refused = sum(1 for r in rs if r.get("refused", 0) > 0)
            results = sum(max(0, r.get("results", -1)) for r in rs)
            stored = sum(max(0, r.get("stored", -1)) for r in rs)
            lines.append(f"  {type_name(typ)[:23]:<24}{len(rs):>6}{pct(answered, len(rs)):>10}"
                         f"{refused:>9}{results:>9}{stored:>8}")
        refusals = Counter(ED2K_REFUSALS.get(r.get("refused"), str(r.get("refused")))
                           for r in inc if r.get("refused", 0) > 0)
        if refusals:
            lines.append("  refusals: " + ", ".join(f"{k} {v}" for k, v in refusals.most_common()))
        errs = Counter(r.get("error") for r in inc if not ed2k and not r.get("answered"))
        if errs:
            lines.append("  errors: " + ", ".join(f"code {k} ×{v}" for k, v in errs.most_common()))
        cc = Counter(r.get("cc") or "??" for r in inc)
        askers = Counter((r.get("addr") or "?").rsplit(":", 1)[0] for r in inc)
        lines.append(f"  askers: {len(askers)} distinct IPs, {len(cc)} countries; top: "
                     + ", ".join(f"{k} {v}" for k, v in cc.most_common(6)))
        top_ip, top_n = askers.most_common(1)[0]
        if len(inc) >= 50 and top_n / len(inc) > 0.3:
            f.append(Finding(WARN, f"one asker sends {top_n / len(inc):.0%} of incoming requests ({top_ip})"))
        unanswered = [r for r in inc if not r.get("answered") and not r.get("refused", 0)]
        if len(inc) >= 20 and len(unanswered) / len(inc) > 0.3:
            f.append(Finding(WARN, f"{len(unanswered)}/{len(inc)} incoming requests unanswered"))
        if not ed2k:
            not_resp = sum(1 for r in inc if r.get("type", 0) >= 100 and not r.get("responsible"))
            nreq = sum(1 for r in inc if r.get("type", 0) >= 100)
            if nreq:
                lines.append(f"  responsible for {nreq - not_resp}/{nreq} search/store requests")
    rate = len(inc) / mins
    if duration >= 60:
        if rate == 0:
            f.append(Finding(BAD if ed2k else WARN, "no incoming Kad requests - node not routed to (firewalled/unreachable?)"))
        elif ed2k and rate < 2:
            f.append(Finding(WARN, f"few incoming requests ({rate:.1f}/min)"))
    return lines, f


def parse_duration(s: str) -> float:
    m = re.fullmatch(r"(\d+(?:\.\d+)?)([smh]?)", s.strip())
    if not m:
        raise argparse.ArgumentTypeError(f"bad duration {s!r} (e.g. 90, 5m, 1h)")
    return float(m[1]) * {"": 1, "s": 1, "m": 60, "h": 3600}[m[2]]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("duration", type=parse_duration, help="how long to watch: seconds, or 5m / 1h")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=4712)
    ap.add_argument("--token", default="", help="IPC token (needed for remote cores)")
    ap.add_argument("--tls", action="store_true", help="TLS (default for a non-local host)")
    ap.add_argument("--interval", type=float, default=2.0, help="poll interval s (default 2)")
    ap.add_argument("--network", choices=("both", "ed2k", "ed3k"), default="both")
    ap.add_argument("--json", metavar="FILE", help="dump raw tracked data")
    ap.add_argument("-q", "--quiet", action="store_true", help="no progress lines")
    a = ap.parse_args()

    tls = a.tls or a.host not in ("127.0.0.1", "localhost", "::1")
    try:
        ipc = Ipc(a.host, a.port, a.token, tls)
    except (OSError, IpcError) as e:
        print(f"cannot connect to core at {a.host}:{a.port}: {e}", file=sys.stderr)
        return 3
    hello = ipc.hello
    print(f"core {hello[9] if len(hello) > 9 else '?'} pid {hello[7] if len(hello) > 7 else '?'} "
          f"- watching Kad searches for {a.duration:.0f}s (poll {a.interval}s)", file=sys.stderr)

    nets = []
    if a.network in ("both", "ed2k"):
        nets.append((NetTrack("eD2K Kad"), poll_ed2k, True))
    if a.network in ("both", "ed3k"):
        nets.append((NetTrack("ed3k Kad"), poll_ed3k, False))

    start = time.monotonic()
    end = start + a.duration
    next_progress = start + 10
    try:
        while True:
            now = time.monotonic()
            for t, poll, _ in nets:
                try:
                    poll(ipc, t, now - start)
                except (OSError, IpcError) as e:
                    print(f"IPC lost: {e}", file=sys.stderr)
                    end = now
                    break
            if now >= end:
                break
            if not a.quiet and now >= next_progress:
                parts = [f"{t.name}: out {sum(not o.baseline for o in t.out.values())} in {len(t.inc)}"
                         for t, _, _ in nets if t.available]
                print(f"[{now - start:5.0f}s] " + " | ".join(parts), file=sys.stderr)
                next_progress = now + 10
            time.sleep(max(0.0, min(a.interval, end - time.monotonic())))
    except KeyboardInterrupt:
        print("interrupted - evaluating what was seen", file=sys.stderr)
    ipc.close()
    elapsed = time.monotonic() - start

    worst = OK
    print(f"\n=== Kad search health - {elapsed:.0f}s watched ===")
    for t, _, ed2k in nets:
        lines, findings = evaluate(t, elapsed, ed2k)
        level = max((x.level for x in findings), default=OK)
        if not t.available and not ed2k:
            level = WARN   # ed3k off is not a core failure
        worst = max(worst, level)
        print(f"\n[{MARK[level].strip()}] {t.name}")
        for ln in lines:
            print("  " + ln)
        for x in findings:
            print(f"  {MARK[x.level]} {x.text}")
        if not findings:
            print(f"  {MARK[OK]} no problems found")
    print(f"\noverall: {['HEALTHY', 'WARNINGS', 'BAD'][worst]}")

    if a.json:
        dump = {t.name: {
            "status": t.status[-1][1] if t.status else None,
            "contacts": t.contacts,
            "outgoing": [vars(o) for o in t.out.values()],
            "incoming": list(t.inc.values()),
        } for t, _, _ in nets}
        with open(a.json, "w") as fp:
            json.dump(dump, fp, indent=1, default=str)
        print(f"raw data: {a.json}", file=sys.stderr)
    return worst


if __name__ == "__main__":
    sys.exit(main())
