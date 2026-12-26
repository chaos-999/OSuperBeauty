#!/usr/bin/env python3
"""Recompute the full contest score from the RV/LA serial logs.

Usage:
    python3 partial_score.py <os_serial_out_rv.txt> <os_serial_out_la.txt>

Performance groups are scored with the judge-icount scripts.  Non-performance
groups (basic, busybox, libctest, lua) use the same judge scripts, so missed or
failed cases are deducted from the real fixed score.  LTP is reported both as
raw TPASS score and as the official per-libc converted score:

    min(500, 500 * log10(1 + 9 * min(raw, 10000) / 10000))

where `raw` is the sum of the RV and LA LTP raw scores for one libc (musl or
glibc).
"""
import os
import re
import sys
import json
import math
import subprocess

JUDGE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'judge-icount')
FAMS = ['lmbench', 'libcbench', 'iozone', 'iperf', 'netperf', 'cyclictest']
PERF_GROUPS = [
    'lmbench-glibc', 'lmbench-musl',
    'libcbench-glibc', 'libcbench-musl',
    'iozone-glibc', 'iozone-musl',
    'iperf-glibc', 'iperf-musl',
    'netperf-glibc', 'netperf-musl',
    'cyclictest-glibc', 'cyclictest-musl',
]
FIXED_GROUPS = {
    'basic': ['basic-glibc', 'basic-musl'],
    'busybox': ['busybox-glibc', 'busybox-musl'],
    'libctest': ['libctest-glibc', 'libctest-musl'],
    'lua': ['lua-glibc', 'lua-musl'],
}
LTP_GROUPS = ['ltp-glibc', 'ltp-musl']


def parse_serial(path):
    s = open(path, errors='ignore').read().replace('\x00', '')
    groups = {}
    # find each START ... END pair (non-greedy), allow duplicate end lines
    for m in re.finditer(
        r'#### OS COMP TEST GROUP START ([a-zA-Z0-9-]+) ####(.*?)'
        r'#### OS COMP TEST GROUP END \1 ####', s, re.S):
        name = m.group(1)
        body = m.group(2)
        groups.setdefault(name, []).append(body)
    return groups


def _run_judge(group, body):
    """Run judge_<group>.py on one group body; return summed score or None."""
    j = os.path.join(JUDGE, 'judge_' + group + '.py')
    p = subprocess.run(['python3', j], input=body, text=True,
                       capture_output=True, timeout=30)
    out = p.stdout.strip().splitlines()
    arr = json.loads(out[-1])
    return sum(float(x.get('score', 0)) for x in arr), len(arr)


def _score_group(groups, arch, group):
    bodies = groups.get(group, [])
    if not bodies:
        return None
    # concatenate if multiple (should be one)
    body = '\n'.join(bodies)
    try:
        score, _ = _run_judge(group, body)
        return score
    except Exception as e:
        print('ERR', group, arch, str(e)[:80], file=sys.stderr)
        return None


def score_arch(groups, arch):
    fams = {f: 0.0 for f in FAMS}
    counts = {f: 0 for f in FAMS}
    for g in PERF_GROUPS:
        bodies = groups.get(g, [])
        if not bodies:
            continue
        # concatenate if multiple (should be one)
        body = '\n'.join(bodies)
        try:
            s, _ = _run_judge(g, body)
            fam = g.split('-')[0]
            fams[fam] += s
            counts[fam] += 1
        except Exception as e:
            print('ERR', g, arch, str(e)[:80], file=sys.stderr)
    return fams, counts


def ltp_convert(raw):
    raw = max(0.0, min(float(raw), 10000.0))
    return min(500.0, 500.0 * math.log10(1 + 9 * raw / 10000.0))


def score_fixed_arch(groups, arch):
    """Score non-performance groups for one arch (detail per group)."""
    detail = {}
    for cat, glist in FIXED_GROUPS.items():
        detail[cat] = {}
        for g in glist:
            s = _score_group(groups, arch, g)
            if s is not None:
                detail[cat][g] = s
    return detail


