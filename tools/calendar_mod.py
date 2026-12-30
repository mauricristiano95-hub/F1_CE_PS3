"""Custom 1..24-round season calendar builder for F1CE season packs.

Supports re-ordering rounds, adding/removing races (1..24 rounds, capped at 24),
and placing non-original-18 track slots (Slot 19 Jerez and dynamic Slots 20+) onto
any round.

Generates:
  - DATABASE/offline.wad/career.bin   (Career Mode: 1..24 rounds, 3 sections rebuilt)
  - DATABASE/calendar.txt             (World Championship Mode: 18-round calendars only)

Source of truth saved by Content Manager:
  - DATABASE/calendar.json            (JSON list of 1..24 track slot IDs)
"""
from __future__ import annotations

import datetime
import json
import math
import struct
from pathlib import Path
from typing import Any

import entities

CALENDAR_JSON = 'DATABASE/calendar.json'
CALENDAR_TXT = 'DATABASE/calendar.txt'
CAREER_BIN_REL = 'DATABASE/offline.wad/career.bin'

MIN_ROUNDS = 1
MAX_ROUNDS = 24
CAREER_SAVE_BUF_SIZE = 0x6800  # sub_001ECE90: fixed 26,624-byte Career save slot

STOCK_CALENDAR: list[str] = [
    'Bahrain',
    'Sepang',
    'Melbourne',
    'Imola',
    'Nurburgring',
    'Barcelona',
    'MonteCarlo',
    'Silverstone',
    'Montreal',
    'Indy',
    'Magnycours',
    'Hockenheim',
    'Hungaroring',
    'Istanbul',
    'Monza',
    'Shanghai',
    'Suzuka',
    'Interlagos',
]

STOCK_DATES: list[str] = [
    'Mar 12', 'Mar 19', 'Apr 02', 'Apr 23', 'May 07', 'May 14',
    'May 28', 'Jun 11', 'Jun 25', 'Jul 02', 'Jul 16', 'Jul 30',
    'Aug 06', 'Aug 27', 'Sep 10', 'Oct 01', 'Oct 08', 'Oct 22',
]

STOCK_GP_DATES: list[datetime.date] = [
    datetime.date(2006, 3, 12), datetime.date(2006, 3, 19), datetime.date(2006, 4, 2),
    datetime.date(2006, 4, 23), datetime.date(2006, 5, 7), datetime.date(2006, 5, 14),
    datetime.date(2006, 5, 28), datetime.date(2006, 6, 11), datetime.date(2006, 6, 25),
    datetime.date(2006, 7, 2), datetime.date(2006, 7, 16), datetime.date(2006, 7, 30),
    datetime.date(2006, 8, 6), datetime.date(2006, 8, 27), datetime.date(2006, 9, 10),
    datetime.date(2006, 10, 1), datetime.date(2006, 10, 8), datetime.date(2006, 10, 22),
]

# Stock career.bin binary layout constants
CAREER_BIN_SIZE = 7344
HEADER_END_SEASON_OFF = 0x004C
SEC1_OFFSET = 0x0060
SEC1_COUNT = 21
SEC1_GP_START = 0x0064
SEC1_GP_STRIDE = 20
SEC1_TAIL_START = 0x01CC
SEC1_TAIL_END = 0x022A
SEC1_FINALE_DATE_REL = 0x04    # 0x01D0: Wed finale awards (final GP + 3 days)
SEC1_FINALE_HASH_REL = 0x15    # 0x01E1: final GP track hash
SEC1_EOS_DATE_REL = 0x2D       # 0x01F9: Fri end-of-season (final GP + 5 days)
SEC1_EOC_DATE_REL = 0x3D       # 0x0209: Season 5 end-of-career anchor

SEC2_OFFSET = 0x022A
SEC2_COUNT = 49
SEC2_END = 0x04C6
SEC2_TEST_TRACKS_COUNT = 3

