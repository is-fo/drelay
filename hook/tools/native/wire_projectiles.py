#!/usr/bin/env python3
"""Decode `Projectiles` (0x56) frames out of a drelay relay log.

Why this exists: the relay forwards the frame and logs its hex but does not
decode it into `data`, and the in-process probe must eventually do that in C++.
This script is the offline reference for the field order in
`docs/hook/aot/WIRE-STATE-SPEC.md` section 2.4, and its acceptance test is the
same one the client uses: a frame is only accepted when the walk consumes
*exactly* the payload, and a short or long walk discards the whole frame.

Usage:
    python wire_projectiles.py <relay-log> [--limit N] [--json out.jsonl] [-v]

The relay log line shape it reads:

    [Game#28 S->C]       23:31:15.423 len=57 id=0x56 Projectiles 5600...
    [Game_Slave#37 S->C] 00:05:00.113 len=61 id=0x56 Projectiles 5600...

The session prefix is `Game#N` for the Nexus and `Game_Slave#N` for an instance
(dungeon).  The first version only accepted `Game#`, so every dungeon frame was
silently skipped and the corpus looked 1 275 frames smaller.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass, asdict, field
from pathlib import Path
from typing import Any

LINE_RE = re.compile(
    r"\[(?P<sess>[\w-]+#\d+) (?P<dir>[SC]->[SC])\] (?P<time>[\d:.]+) "
    r"len=(?P<len>\d+) id=0x(?P<id>[0-9A-Fa-f]+) (?P<name>\S+)\s+(?P<hex>[0-9A-Fa-f]+)"
)


class Overrun(Exception):
    pass


class Reader:
    def __init__(self, data: bytes, offset: int = 0) -> None:
        self.b = data
        self.o = offset

    def remaining(self) -> int:
        return len(self.b) - self.o

    def need(self, n: int) -> None:
        if self.o + n > len(self.b):
            raise Overrun(f"need {n} at {self.o}, have {len(self.b) - self.o}")

    def u8(self) -> int:
        self.need(1)
        v = self.b[self.o]
        self.o += 1
        return v

    def bool(self) -> bool:
        return self.u8() == 1

    def i16(self) -> int:
        self.need(2)
        v = int.from_bytes(self.b[self.o:self.o + 2], "little", signed=True)
        self.o += 2
        return v

    def f32(self) -> float:
        import struct
        self.need(4)
        v = struct.unpack_from("<f", self.b, self.o)[0]
        self.o += 4
        return v

    def rgba(self) -> tuple[int, int, int, int]:
        self.need(4)
        v = tuple(self.b[self.o:self.o + 4])
        self.o += 4
        return v  # type: ignore[return-value]

    def point(self) -> tuple[float, float]:
        return (self.f32(), self.f32())

    def varint(self) -> int:
        self.need(1)
        x = self.b[self.o]
        self.o += 1
        res = x & 0x3F
        neg = bool(x & 0x40)
        shift = 6
        while x & 0x80:
            self.need(1)
            x = self.b[self.o]
            self.o += 1
            res |= (x & 0x7F) << shift
            shift += 7
        return -res if neg else res


@dataclass
class Proc:
    has_affix: bool
    affix_type: int | None
    item_type: int | None
    proc_type: int
    proc_index: int
    proj_index: int


@dataclass
class GameProjectile:
    x: float
    y: float
    owner_id: int
    start_id: int
    index: int
    slot_index: int
    angle: float
    damage: int
    damage_health_pct: float
    mana_damage: int
    damage_mana_pct: float
    barrier_damage: int
    damage_barrier_pct: float
    amount: int
    angle_gap: float
    affix_type: int
    texture_index: int
    owner_type: int
    sprite_index: int
    critical_hit: bool
    critical_damage: float
    proc: Proc | None
    is_ricochet: bool
    target_position: tuple[float, float] | None
    homing_target_id: int | None


@dataclass
class AoeProjectile:
    target: tuple[float, float]
    owner_id: int
    owner_type: int
    proj_id: int
    index: int
    value: int
    damage_health_pct: float
    mana_damage: int
    damage_mana_pct: float
    barrier_damage: int
    damage_barrier_pct: float
    affix_type: int
    # The bomb block is only decoded to its first field: its exact colour
    # encoding is not needed to prove the projectile walk, and guessing it
    # would make the acceptance test lie.
    has_bomb_data: bool


@dataclass
class ProjectilesFrame:
    session: str
    time: str
    frame_len: int
    pid: int
    projectiles: list[GameProjectile] = field(default_factory=list)
    aoe_count: int = 0
    aoes: list[AoeProjectile] = field(default_factory=list)
    consumed: int = 0
    trailing: int = 0


def read_proc(r: Reader) -> Proc:
    has_affix = r.bool()
    affix_type = r.i16() if has_affix else None
    item_type = None if has_affix else r.i16()
    return Proc(
        has_affix=has_affix,
        affix_type=affix_type,
        item_type=item_type,
        proc_type=r.u8(),
        proc_index=r.u8(),
        proj_index=r.u8(),
    )


def read_game_projectile(r: Reader) -> GameProjectile:
    p = GameProjectile(
        x=0.0, y=0.0, owner_id=0, start_id=0, index=0, slot_index=0, angle=0.0,
        damage=0, damage_health_pct=0.0, mana_damage=0, damage_mana_pct=0.0,
        barrier_damage=0, damage_barrier_pct=0.0, amount=1, angle_gap=0.0,
        affix_type=0, texture_index=0, owner_type=0, sprite_index=0,
        critical_hit=False, critical_damage=0.0, proc=None, is_ricochet=False,
        target_position=None, homing_target_id=None,
    )
    p.x, p.y = r.point()
    p.owner_id = r.varint()
    p.start_id = r.varint()
    p.index = r.u8()
    p.slot_index = r.u8()
    p.angle = r.f32()
    p.damage = r.varint()
    p.damage_health_pct = r.f32()
    p.mana_damage = r.varint()
    p.damage_mana_pct = r.f32()
    p.barrier_damage = r.varint()
    p.damage_barrier_pct = r.f32()
    p.amount = r.u8()
    # GameProjectile.Read (decomp line 273): AngleGap is a float, read only when
    # Amount > 1.  WIRE-STATE-SPEC listed it as u8; the live frames agree with
    # the decomp, not the spec, so this is the corrected layout.
    if p.amount > 1:
        p.angle_gap = r.f32()
    p.affix_type = r.varint()
    p.texture_index = r.u8()
    p.owner_type = r.i16()
    p.sprite_index = r.u8()
    p.critical_hit = r.bool()
    p.critical_damage = r.f32()
    if r.bool():
        p.proc = read_proc(r)
    p.is_ricochet = r.bool()
    if r.bool():
        p.target_position = r.point()
    if r.bool():
        p.homing_target_id = r.varint()
    return p


def read_aoe(r: Reader) -> AoeProjectile:
    a = AoeProjectile(
        target=(0.0, 0.0), owner_id=0, owner_type=0, proj_id=0, index=0,
        value=0, damage_health_pct=0.0, mana_damage=0, damage_mana_pct=0.0,
        barrier_damage=0, damage_barrier_pct=0.0, affix_type=0,
        has_bomb_data=False,
    )
    a.target = r.point()
    a.owner_id = r.varint()
    a.owner_type = r.varint()
    a.proj_id = r.varint()
    a.index = r.u8()
    a.value = r.varint()
    a.damage_health_pct = r.f32()
    a.mana_damage = r.varint()
    a.damage_mana_pct = r.f32()
    a.barrier_damage = r.varint()
    a.damage_barrier_pct = r.f32()
    a.affix_type = r.varint()
    a.has_bomb_data = r.bool()
    if a.has_bomb_data:
        # Not fully reversed; stop the walk at the first bomb field so the
        # frame is reported as "aoe tail not consumed" rather than mis-decoded.
        raise Overrun("AoeProjectile bomb block not reversed")
    return a


def decode_frame(payload: bytes, session: str, time: str) -> ProjectilesFrame:
    r = Reader(payload, 2)  # 2-byte LE packet id
    out = ProjectilesFrame(session=session, time=time, frame_len=len(payload), pid=0)
    out.pid = r.varint()
    count = r.varint()
    if count < 0 or count > 4096:
        raise Overrun(f"implausible projectile count {count}")
    for _ in range(count):
        out.projectiles.append(read_game_projectile(r))
    out.aoe_count = r.varint()
    if out.aoe_count < 0 or out.aoe_count > 4096:
        raise Overrun(f"implausible aoe count {out.aoe_count}")
    for _ in range(out.aoe_count):
        out.aoes.append(read_aoe(r))
    out.consumed = r.o
    out.trailing = r.remaining()
    return out


def iter_projectile_frames(path: Path):
    with path.open("r", encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            if "id=0x56 " not in line or "Projectiles" not in line:
                continue
            m = LINE_RE.search(line)
            if not m:
                continue
            payload = bytes.fromhex(m.group("hex"))
            yield lineno, m.group("sess"), m.group("time"), int(m.group("len")), payload


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log", type=Path, help="relay-*.log to read")
    ap.add_argument("--limit", type=int, default=0, help="stop after N frames (0 = all)")
    ap.add_argument("--json", type=Path, default=None, help="write decoded frames as JSONL")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    ok = 0
    bad = 0
    seen_sessions: dict[str, int] = {}
    owners: dict[int, int] = {}
    examples: list[ProjectilesFrame] = []
    json_out = args.json.open("w", encoding="utf-8") if args.json else None
    try:
        for lineno, sess, t, flen, payload in iter_projectile_frames(args.log):
            if args.limit and (ok + bad) >= args.limit:
                break
            try:
                if len(payload) != flen:
                    raise Overrun(f"hex is {len(payload)} bytes, line says {flen}")
                fr = decode_frame(payload, sess, t)
                if fr.trailing != 0:
                    raise Overrun(f"{fr.trailing} trailing bytes after {fr.consumed}/{len(payload)}")
            except Overrun as e:
                bad += 1
                if args.verbose or bad <= 5:
                    print(f"line {lineno} {sess} {t}: REJECT ({e})", file=sys.stderr)
                continue
            ok += 1
            seen_sessions[sess] = seen_sessions.get(sess, 0) + 1
            for p in fr.projectiles:
                owners[p.owner_id] = owners.get(p.owner_id, 0) + 1
            if len(examples) < 20:
                examples.append(fr)
            if json_out:
                json_out.write(json.dumps({
                    "session": fr.session, "time": fr.time, "pid": fr.pid,
                    "projectiles": [asdict(p) for p in fr.projectiles],
                    "aoes": [asdict(a) for a in fr.aoes],
                }) + "\n")
    finally:
        if json_out:
            json_out.close()

    total_projectiles = sum(len(f.projectiles) for f in examples)
    print(f"frames: {ok} decoded, {bad} rejected")
    for sess, n in sorted(seen_sessions.items()):
        print(f"  {sess}: {n} frames")
    print(f"owners seen (top 10): {sorted(owners.items(), key=lambda kv: -kv[1])[:10]}")
    if examples:
        show = examples[:3]
        for fr in show:
            print(f"\n{fr.session} {fr.time} pid={fr.pid} projectiles={len(fr.projectiles)} aoes={fr.aoe_count}")
            for p in fr.projectiles[:4]:
                print(f"  pos=({p.x:.2f},{p.y:.2f}) owner={p.owner_id} start={p.start_id} "
                      f"idx={p.index} slot={p.slot_index} angle={p.angle:.3f} dmg={p.damage} "
                      f"amount={p.amount} gap={p.angle_gap} ownerType={p.owner_type} "
                      f"sprite={p.sprite_index} crit={p.critical_hit} proc={p.proc is not None} "
                      f"ricochet={p.is_ricochet}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
