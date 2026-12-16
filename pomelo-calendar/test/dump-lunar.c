/* 傾印農曆與節氣，給 test/check-lunar.py 跟獨立的實作比對 */
#include "../cal.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv)
{
	int y0 = argc > 1 ? atoi(argv[1]) : 1901, y1 = argc > 2 ? atoi(argv[2]) : 2100;
	for (int d = cal_days_from_civil(y0, 1, 1); d <= cal_days_from_civil(y1, 12, 31); d++) {
		CalLunar l; int y, m, dd;
		cal_civil_from_days(d, &y, &m, &dd);
		if (!cal_lunar_from_days(d, &l)) { printf("%04d-%02d-%02d none\n", y, m, dd); continue; }
		printf("%04d-%02d-%02d %d %d %d %d %d\n", y, m, dd, l.y, l.m, l.d, l.leap, cal_solar_term(d));
	}
	return 0;
}
