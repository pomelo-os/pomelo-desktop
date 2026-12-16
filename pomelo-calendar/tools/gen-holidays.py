#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""產生 holiday-data.c：輸入是整理成 JSON 的「中華民國政府行政機關辦公日曆表」
（政府資料開放平臺 https://data.gov.tw/dataset/14718 ，政府資料開放授權條款－第1版），
每年一個檔 <年>.json，欄位 date／isHoliday／description。
用法：gen-holidays.py 資料夾 > holiday-data.c"""
import json, datetime, sys
d0 = sys.argv[1]
rows = []
for y in range(2017, 2028):
    try: data = json.load(open(f'{d0}/tw{y}.json'))
    except Exception: continue
    for x in data:
        wd = datetime.datetime.strptime(x['date'], '%Y%m%d').weekday()
        desc, off = x['description'], x['isHoliday']
        if off and desc: rows.append((x['date'], 2 if desc == '補假' else 1, desc))
        elif not off and wd >= 5: rows.append((x['date'], 3, desc or '補行上班'))
print('''/* SPDX-License-Identifier: CC0-1.0 */
/* holiday-data.c — 中華民國政府行政機關辦公日曆表（2017～2027 年）。
 * 資料來源：行政院人事行政總處「中華民國政府行政機關辦公日曆表」，政府資料開放平臺 https://data.gov.tw/dataset/14718 ，
 * 授權：政府資料開放授權條款－第1版（Open Government Data License v1.0，可自由使用、散布、改作，含商業使用，須標示來源）。
 * 由 tools/gen-holidays.py 轉出（只留平日放假、補假與補行上班的日期）。
 * kind：1 = 放假（有名稱）、2 = 補假、3 = 補行上班（星期六、日要上班）。 */
#include "holiday-data.h"
const CalHolidayRow cal_holiday_rows[] = {''')
for d, k, n in rows: print('\t{ %s, %d, "%s" },' % (d, k, n))
print('};\nconst int cal_holiday_nrows = %d;' % len(rows))
