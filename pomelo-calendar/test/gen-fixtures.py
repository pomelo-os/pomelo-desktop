#!/usr/bin/env python3
# 用 python-icalendar（另一套獨立的實作）產生測試用的 .ics；big.ics 是幾千筆行程的效能測試檔
import sys, datetime as dt, os
from zoneinfo import ZoneInfo
from icalendar import Calendar, Event, Alarm, vRecur
out = sys.argv[1]
cal = Calendar(); cal.add('prodid', '-//test//icalendar//EN'); cal.add('version', '2.0'); cal.add('X-WR-CALNAME', '測試行事曆；含逗號,與分號')
tpe, ny = ZoneInfo('Asia/Taipei'), ZoneInfo('America/New_York')
def ev(uid, summary, start, end, **kw):
    e = Event(); e.add('uid', uid); e.add('summary', summary); e.add('dtstart', start); e.add('dtend', end); e.add('dtstamp', dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
    for k, v in kw.items(): e.add(k, v)
    cal.add_component(e); return e
# 1 一般有時區的行程，中文＋跳脫字元＋很長的描述（會折行）
ev('py-1@test', '週會，討論；專案\\進度', dt.datetime(2026, 11, 14, 15, 0, tzinfo=tpe), dt.datetime(2026, 11, 14, 16, 30, tzinfo=tpe),
   location='會議室 A, 3F', description='第一行\n第二行，含逗號；分號\n' + '很長的中文描述' * 30)
# 2 UTC
ev('py-2@test', 'UTC meeting', dt.datetime(2026, 11, 15, 1, 0, tzinfo=dt.timezone.utc), dt.datetime(2026, 11, 15, 2, 0, tzinfo=dt.timezone.utc))
# 3 全天跨三日
ev('py-3@test', '出差', dt.date(2026, 11, 20), dt.date(2026, 11, 23))
# 4 每週一三五 + 例外 + 紐約時區（跨夏令時間結束 2026-11-01）
e4 = ev('py-4@test', '紐約晨會', dt.datetime(2026, 10, 26, 9, 0, tzinfo=ny), dt.datetime(2026, 10, 26, 9, 30, tzinfo=ny),
        rrule=vRecur({'FREQ': 'WEEKLY', 'BYDAY': ['MO', 'WE', 'FR'], 'COUNT': 9}))
e4.add('exdate', [dt.datetime(2026, 10, 30, 9, 0, tzinfo=ny)])
# 5 修改其中一次
ev('py-4@test', '紐約晨會（改時間）', dt.datetime(2026, 11, 4, 11, 0, tzinfo=ny), dt.datetime(2026, 11, 4, 11, 30, tzinfo=ny), **{'recurrence-id': dt.datetime(2026, 11, 4, 9, 0, tzinfo=ny)})
# 6 每月最後一個週五 + 提醒
e6 = ev('py-6@test', '月會', dt.datetime(2026, 1, 30, 14, 0, tzinfo=tpe), dt.datetime(2026, 1, 30, 15, 0, tzinfo=tpe), rrule=vRecur({'FREQ': 'MONTHLY', 'BYDAY': ['-1FR']}))
for mins in (15, 60 * 24):
    a = Alarm(); a.add('action', 'DISPLAY'); a.add('description', '月會提醒'); a.add('trigger', dt.timedelta(minutes=-mins)); e6.add_component(a)
# 7 浮動時間
ev('py-7@test', '浮動時間午餐', dt.datetime(2026, 11, 16, 12, 0), dt.datetime(2026, 11, 16, 13, 0))
# 8 每年生日（全天）
ev('py-8@test', '生日', dt.date(2000, 3, 5), dt.date(2000, 3, 6), rrule=vRecur({'FREQ': 'YEARLY'}))
open(os.path.join(out, 'icalendar-py.ics'), 'wb').write(cal.to_ical())
# 大檔
big = Calendar(); big.add('prodid', '-//test//big//EN'); big.add('version', '2.0')
base = dt.datetime(2026, 1, 1, 8, 0, tzinfo=tpe)
for i in range(5000):
    e = Event(); e.add('uid', 'big-%d@test' % i); e.add('summary', '事件 %d' % i)
    s = base + dt.timedelta(days=i % 365, hours=i % 9); e.add('dtstart', s); e.add('dtend', s + dt.timedelta(hours=1)); e.add('dtstamp', dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc))
    if i % 50 == 0: e.add('rrule', vRecur({'FREQ': 'WEEKLY', 'COUNT': 20}))
    big.add_component(e)
open(os.path.join(out, 'big.ics'), 'wb').write(big.to_ical())
