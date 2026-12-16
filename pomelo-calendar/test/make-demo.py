#!/usr/bin/env python3
# 產生截圖與手動測試用的範例行事曆（個人、工作、家庭）放到指定資料夾。日期以「今天」為基準。
import sys, os, datetime as dt
out = sys.argv[1]
os.makedirs(out, exist_ok=True)
today = dt.date.today()
def d(off, h=None, m=0):
    x = today + dt.timedelta(days=off)
    return x.strftime('%Y%m%d') + ('T%02d%02d00' % (h, m) if h is not None else '')
n = [0]
def ev(summary, start_off, sh=None, sm=0, eh=None, em=0, end_off=None, loc=None, rrule=None, alarm=None, desc=None, ex=None):
    n[0] += 1
    L = ['BEGIN:VEVENT', 'UID:demo-%d@pomelo' % n[0], 'DTSTAMP:20260101T000000Z']
    if sh is None:
        L += ['DTSTART;VALUE=DATE:' + d(start_off), 'DTEND;VALUE=DATE:' + d((end_off if end_off is not None else start_off) + 1)]
    else:
        L += ['DTSTART;TZID=Asia/Taipei:' + d(start_off, sh, sm), 'DTEND;TZID=Asia/Taipei:' + d(end_off if end_off is not None else start_off, eh, em)]
    L.append('SUMMARY:' + summary)
    if loc: L.append('LOCATION:' + loc)
    if desc: L.append('DESCRIPTION:' + desc)
    if rrule: L.append('RRULE:' + rrule)
    if ex: L.append('EXDATE;TZID=Asia/Taipei:' + ex)
    if alarm is not None:
        L += ['BEGIN:VALARM', 'ACTION:DISPLAY', 'DESCRIPTION:提醒', 'TRIGGER:-PT%dM' % alarm, 'END:VALARM']
    L.append('END:VEVENT')
    return '\r\n'.join(L)
def cal(name, color, events):
    return '\r\n'.join(['BEGIN:VCALENDAR', 'VERSION:2.0', 'PRODID:-//Pomelo//demo//ZH', 'X-WR-CALNAME:' + name, 'X-POMELO-COLOR:' + color] + events + ['END:VCALENDAR']) + '\r\n'
wd = today.weekday()   # 週一 = 0
mon = -wd
personal = [
    ev('牙醫回診', 1, 10, 0, 11, 0, loc='民生牙醫診所', alarm=60),
    ev('跟小美吃午餐', 0, 12, 0, 13, 30, loc='信義區 · 鼎泰豐', alarm=30),
    ev('健身房', mon + 1, 19, 0, 20, 30, rrule='FREQ=WEEKLY;BYDAY=TU,TH', alarm=15),
    ev('讀書會', 3, 14, 0, 16, 0, loc='誠品書店', desc='本月選書：《時間的形狀》'),
    ev('台中旅行', 8, end_off=10, rrule=None),
    ev('阿嬤生日', 5),
    ev('剪頭髮', 6, 11, 0, 12, 0),
    ev('瑜珈課', mon + 5, 9, 30, 10, 30, rrule='FREQ=WEEKLY', alarm=10),
]
work = [
    ev('週會', mon, 10, 0, 11, 0, rrule='FREQ=WEEKLY;BYDAY=MO', loc='會議室 A', alarm=10),
    ev('產品設計評審', 0, 14, 0, 15, 30, loc='會議室 B', alarm=15),
    ev('1:1 與主管', 0, 15, 0, 16, 0, alarm=10),
    ev('客戶簡報', 2, 9, 30, 11, 30, loc='客戶公司 · 12 樓', alarm=60, desc='帶投影片與樣品'),
    ev('程式碼審查', 2, 10, 30, 12, 0),
    ev('專案截止日', 4, rrule=None),
    ev('團隊午餐', 4, 12, 0, 13, 0, loc='公司附近'),
    ev('季度規劃', 7, 13, 30, 17, 0, loc='大會議室'),
    ev('站立會議', mon, 9, 15, 9, 30, rrule='FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR;COUNT=40'),
    ev('出差：高雄', 14, end_off=16),
]
family = [
    ev('家長會', 3, 18, 30, 20, 0, loc='國小禮堂', alarm=60),
    ev('倒垃圾', mon, 20, 0, 20, 15, rrule='FREQ=WEEKLY;BYDAY=MO,WE,FR'),
    ev('小孩游泳課', 1, 9, 0, 10, 0, rrule='FREQ=WEEKLY;BYDAY=SA'),
    ev('全家聚餐', 8, 18, 0, 20, 30, loc='外婆家'),
]
open(os.path.join(out, 'personal.ics'), 'w').write(cal('個人', '#3B82F6', personal))
open(os.path.join(out, 'work.ics'), 'w').write(cal('工作', '#10B981', work))
open(os.path.join(out, 'family.ics'), 'w').write(cal('家庭', '#F59E0B', family))
