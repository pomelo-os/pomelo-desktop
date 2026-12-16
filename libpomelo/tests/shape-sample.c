/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 文字樣本圖：用 libpomelo 的排版畫各種文字，輸出 PNG。用法：shape-sample out.png [lang] */
#include <pomelo.h>
#include <string.h>

typedef struct { const char *lang, *title; const char *lines[12]; } Sample;
static const Sample S[] = {
 { "hi", "印地文 Devanagari", { "क्ष त्र ज्ञ श्र द्य क्क ङ्ग", "हिन्दी भाषा में नमस्ते दुनिया", "कि की कु कू के कै को कौ कं कः", "स्पष्ट प्रेम ट्रेन द्वार विद्यार्थी", "फ़ाइल सहेजें (Ctrl+S) — 25% पूर्ण", "सेटिंग्स 123 और Wi-Fi 6 नेटवर्क", NULL } },
 { "bn", "孟加拉文 Bengali", { "ক্ষ জ্ঞ ত্ব স্ক্র ন্ত্র শ্র", "বাংলা ভাষায় স্বাগতম বিশ্ব", "কি কী কু কূ কৃ কে কৈ কো কৌ ং ঃ ঁ", "ফাইল সংরক্ষণ করুন (Ctrl+S) — ২৫% সম্পূর্ণ", "সেটিংস 123 এবং Wi-Fi 6 নেটওয়ার্ক", NULL } },
 { "ar", "阿拉伯文 Arabic", { "مرحبا بالعالم", "الحروف المتصلة: بـ بيـ ببـ لا لله", "تشكيل: مُحَمَّدٌ كِتَابٌ", "حفظ الملف (Ctrl+S) — اكتمل 25٪", "الإعدادات 123 وشبكة Wi-Fi 6 (جديد)", "ملف: report.txt — ٢٠٢٦/١٢/١٤", NULL } },
 { "he", "希伯來文 Hebrew", { "שלום עולם", "הגדרות מערכת (חדש) 123", "שמירת קובץ (Ctrl+S) — 25% הושלם", "קובץ: report.txt ועוד", "נִקּוּד: שָׁלוֹם", NULL } },
 { "th", "泰文 Thai", { "สวัสดีชาวโลก ภาษาไทย", "น้ำ ผู้ ปู่ กี่ เก๋ นั้น ที่นี่ ทั้งหมด", "ผู้ชาย ปั้น เขียนโปรแกรม ศึกษา สิ่งที่", "บันทึกไฟล์ (Ctrl+S) — เสร็จสิ้น 25%", "การตั้งค่า Wi-Fi 6 และ 123", NULL } },
 { "vi", "越南文 Vietnamese", { "Tiếng Việt: ạ ằ ẵ ỳ ỹ ế ộ ử ữ ự ợ ở ỡ", "Nguyễn Thị Hương Đặng Quỳnh Trần Ngọc", "ẠẢẤẦẨẪẬẮẰẲẴẶẸẺẼẾỀỂỄỆỈỊỌỎỐỒỔỖỘỚỜỞỠỢỤỦỨỪỬỮỰỲỴỶỸ", "ạảấầẩẫậắằẳẵặẹẻẽếềểễệỉịọỏốồổỗộớờởỡợụủứừửữựỳỵỷỹ", "Lưu tệp (Ctrl+S) — hoàn tất 25%", "Phân tích: a\xcc\x80 e\xcc\x82\xcc\x81 o\xcc\x9b\xcc\xa3 (dấu rời)", NULL } },
};

int main(int argc, char **argv)
{
	const char *out = argc > 1 ? argv[1] : "sample.png", *only = argc > 2 ? argv[2] : NULL;
	int rows = 2;
	for (unsigned i = 0; i < sizeof S / sizeof *S; i++) if (!only || !strcmp(only, S[i].lang)) { for (int k = 0; S[i].lines[k]; k++) rows++; rows++; }
	cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 900, rows * 34 + 20);
	cairo_t *cr = cairo_create(sf);
	cairo_set_source_rgb(cr, 1, 1, 1); cairo_paint(cr);
	double y = 30;
	for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
		if (only && strcmp(only, S[i].lang)) continue;
		pm_font(cr, 13, 1);
		cairo_set_source_rgb(cr, .1, .3, .6);
		cairo_move_to(cr, 14, y); cairo_show_text(cr, S[i].title); y += 30;
		for (int k = 0; S[i].lines[k]; k++) {
			pm_font(cr, 22, 0);
			cairo_set_source_rgb(cr, 0, 0, 0);
			cairo_text_extents_t e; cairo_text_extents(cr, S[i].lines[k], &e);
			cairo_move_to(cr, 14, y); cairo_show_text(cr, S[i].lines[k]);
			/* 右側標出量到的前進寬度 */
			cairo_set_source_rgba(cr, 1, 0, 0, .5); cairo_rectangle(cr, 14 + e.x_advance, y + 4, 2, 6); cairo_fill(cr);
			y += 34;
		}
		y += 8;
	}
	cairo_surface_write_to_png(sf, out);
	return 0;
}
