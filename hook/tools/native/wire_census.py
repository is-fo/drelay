"""wire_census.py -- summarise the frames a DrelayState.dll run copied off the wire.

The state probe logs one line per complete Telepathy frame:

    frame S t=<qpc> len=<n> id=0x%04x hex=<bytes>

S = the client called send() (client -> server), R = recv() (server -> client).
This tool turns that into per-direction, per-id counts/rates and decodes the two
packets the probe itself parses (Move, HealthUpdate), so a capture can be checked
against the relay's own log without opening the JSONL.

    python hook/tools/native/wire_census.py <run-dir>/state.log
    python hook/tools/native/wire_census.py <log> --json

Exit: 0 parsed at least one frame, 1 no frames found.
"""
import json
import re
import struct
import sys
from collections import Counter, defaultdict

FRAME_RE = re.compile(
    r"^frame (S|R) t=(\d+) len=(\d+) id=0x([0-9a-f]{4})(?: trunc)? hex=([0-9a-f ]*)",
    re.IGNORECASE,
)


def read_varint(buf, off):
    b = buf[off]
    off += 1
    value = b & 0x3F
    shift = 6
    while b & 0x80:
        if off >= len(buf):
            return None, off
        b = buf[off]
        off += 1
        value |= (b & 0x7F) << shift
        shift += 7
    return (-value if b & 0x40 else value), off


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 1
    path = argv[1]
    as_json = "--json" in argv
    counts = defaultdict(Counter)
    first_qpc = last_qpc = None
    qpf = 10_000_000.0
    moves = []
    healths = []

    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            m = FRAME_RE.match(line)
            if not m:
                if line.startswith("  clock="):
                    qpf = float(re.search(r"clock=([0-9.]+)", line).group(1))
                continue
            direction, qpc, length, pid, hexstr = m.groups()
            qpc = int(qpc)
            first_qpc = qpc if first_qpc is None else min(first_qpc, qpc)
            last_qpc = qpc if last_qpc is None else max(last_qpc, qpc)
            payload = bytes.fromhex(hexstr.replace(" ", ""))
            counts[direction][int(pid, 16)] += 1

            body = payload[4:]
            if direction == "S" and int(pid, 16) == 0x4A and len(body) >= 10:
                x, y = struct.unpack_from("<ff", body, 2)
                moves.append((qpc, x, y))
            elif direction == "R" and int(pid, 16) == 0x46 and len(body) >= 4:
                max_hp, off = read_varint(body, 2)
                hp, _ = read_varint(body, off)
                if max_hp is not None and hp is not None:
                    healths.append((qpc, max_hp, hp))

    total = sum(sum(c.values()) for c in counts.values())
    if not total:
        print(f"no frames in {path}")
        return 1
    seconds = (last_qpc - first_qpc) / qpf if first_qpc is not None else 0.0

    def top(direction, n=12):
        rows = []
        for pid, count in counts[direction].most_common(n):
            rate = count / seconds if seconds > 0 else 0.0
            rows.append({"id": f"0x{pid:02x}", "count": count, "rate": round(rate, 2)})
        return rows

    result = {
        "log": path,
        "seconds": round(seconds, 2),
        "total_frames": total,
        "client_to_server": {"total": sum(counts["S"].values()), "top": top("S")},
        "server_to_client": {"total": sum(counts["R"].values()), "top": top("R")},
        "moves": len(moves),
        "health_updates": len(healths),
    }
    if moves:
        result["move_first"] = {"x": round(moves[0][1], 3), "y": round(moves[0][2], 3)}
        result["move_last"] = {"x": round(moves[-1][1], 3), "y": round(moves[-1][2], 3)}
        result["move_net"] = {
            "x": round(moves[-1][1] - moves[0][1], 3),
            "y": round(moves[-1][2] - moves[0][2], 3),
        }
    if healths:
        result["health_last"] = {"max": healths[-1][1], "hp": healths[-1][2]}

    if as_json:
        print(json.dumps(result, indent=2))
    else:
        print(f"{path}")
        print(f"  window {result['seconds']:.2f}s, {total} frames")
        print(f"  client->server {result['client_to_server']['total']} frames")
        for row in result["client_to_server"]["top"]:
            print(f"    {row['id']:<6} {row['count']:>6}  {row['rate']:>7.2f}/s")
        print(f"  server->client {result['server_to_client']['total']} frames")
        for row in result["server_to_client"]["top"]:
            print(f"    {row['id']:<6} {row['count']:>6}  {row['rate']:>7.2f}/s")
        if moves:
            print(f"  Move samples {len(moves)}: first ({result['move_first']['x']}, "
                  f"{result['move_first']['y']}) last ({result['move_last']['x']}, "
                  f"{result['move_last']['y']}) net ({result['move_net']['x']}, "
                  f"{result['move_net']['y']})")
        if healths:
            print(f"  HealthUpdate samples {len(healths)}, last max={healths[-1][1]} hp={healths[-1][2]}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