SEC3_OFFSET = 0x195C
SEC3_STOCK_COUNT = 18
SEC3_REC_SIZE = 32
SEC3_TAIL_OFFSET = 0x1BA8  # 0x195C + 12 + 18 * 32


def pack_date(d: datetime.date) -> int:
    """Pack a calendar date into EBOOT's 32-bit format (sub_002561F4..sub_002562C8)."""
    return (d.year << 14) | ((d.month - 1) << 9) | (d.day << 4) | d.weekday()


def unpack_date(v: int) -> datetime.date:
    """Unpack EBOOT's 32-bit packed calendar date."""
    return datetime.date((v >> 14) & 0x3FFFF, ((v >> 9) & 0x1F) + 1, (v >> 4) & 0x1F)


def compute_round_dates(n: int) -> list[datetime.date]:
    """Return n strictly increasing GP Sundays for a Career season (1..24 rounds)."""
    if not (MIN_ROUNDS <= n <= MAX_ROUNDS):
        raise ValueError(f'calendar round count must be {MIN_ROUNDS}..{MAX_ROUNDS}, got {n}')
    if n == 18:
        return list(STOCK_GP_DATES)
    if n == 1:
        return [STOCK_GP_DATES[0]]
    if n < 18:
        idxs = [round(i * 17 / (n - 1)) for i in range(n)]
        # Guarantee strictly increasing indices (always possible since n <= 17 < 18)
        for i in range(1, n):
            if idxs[i] <= idxs[i - 1]:
                idxs[i] = idxs[i - 1] + 1
        return [STOCK_GP_DATES[i] for i in idxs]
    # 19..24 rounds: evenly spaced across all 38 Sundays 2006-03-12 .. 2006-11-26
    pool: list[datetime.date] = []
    cur = datetime.date(2006, 3, 12)
    end = datetime.date(2006, 11, 26)
    while cur <= end:
        pool.append(cur)
        cur += datetime.timedelta(days=7)
    idxs = [round(i * (len(pool) - 1) / (n - 1)) for i in range(n)]
    for i in range(1, n):
        if idxs[i] <= idxs[i - 1]:
            idxs[i] = idxs[i - 1] + 1
    return [pool[i] for i in idxs]


def format_round_dates(n: int) -> list[str]:
    """Return short display labels (e.g. 'Mar 12') matching compute_round_dates(n)."""
    return [d.strftime('%b %d') for d in compute_round_dates(n)]


def load_calendar(pack: Path, *, strict=False) -> list[str] | None:
    """Read DATABASE/calendar.json as a list of 1..24 non-empty track IDs, or None."""
    p = Path(pack) / CALENDAR_JSON
    try:
        data = json.loads(p.read_text(encoding='utf-8'))
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as exc:
        if strict:
            raise ValueError(f'{CALENDAR_JSON}: {exc}') from exc
        return None
    if (not isinstance(data, list) or not MIN_ROUNDS <= len(data) <= MAX_ROUNDS
            or not all(isinstance(x, str) and x.strip() for x in data)):
        if strict:
            raise ValueError(f'{CALENDAR_JSON}: expected 1–24 nonblank track IDs')
        return None
    return [x.strip() for x in data]


def is_custom_calendar(cal: list[str] | None) -> bool:
    """True iff cal is a valid 1..24-round calendar that differs from the stock 2006 order."""
    return (
        isinstance(cal, list)
        and MIN_ROUNDS <= len(cal) <= MAX_ROUNDS
        and list(cal) != STOCK_CALENDAR
    )


def save_calendar(pack: Path, cal: list[str]) -> None:
    """Write DATABASE/calendar.json, or remove it if equal to STOCK_CALENDAR."""
    if not (MIN_ROUNDS <= len(cal) <= MAX_ROUNDS):
        raise ValueError(f'calendar round count must be {MIN_ROUNDS}..{MAX_ROUNDS}, got {len(cal)}')
    p = Path(pack) / CALENDAR_JSON
    if list(cal) == STOCK_CALENDAR:
        p.unlink(missing_ok=True)
        return
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(list(cal), indent=1) + '\n', encoding='utf-8', newline='\n')


