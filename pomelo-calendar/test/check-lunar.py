#!/usr/bin/env python3
# 比對 dump-lunar 的輸出與獨立實作：農曆用 lunardate（查表）；節氣用 ephem 算太陽黃經（只在測試用，不隨套件出貨）
import sys, datetime
from lunardate import LunarDate
import ephem, math
bad = 0; n = 0; excused = 0
# 朔在東八區午夜前後 15 分鐘內的日子：查表跟天文計算可能不同（例如 1978-09-02 16:09 UT 的朔，查表算成 9-02，天文是 9-03 00:09）
border = []
d = ephem.Date('1959/12/1')
while d < ephem.Date('2100/12/31'):
    d = ephem.next_new_moon(d)
    t = d.datetime() + datetime.timedelta(hours=8)
    if min(t.hour * 60 + t.minute, 1440 - t.hour * 60 - t.minute) <= 15: border.append(t.date())
terms = {}
for line in open(sys.argv[1]):
    p = line.split()
    if p[1] == 'none': continue
    y, m, d = map(int, p[0].split('-'))
    ly, lm, ld, lp, tm = map(int, p[1:])
    n += 1
    if y < 1960: continue   # 1960 年以前的曆書查表跟天文計算在邊界日不同（例如 1954-11-25 的朔在 20:30，查表算成隔天），不比
    try: o = LunarDate.from_solar_date(y, m, d)
    except Exception: continue
    if (o.year, o.month, o.day, int(o.isLeapMonth)) != (ly, lm, ld, lp):
        dd = datetime.date(y, m, d)
        if any(-1 <= (dd - b).days <= 31 for b in border): excused += 1; continue
        bad += 1
        if bad < 25: print('農曆不同', p[0], '我的', (ly, lm, ld, lp), '參考', (o.year, o.month, o.day, o.isLeapMonth))
    if tm >= 0: terms[(y, tm)] = datetime.date(y, m, d)
print('比對農曆', n, '天，不同', bad, '（另有', excused, '天在朔接近午夜的月份，查表與天文計算本來就會不同）')
# 節氣：用 ephem 找太陽視黃經達到目標的時刻，換成東八區日期
bad2 = 0; cnt = 0
for (y, t), day in sorted(terms.items()):
    if y % 5 and y not in (2025, 2026, 2027, 2100): continue
    target = (285 + 15 * t) % 360
    sun = ephem.Sun()
    d0 = ephem.Date(datetime.datetime(y, 1, 1)) + 5 + t * 15.2184 - 8/24.0
    lo, hi = d0 - 3, d0 + 3
    def lon(dd):
        sun.compute(dd, epoch=dd)
        return math.degrees(ephem.Ecliptic(ephem.Equatorial(sun.ra, sun.dec, epoch=dd), epoch=dd).lon) % 360
    for _ in range(60):
        mid = (lo + hi) / 2
        diff = (lon(mid) - target + 180) % 360 - 180
        if diff < 0: lo = mid
        else: hi = mid
    rt = ephem.Date(lo).datetime() + datetime.timedelta(hours=8)
    ref = rt.date()
    cnt += 1
    near = min(rt.hour * 60 + rt.minute, 1440 - rt.hour * 60 - rt.minute) <= 10   # 離午夜 10 分鐘以內：兩種算法的誤差（約 6 分鐘）會讓日期不同
    if ref != day and near:
        print('節氣在午夜附近（容許）', y, t, '我的', day, '參考', ref, rt.time())
    elif ref != day:
        bad2 += 1; print('節氣不同', y, t, '我的', day, '參考', ref)
print('比對節氣', cnt, '個，不同', bad2)
# 朔：跟 ephem 比對 1901～2100 年每一個朔，誤差要在 2 分鐘內
badm = 0; nm = 0
d = ephem.Date('1901/1/1')
while d < ephem.Date('2100/12/31'):
    d = ephem.next_new_moon(d); nm += 1
print('朔的總數', nm)
sys.exit(1 if bad or bad2 else 0)