def compute_score(rv, la):
    frv, crv = score_arch(rv, 'rv')
    fla, cla = score_arch(la, 'la')
    perf_fams = {f: frv[f] + fla[f] for f in FAMS}
    perf_total = sum(perf_fams.values())

    fixed_rv = score_fixed_arch(rv, 'rv')
    fixed_la = score_fixed_arch(la, 'la')
    fixed = {}
    fixed_detail = {}
    for cat in FIXED_GROUPS:
        total = 0.0
        fixed_detail[cat] = {}
        for g in FIXED_GROUPS[cat]:
            sr = fixed_rv.get(cat, {}).get(g)
            sl = fixed_la.get(cat, {}).get(g)
            per_arch = {}
            if sr is not None:
                per_arch['rv'] = sr
                total += sr
            if sl is not None:
                per_arch['la'] = sl
                total += sl
            fixed_detail[cat][g] = per_arch
        fixed[cat] = total

    ltp_raw = {}
    ltp_score = {}
    for g in LTP_GROUPS:
        sr = _score_group(rv, 'rv', g)
        sl = _score_group(la, 'la', g)
        if sr is None and sl is None:
            continue
        raw = (sr or 0.0) + (sl or 0.0)
        ltp_raw[g] = {'rv': sr, 'la': sl, 'total': raw}
        ltp_score[g] = ltp_convert(raw)

    ltp_raw_total = sum(v['total'] for v in ltp_raw.values())
    ltp_total = sum(ltp_score.values())
    fixed_total = sum(fixed.values()) + ltp_total
    total = perf_total + fixed_total
    return {
        'perf_fams': perf_fams,
        'perf_fams_rv': frv,
        'perf_fams_la': fla,
        'perf_counts': (crv, cla),
        'perf_total': perf_total,
        'fixed': fixed,
        'fixed_detail': fixed_detail,
        'ltp_raw': ltp_raw,
        'ltp_raw_total': ltp_raw_total,
        'ltp_score': ltp_score,
        'ltp_total': ltp_total,
        'fixed_total': fixed_total,
        'total': total,
    }


def main():
    if len(sys.argv) != 3:
        print('usage: python3 partial_score.py <rv_serial> <la_serial>',
              file=sys.stderr)
        sys.exit(2)
    rv = parse_serial(sys.argv[1])
    la = parse_serial(sys.argv[2])
    res = compute_score(rv, la)

    print('FAMILY  rv      la      sum   groups')
    for f in FAMS:
        frv = res['perf_fams_rv'][f]
        fla = res['perf_fams_la'][f]
        print(f'{f:10s} {frv:7.2f} {fla:7.2f} {frv + fla:7.2f}  '
              f'{res["perf_counts"][0][f]}+{res["perf_counts"][1][f]}')
    print(f'PERF_TOTAL {res["perf_total"]:.4f}')

    print('\nFIXED_DETAIL (rv + la):')
    for cat in ('basic', 'busybox', 'libctest', 'lua'):
        parts = []
        for g in FIXED_GROUPS[cat]:
            pa = res['fixed_detail'][cat][g]
            if pa:
                detail = '+'.join(f'{a}={v:g}' for a, v in pa.items())
                parts.append(f'{g}[{detail}]')
        print(f'  {cat:9s} {res["fixed"][cat]:8.2f}  ' + ' '.join(parts))

    print(f'\nLTP_RAW   {res["ltp_raw_total"]:g}')
    for g in LTP_GROUPS:
        if g in res['ltp_raw']:
            v = res['ltp_raw'][g]
            rv_s = '-' if v['rv'] is None else f'{v["rv"]:g}'
            la_s = '-' if v['la'] is None else f'{v["la"]:g}'
            print(f'  {g:10s} rv={rv_s} la={la_s} total={v["total"]:g} '
                  f'converted={res["ltp_score"][g]:.4f}')
    print(f'LTP       {res["ltp_total"]:.4f}')
    print(f'ACTUAL_FIXED {res["fixed_total"]:.4f}')
    print(f'PERF      {res["perf_total"]:.4f}')
    print(f'TOTAL     {res["total"]:.4f}')


if __name__ == '__main__':
    main()