def build_calendar_txt(cal: list[str]) -> str:
    """Build DATABASE/calendar.txt for runtime/mods.cpp (18-round World Championship mode)."""
    if len(cal) != 18:
        raise ValueError(f'DATABASE/calendar.txt requires exactly 18 rounds, got {len(cal)}')
    lines = [
        '# Custom 18-round season calendar (generated by season_pack.py build from DATABASE/calendar.json)',
        '# One track slot ID per line, Round 1 through Round 18.',
    ]
    lines.extend(cal)
    return '\n'.join(lines) + '\n'


def _valid_hash_ref(val: Any, valid_map: dict[str, int], default_h: int) -> int:
    if isinstance(val, str):
        s = val.strip()
        if s and not s.startswith('#'):
            if s in valid_map:
                return valid_map[s]
            return entities.name_hash(s)
    return default_h


def _finite_pos(val: Any, fallback: float) -> float:
    try:
        f = float(val)
    except (TypeError, ValueError):
        return fallback
    return f if math.isfinite(f) and f > 0.0 else fallback


def _build_track_history_entry(
    th: int,
    row: dict[str, Any] | None,
    default_rec: tuple[int, int, int, int, int, float, float, float],
    driver_hashes: dict[str, int],
    team_hashes: dict[str, int],
) -> bytes:
    """Construct a valid 32-byte career.bin Section 3 TrackHistory record for a non-stock track."""
    _, def_pd, def_lrd, def_wd, def_wt, _, _, _ = default_rec
    if not row:
        return struct.pack('>5I3f', th, def_pd, def_lrd, def_wd, def_wt, 90.0, 55.0 * 90.0, 90.0)

    pd = _valid_hash_ref(row.get('pole_2005_driver'), driver_hashes, def_pd)
    lrd = _valid_hash_ref(row.get('lap_record_driver'), driver_hashes, def_lrd)
    wd = _valid_hash_ref(row.get('winner_2005_driver'), driver_hashes, def_wd)
    wt = _valid_hash_ref(row.get('winner_2005_team'), team_hashes, def_wt)

    laps = 55
    try:
        lv = int(row.get('laps', 55))
        if lv > 0:
            laps = lv
    except (TypeError, ValueError):
        pass

    lap_t = _finite_pos(row.get('lap_record_s'), 90.0)
    pole_t = _finite_pos(row.get('pole_2005_time_s'), lap_t)
    # In entities.bin Section 4, 'track_length_m' actually stores the 2005 race winning time in seconds.
    race_t = _finite_pos(row.get('track_length_m'), float(laps) * lap_t)
    return struct.pack('>5I3f', th, pd, lrd, wd, wt, pole_t, race_t, lap_t)


