#!/usr/bin/env python3
# RRULE 展開的差異測試：隨機產生規則，同時交給 pomelo 的 cal_expand（rrule-dump）與 python-dateutil，比對每一次的時間。
# 用法：rrule-diff.py rrule-dump [筆數] [種子]
import sys, random, subprocess, datetime as dt
from dateutil import rrule
from zoneinfo import ZoneInfo
exe = sys.argv[1]; N = int(sys.argv[2]) if len(sys.argv) > 2 else 2000; random.seed(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
zones = ['Asia/Taipei', 'America/New_York', 'Europe/Berlin', 'Australia/Sydney', 'UTC']
WD = ['MO', 'TU', 'WE', 'TH', 'FR', 'SA', 'SU']
cases = []
def gen():
    tz = random.choice(zones)
    y = random.randint(2019, 2030); m = random.randint(1, 12); d = random.randint(1, 28)
    h = random.choice([0, 1, 4, 8, 9, 10, 12, 14, 17, 20, 23]); mi = random.choice([0, 15, 30, 45])
    start = dt.datetime(y, m, d, h, mi)
    dur = random.choice([30, 60, 90, 600])
    freq = random.choice(['DAILY', 'WEEKLY', 'MONTHLY', 'YEARLY'])
    parts = ['FREQ=' + freq]
    iv = random.choice([1, 1, 1, 2, 3])
    if iv > 1: parts.append('INTERVAL=%d' % iv)
    kw = {}
    if freq == 'WEEKLY' and random.random() < .7:
        ds = random.sample(range(7), random.randint(1, 4)); parts.append('BYDAY=' + ','.join(WD[i] for i in sorted(ds)))
    if freq == 'MONTHLY':
        r = random.random()
        if r < .35:
            ds = random.sample([1, 5, 10, 15, 28, 31, -1, -2], random.randint(1, 3)); parts.append('BYMONTHDAY=' + ','.join(map(str, ds)))
        elif r < .8:
            nth = random.choice([1, 2, 3, 4, -1, -2]); parts.append('BYDAY=%d%s' % (nth, random.choice(WD)))
        elif r < .9:
            parts.append('BYDAY=MO,TU,WE,TH,FR'); parts.append('BYSETPOS=' + random.choice(['-1', '1', '2']))
    if freq == 'YEARLY':
        r = random.random()
        if r < .3: parts.append('BYMONTH=%d' % random.randint(1, 12)); parts.append('BYDAY=%d%s' % (random.choice([1, 2, -1]), random.choice(WD)))
        elif r < .5: parts.append('BYMONTH=%s' % ','.join(map(str, sorted(random.sample(range(1, 13), 2)))))
    if freq == 'DAILY' and random.random() < .2: parts.append('BYDAY=MO,TU,WE,TH,FR')
    e = random.random()
    if e < .35: parts.append('COUNT=%d' % random.randint(1, 30))
    elif e < .6:
        u = start + dt.timedelta(days=random.randint(5, 900)); parts.append('UNTIL=%04d%02d%02dT235959Z' % (u.year, u.month, u.day))
    rule = ';'.join(parts)
    ex = []
    return tz, start, dur, rule
def expect(tz, start, dur, rule, frm, to):
    z = ZoneInfo(tz)
    rs = rrule.rrulestr(rule.replace('UNTIL=', 'UNTIL=') , dtstart=start.replace(tzinfo=z))
    out = []
    for o in rs:
        if o.replace(tzinfo=None) >= to: break
        if o.replace(tzinfo=None) + dt.timedelta(minutes=dur) > frm or (o.replace(tzinfo=None) >= frm):
            out.append(o.replace(tzinfo=None))
        if len(out) > 400: break
    return out
lines = []; meta = []
for _ in range(N):
    tz, start, dur, rule = gen()
    frm = start + dt.timedelta(days=random.choice([-3, 0, 20, 100, 400, 900]))
    to = frm + dt.timedelta(days=random.choice([14, 40, 120, 400]))
    end = start + dt.timedelta(minutes=dur)
    f = lambda t: t.strftime('%Y-%m-%dT%H:%M')
    lines.append('|'.join([tz, '0', f(start), f(end), rule, '', f(frm), f(to)]))
    meta.append((tz, start, dur, rule, frm, to))
res = subprocess.run([exe], input='\n'.join(lines) + '\n', capture_output=True, text=True).stdout.split('\n')
bad = 0; skipped = 0
for (tz, start, dur, rule, frm, to), got in zip(meta, res):
    z = ZoneInfo(tz)
    # UNTIL 是 UTC 時刻：dateutil 對有時區的 dtstart 要求 UNTIL 也有時區，已經是 Z 結尾；DST 空隙的牆上時間兩邊處理不同，略過
    try: exp = expect(tz, start, dur, rule, frm, to)
    except Exception as e: skipped += 1; continue
    expf = ','.join(o.strftime('%Y-%m-%dT%H:%M') for o in exp)
    # 落在夏令時間空隙（不存在的牆上時間）的情形兩邊處理不同：這種不比
    gap = any(dt.datetime.fromtimestamp(0, z) is None for _ in [])
    def in_gap(o):
        a = o.replace(tzinfo=z); b = a.astimezone(dt.timezone.utc).astimezone(z).replace(tzinfo=None)
        return b != o
    if any(in_gap(o) for o in exp): skipped += 1; continue
    if expf != got:
        bad += 1
        if bad <= 8: print('不同', tz, start, rule, frm, to, '\n  期望', expf[:300], '\n  實際', got[:300])
nonempty = sum(1 for g in res if g)
print('RRULE 差異測試：%d 筆（其中 %d 筆有實際展開出行程），不同 %d，略過 %d' % (N, nonempty, bad, skipped))
sys.exit(1 if bad else 0)
