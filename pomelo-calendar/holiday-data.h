/* SPDX-License-Identifier: CC0-1.0 */
#ifndef HOLIDAY_DATA_H
#define HOLIDAY_DATA_H
typedef struct { int ymd, kind; const char *name; } CalHolidayRow;
extern const CalHolidayRow cal_holiday_rows[];
extern const int cal_holiday_nrows;
#endif