def _parse_stock_sec2(stock_career_bytes: bytes) -> tuple[list[tuple[datetime.date, bytes]], list[tuple[int, int]], list[bytes]]:
    """Parse stock career.bin Section 2 into (trials, gp_pairs, mid_season_tests)."""
    cnt2 = struct.unpack_from('>I', stock_career_bytes, SEC2_OFFSET)[0]
    if cnt2 != SEC2_COUNT:
        raise ValueError(f'career.bin Section 2 count mismatch: {cnt2} (expected {SEC2_COUNT})')

    pos = SEC2_OFFSET + 4
    trials: list[tuple[datetime.date, bytes]] = []
    gp_pairs: list[tuple[int, int]] = []
    mid_tests: list[bytes] = []
    pending_fri: tuple[int, int] | None = None

    for idx in range(cnt2):
        raw_dt, kind, th = struct.unpack_from('>3I', stock_career_bytes, pos)
        if kind == 2:
            sz = 24
            trials.append((unpack_date(raw_dt), stock_career_bytes[pos:pos + sz]))
        elif kind in (3, 4):
            sz = 20 if kind == 3 else 12
            mid_tests.append(stock_career_bytes[pos:pos + sz])
        elif kind == 0:
            sz = 12
            if pending_fri is not None:
                raise ValueError(f'career.bin Section 2 unexpected nested kind=0 at entry {idx} @0x{pos:04x}')
            pending_fri = (pos, th)
        elif kind == 1:
            sz = 12
            if pending_fri is None or pending_fri[1] != th:
                raise ValueError(
                    f'career.bin Section 2 mismatched kind=0/1 pair at entry {idx} @0x{pos:04x}'
                )
            gp_pairs.append((pending_fri[0], pos))
            pending_fri = None
        else:
            raise ValueError(f'career.bin Section 2 unknown kind={kind} at entry {idx} @0x{pos:04x}')
        pos += sz

    if pending_fri is not None:
        raise ValueError('career.bin Section 2 ended with unpaired kind=0 GP event')
    if pos != SEC2_END:
        raise ValueError(f'career.bin Section 2 walk ended at 0x{pos:04x} (expected 0x{SEC2_END:04x})')
    test_cnt = struct.unpack_from('>I', stock_career_bytes, pos)[0]
    if test_cnt != SEC2_TEST_TRACKS_COUNT:
        raise ValueError(f'career.bin Section 2 test-track count mismatch: {test_cnt}')
    if len(gp_pairs) != 18:
        raise ValueError(f'career.bin Section 2 expected 18 GP pairs, got {len(gp_pairs)}')
    return trials, gp_pairs, mid_tests


def _build_sec3_track_history(
    stock_career_bytes: bytes,
    new_hashes: list[int],
    ent_rows: list[dict[str, Any]],
    stock_ent_export: dict[str, Any],
) -> bytes:
    """Build Section 3 Track History map (unique sorted track hashes)."""
    c3, z3, f3 = struct.unpack_from('>3I', stock_career_bytes, SEC3_OFFSET)
    if c3 != SEC3_STOCK_COUNT or z3 != 0 or f3 != 5:
        raise ValueError(f'career.bin Section 3 header mismatch: count={c3}, z={z3}, f={f3}')

    stock_hist: dict[int, bytes] = {}
    for i in range(c3):
        off = SEC3_OFFSET + 12 + i * SEC3_REC_SIZE
        raw_rec = stock_career_bytes[off:off + SEC3_REC_SIZE]
        th = struct.unpack_from('>I', raw_rec, 0)[0]
        stock_hist[th] = raw_rec

    bahrain_h = entities.name_hash('Bahrain')
    default_rec = struct.unpack('>5I3f', stock_hist[bahrain_h])

    rows_by_hash = {entities.name_hash(r['id']): r for r in ent_rows if r.get('id')}
    driver_hashes = {
        r['id']: entities.name_hash(r['id'])
        for r in (stock_ent_export or {}).get('drivers', [])
        if r.get('id')
    }
    team_hashes = {
        r['id']: entities.name_hash(r['id'])
        for r in (stock_ent_export or {}).get('teams', [])
        if r.get('id')
    }

    entries: list[bytes] = []
    for th in sorted(set(new_hashes)):
        if th in stock_hist:
            entries.append(stock_hist[th])
        else:
            entries.append(_build_track_history_entry(th, rows_by_hash.get(th), default_rec, driver_hashes, team_hashes))
    return struct.pack('>3I', len(entries), 0, 5) + b''.join(entries)


def patch_career_bin(
    stock_career_bytes: bytes,
    cal: list[str],
    ent_rows: list[dict[str, Any]],
    stock_ent_export: dict[str, Any],
) -> bytes:
    """Rebuild stock career.bin for the given 1..24-round Career Mode calendar.

    - When cal == STOCK_CALENDAR, returns stock_career_bytes byte-for-byte identically.
    - When len(cal) == 18 (reordered / substituted), preserves stock 2006 dates verbatim.
    - When len(cal) != 18 (1..17 or 19..24), rebuilds Sections 1, 2, and 3 with valid
      non-overlapping Fri(Thu for Monaco)/Sun GP weekends, evenly spaced mid-season
      Wed tests, and updated finale / end-of-season / end-of-career dates.
    """
    n = len(cal)
    if not (MIN_ROUNDS <= n <= MAX_ROUNDS):
        raise ValueError(f'calendar must have {MIN_ROUNDS}..{MAX_ROUNDS} rounds, got {n}')
    if len(stock_career_bytes) != CAREER_BIN_SIZE:
        raise ValueError(f'unexpected career.bin size: {len(stock_career_bytes)} (expected {CAREER_BIN_SIZE})')
    if list(cal) == STOCK_CALENDAR:
        return bytes(stock_career_bytes)

    new_hashes = [entities.name_hash(tid) for tid in cal]
    cnt1 = struct.unpack_from('>I', stock_career_bytes, SEC1_OFFSET)[0]
    if cnt1 != SEC1_COUNT:
        raise ValueError(f'career.bin Section 1 count mismatch: {cnt1} (expected {SEC1_COUNT})')

    trials, gp_pairs, mid_tests = _parse_stock_sec2(stock_career_bytes)
    sec3_bytes = _build_sec3_track_history(stock_career_bytes, new_hashes, ent_rows, stock_ent_export)

    # Fast exact path for 18-round calendars: keep exact stock dates & mid-season tests
    if n == 18:
        buf = bytearray(stock_career_bytes)
        for i in range(18):
            off = SEC1_GP_START + i * SEC1_GP_STRIDE
            ev_type, _date, sub, flag, _old_h = struct.unpack_from('>5I', buf, off)
            if ev_type != 0 or sub != 3 or flag != 1:
                raise ValueError(
                    f'career.bin Section 1 entry {i} @0x{off:04x} unexpected header '
                    f'(type={ev_type}, sub={sub}, flag={flag})'
                )
            struct.pack_into('>I', buf, off + 16, new_hashes[i])

        finale_off = SEC1_TAIL_START + SEC1_FINALE_HASH_REL
        old_finale = struct.unpack_from('>I', buf, finale_off)[0]
        if old_finale != entities.name_hash('Interlagos'):
            raise ValueError(
                f'career.bin finale hash @0x{finale_off:04x} mismatch: '
                f'0x{old_finale:08x} (expected Interlagos)'
            )
        struct.pack_into('>I', buf, finale_off, new_hashes[17])

        for gp_idx, (fri_pos, sun_pos) in enumerate(gp_pairs):
            struct.pack_into('>I', buf, fri_pos + 8, new_hashes[gp_idx])
            struct.pack_into('>I', buf, sun_pos + 8, new_hashes[gp_idx])

        return bytes(buf[:SEC3_OFFSET]) + sec3_bytes + stock_career_bytes[SEC3_TAIL_OFFSET:]

    # Variable-length path (1..17 or 19..24 rounds)
    gp_suns = compute_round_dates(n)
    eos_date = gp_suns[-1] + datetime.timedelta(days=5)      # Friday after final GP
    finale_date = gp_suns[-1] + datetime.timedelta(days=3)   # Wednesday finale awards
    eoc_date = datetime.date(2010, gp_suns[-1].month, gp_suns[-1].day) - datetime.timedelta(days=4)

    header = bytearray(stock_career_bytes[:SEC1_OFFSET])
    struct.pack_into('>I', header, HEADER_END_SEASON_OFF, pack_date(eos_date))

    # --- Section 1: cnt1 = n + 3 ---
    sec1_parts = [struct.pack('>I', n + 3)]
    for i in range(n):
        sec1_parts.append(struct.pack('>5I', 0, pack_date(gp_suns[i]), 3, 1, new_hashes[i]))

    tail = bytearray(stock_career_bytes[SEC1_TAIL_START:SEC1_TAIL_END])
    if struct.unpack_from('>I', tail, SEC1_FINALE_HASH_REL)[0] != entities.name_hash('Interlagos'):
        raise ValueError('career.bin Section 1 tail finale hash mismatch')
    struct.pack_into('>I', tail, SEC1_FINALE_DATE_REL, pack_date(finale_date))
    struct.pack_into('>I', tail, SEC1_FINALE_HASH_REL, new_hashes[-1])
    struct.pack_into('>I', tail, SEC1_EOS_DATE_REL, pack_date(eos_date))
    struct.pack_into('>I', tail, SEC1_EOC_DATE_REL, pack_date(eoc_date))
    sec1_parts.append(bytes(tail))
    sec1_bytes = b''.join(sec1_parts)

    # --- Section 2: trials + n GP (Fri/Thu + Sun) pairs + evenly spaced Wed mid-season tests ---
    sec2_items: list[tuple[datetime.date, bytes]] = list(trials)
    for sun, tid, h in zip(gp_suns, cal, new_hashes):
        prac = sun - datetime.timedelta(days=3 if tid == 'MonteCarlo' else 2)
        sec2_items.append((prac, struct.pack('>3I', pack_date(prac), 0, h)))
        sec2_items.append((sun, struct.pack('>3I', pack_date(sun), 1, h)))

    # Available Wednesdays strictly between R1 Sunday and final GP Sunday
    avail_weds: list[datetime.date] = []
    cur = gp_suns[0] + datetime.timedelta(days=1)
    while cur < gp_suns[-1]:
        if cur.weekday() == 2:
            avail_weds.append(cur)
        cur += datetime.timedelta(days=1)

    num_tests = min(len(mid_tests), len(avail_weds))
    if num_tests > 0:
        if num_tests == 1:
            wed_idxs = [len(avail_weds) // 2]
        else:
            wed_idxs = [round(k * (len(avail_weds) - 1) / (num_tests - 1)) for k in range(num_tests)]
            for k in range(1, num_tests):
                if wed_idxs[k] <= wed_idxs[k - 1]:
                    wed_idxs[k] = wed_idxs[k - 1] + 1
        for k, wi in enumerate(wed_idxs):
            wed = avail_weds[wi]
            rec = bytearray(mid_tests[k])
            struct.pack_into('>I', rec, 0, pack_date(wed))
            sec2_items.append((wed, bytes(rec)))

    sec2_items.sort(key=lambda pair: pair[0])
    for i in range(1, len(sec2_items)):
        if sec2_items[i][0] <= sec2_items[i - 1][0]:
            raise ValueError(
                f'career.bin Section 2 duplicate/out-of-order date: '
                f'{sec2_items[i - 1][0]} vs {sec2_items[i][0]}'
            )
    sec2_bytes = struct.pack('>I', len(sec2_items)) + b''.join(raw for _, raw in sec2_items)

    out = (
        bytes(header)
        + sec1_bytes
        + sec2_bytes
        + stock_career_bytes[SEC2_END:SEC3_OFFSET]
        + sec3_bytes
        + stock_career_bytes[SEC3_TAIL_OFFSET:]
    )
    if len(out) >= CAREER_SAVE_BUF_SIZE - 4096:
        raise ValueError(
            f'rebuilt career.bin too large ({len(out)} B) for {CAREER_SAVE_BUF_SIZE} B Career save buffer'
        )
    return out


def sanitize_calendar_after_remove(pack: Path, removed_slot_id: str) -> bool:
    """Replace any round referencing removed_slot_id with its stock track ID.

    Also cleans up stale built career.bin / calendar.txt when the calendar reverts to stock.
    Returns True if calendar.json was modified.
    """
    pack = Path(pack)
    cal = load_calendar(pack)
    if not cal or removed_slot_id not in cal:
        return False
    updated = [
        STOCK_CALENDAR[i % len(STOCK_CALENDAR)] if tid == removed_slot_id else tid
        for i, tid in enumerate(cal)
    ]
    save_calendar(pack, updated)
    if not is_custom_calendar(updated):
        (pack / CALENDAR_TXT).unlink(missing_ok=True)
        (pack / CAREER_BIN_REL).unlink(missing_ok=True)
    return True
