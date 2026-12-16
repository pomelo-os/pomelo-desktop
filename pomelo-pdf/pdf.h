/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pdf.h — Pomelo 自己寫的 PDF 核心：物件、解壓縮、加密、字型、繪製、文字
 *
 * 一個 Pdf 只給一個執行緒用（主執行緒與繪製執行緒各開一個，共用同一份唯讀的檔案內容）。
 * 從檔案讀出來的物件放在文件的記憶體池（arena）裡，文件關掉時一起釋放；不用一個一個 free。
 */
#ifndef POMELO_PDF_H
#define POMELO_PDF_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <cairo/cairo.h>

/* ---- 記憶體池 ------------------------------------------------------- */

typedef struct PdfBlock PdfBlock;
typedef struct { PdfBlock *head; size_t used; } PdfArena;
void *pa_alloc(PdfArena *a, size_t n);          /* 清成 0 */
char *pa_strndup(PdfArena *a, const char *s, size_t n);
void pa_free(PdfArena *a);

/* ---- 物件 ------------------------------------------------------------ */

enum { PO_NULL, PO_BOOL, PO_INT, PO_REAL, PO_NAME, PO_STR, PO_ARRAY, PO_DICT, PO_REF, PO_STREAM, PO_OP, PO_EOF, PO_ERR };

typedef struct PObj PObj;
typedef struct { const char *k; PObj *v; } PKV;
struct PObj {
	unsigned char t;
	union {
		int b;
		long long i;
		double r;
		struct { char *s; int n; } s;                         /* 名稱（沒有 /，結尾有 \0）、字串（位元組）、運算子 */
		struct { PObj **v; int n, cap; } a;
		struct { PKV *kv; int n, cap; } d;
		struct { int num, gen; } ref;
		struct { PObj *dict; size_t off, len; int num, gen; const unsigned char *mem; } stm;   /* 資料在檔案的位置 */
	} u;
};

extern PObj pdf_null;   /* 找不到時回傳它，不用到處檢查 NULL */

/* ---- 文件 ------------------------------------------------------------ */

typedef struct { long long off; int gen; int stm; int idx; char type; } PdfXref;   /* type：0 空、1 一般、2 在物件串流裡 */
typedef struct {
	PObj *dict, *res;                /* 頁面字典、資源（含繼承的） */
	int num;                         /* 頁面字典的物件編號（0 = 直接物件，很少見） */
	double media[4], crop[4];        /* 左下右上 */
	int rotate;                      /* 0、90、180、270 */
} PdfPage;
typedef struct PdfCrypt PdfCrypt;
typedef struct PdfFonts PdfFonts;

typedef struct {   /* 共用的檔案內容（主執行緒與繪製執行緒各開一個 Pdf） */
	unsigned char *data;
	size_t len;
	int refs;
} PdfData;

typedef struct Pdf {
	PdfData *file;
	const unsigned char *data;
	size_t len;
	PdfArena ar;
	PdfXref *xref;
	int nxref;
	PObj **cache;                    /* 已讀的間接物件 */
	unsigned char *busy;             /* 正在讀（擋住循環參照） */
	PObj *trailer, *root, *info;
	PdfPage *pages;
	int npages;
	PdfCrypt *crypt;
	int need_password;               /* 有開啟密碼，要先 pdf_password() */
	int repaired;                    /* 交叉參照表壞了，掃描整個檔案重建 */
	int perms;                       /* 加密檔的權限（P）；沒加密 = -1 */
	int owner;                       /* 用擁有者密碼開的（不受權限限制） */
	long long startxref;             /* 最後一段交叉參照表的位置（附加更新的 /Prev） */
	int xref_stream;                 /* 最後一段是 xref stream（附加更新也用 stream） */
	PdfFonts *fonts;                 /* 字型快取（pdf-font.c） */
	void *ocg;                       /* 選擇性內容（圖層）狀態（pdf-render.c） */
	void *objstm;                    /* 解開過的物件串流（pdf-obj.c） */
	char err[256];
} Pdf;

PdfData *pdf_data_load(const char *path, char *err, size_t en);
PdfData *pdf_data_mem(unsigned char *buf, size_t len);   /* 接手 buf（malloc 來的） */
void pdf_data_unref(PdfData *d);
Pdf *pdf_open(PdfData *d, char *err, size_t en);    /* 會增加 d 的參考數 */
void pdf_close(Pdf *p);
int pdf_password(Pdf *p, const char *pw);           /* 只檢查密碼：1 = 對了（使用者或擁有者密碼） */
int pdf_unlock(Pdf *p, const char *pw);             /* 檢查密碼並讀頁面；need_password 的文件要先呼叫它 */

/* 解析器（給內容串流用） */
typedef struct { const unsigned char *p, *end, *start; Pdf *doc; PdfArena *ar; int num, gen; } PdfLex;   /* num < 0：內容串流（沒有「n g R」參照） */
PObj *pdf_parse_obj(PdfLex *lx, int depth);   /* 讀一個物件（內容串流裡的運算子回傳 PO_OP） */
int pdf_inline_image(Pdf *p, PdfLex *lx, PObj **dict, const unsigned char **data, size_t *len);   /* BI 之後：字典、資料，lx 停在 EI 後 */
void pdf_skip_ws(PdfLex *lx);

/* 存取 */
PObj *pdf_resolve(Pdf *p, PObj *o);                 /* 把參照換成物件（找不到回傳 pdf_null） */
PObj *pdf_load(Pdf *p, int num);
PObj *pdf_dict_raw(PObj *d, const char *key);       /* 不解參照 */
PObj *pdf_get(Pdf *p, PObj *d, const char *key);    /* 解參照；d 可以是 stream */
PObj *pdf_get2(Pdf *p, PObj *d, const char *key, const char *alt);   /* 例如 /BitsPerComponent 或 /BPC */
PObj *pdf_at(Pdf *p, PObj *a, int i);               /* 陣列第 i 個（解參照） */
int pdf_len(PObj *a);                               /* 陣列長度（不是陣列 0） */
double pdf_num(PObj *o, double def);
long long pdf_int(PObj *o, long long def);
const char *pdf_name(PObj *o);                      /* 不是名稱回傳 NULL */
int pdf_is_name(PObj *o, const char *n);
int pdf_bool(PObj *o, int def);
PObj *pdf_dict_of(PObj *o);                         /* stream 的字典或字典本身，其他 NULL */
int pdf_rect(Pdf *p, PObj *o, double r[4]);         /* 讀 [x1 y1 x2 y2]，正規化成左下右上 */
int pdf_matrix(Pdf *p, PObj *o, double m[6]);

/* 串流內容：解開所有壓縮（stop_at_image = 1 時，遇到 DCT／JPX／JBIG2／CCITT 就停，名稱與參數放在 filter／parms） */
unsigned char *pdf_stream(Pdf *p, PObj *stm, size_t *len);
unsigned char *pdf_stream_img(Pdf *p, PObj *stm, size_t *len, const char **filter, PObj **parms);
unsigned char *pdf_decode_filter(Pdf *p, const char *name, PObj *parms, const unsigned char *in, size_t n, size_t *outn);
unsigned char *pdf_contents(Pdf *p, PObj *page, size_t *len);   /* 頁面的 /Contents（陣列就接起來） */
unsigned char *pdf_stream_raw(Pdf *p, PObj *stm, size_t *len);  /* 只解密、不解壓縮（複製到別的檔案用） */
int pdf_allowed(Pdf *p, int bit);                   /* 權限位元（4 列印、8 修改、16 拷貝、32 註解、1024 組合頁面）；沒加密或擁有者 = 1 */

/* 文字字串（大綱、資訊）轉 UTF-8；呼叫者 free */
char *pdf_text_utf8(PObj *s);
/* 產生新物件（放在 ar） */
PObj *pdf_new(PdfArena *ar, int type);
PObj *pdf_new_num(PdfArena *ar, double v);
PObj *pdf_new_name(PdfArena *ar, const char *n);
void pdf_array_push(PdfArena *ar, PObj *a, PObj *v);
void pdf_dict_put(PdfArena *ar, PObj *d, const char *k, PObj *v);

/* ---- 寫檔（pdf-write.c） ------------------------------------------------ */

typedef struct { unsigned char *b; size_t n, cap; int err; } PdfBuf;   /* 會長大的緩衝區；b 結尾一定有 \0 */
void pb_put(PdfBuf *b, const void *s, size_t n);
void pb_puts(PdfBuf *b, const char *s);
void pb_printf(PdfBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void pb_num(PdfBuf *b, double v);                   /* 數字（不用科學記號） */
void pb_free(PdfBuf *b);
unsigned char *pdf_deflate(const unsigned char *in, size_t n, size_t *outn);
void pdf_write_obj(PdfBuf *b, PObj *o);             /* 直接物件（不加密） */

PObj *pdf_ref(PdfArena *ar, int num);
PObj *pdf_new_str(PdfArena *ar, const void *s, int n);
PObj *pdf_new_text(PdfArena *ar, const char *utf8); /* 文字字串：ASCII 以外用 UTF-16BE */
PObj *pdf_new_date(PdfArena *ar, time_t t);         /* D:YYYYMMDDHHmmSS+08'00' */
PObj *pdf_new_nums(PdfArena *ar, const double *v, int n);
PObj *pdf_copy(PdfArena *ar, PObj *o);              /* 複製字典／陣列（葉子共用） */
void pdf_dict_del(PObj *d, const char *k);

/* 附加更新：在 p 上面改，存檔時只把改過、新增的物件接在後面 */
typedef struct PdfEdit PdfEdit;
PdfEdit *pdf_edit_new(Pdf *p);
PdfArena *pdf_edit_arena(PdfEdit *e);
Pdf *pdf_edit_doc(PdfEdit *e);
PObj *pdf_edit_obj(PdfEdit *e, int num);            /* 物件 num 可以改的複本 */
PObj *pdf_edit_page(PdfEdit *e, int page);          /* 第 page 頁的頁面字典（可以改）；NULL = 不行 */
int pdf_edit_add(PdfEdit *e, PObj *o);              /* 新的間接物件 → 編號 */
int pdf_edit_stream(PdfEdit *e, PObj *dict, const void *data, size_t n, int compress);   /* 新的串流（compress：用 Flate 壓） */
void pdf_edit_set_stream(PdfEdit *e, int num, PObj *dict, const void *data, size_t n, int compress);
int pdf_edit_count(PdfEdit *e);
unsigned char *pdf_edit_save(PdfEdit *e, size_t *len, char *err, size_t en);   /* 原檔＋附加更新（malloc） */
void pdf_edit_free(PdfEdit *e);

/* 重新組合：挑頁面組成新的檔案 */
typedef struct { Pdf *src; int page, rotate; double w, h; } PdfPick;   /* src = NULL：w × h 的空白頁；rotate：再轉幾度 */
typedef struct {
	Pdf *base;                       /* 書籤、名稱、表單、圖層、文件資訊、加密沿用這份；NULL = 全新的文件 */
	Pdf *const *srcs;                /* 合併（base = NULL）：每個來源一個書籤 */
	const char *const *titles;
	int nsrcs;
} PdfComposeOpts;
unsigned char *pdf_compose(const PdfPick *pk, int n, const PdfComposeOpts *o, size_t *len, char *err, size_t en);

/* ---- 改文件：頁碼、註解、簽名（pdf-edit.c） ------------------------------- */

/* 向量字：字形外框直接寫成路徑（不嵌入字型，什麼字都能寫，但不能選取） */
typedef struct PdfVFont PdfVFont;
PdfVFont *pdf_vfont_open(const char *family, int bold);   /* NULL = 預設的無襯線字（中日韓都有） */
double pdf_vfont_width(PdfVFont *f, const char *utf8, double size);
void pdf_vfont_path(PdfVFont *f, PdfBuf *b, const char *utf8, double x, double y, double size);   /* 只有路徑，呼叫者接著 f */
void pdf_vfont_close(PdfVFont *f);
/* 「看起來的」座標（頁面轉正、左下 (0,0)）→ 頁面座標的矩陣；w、h = 看起來的寬高 */
void pdf_page_visual(Pdf *p, int page, double m[6], double *w, double *h);

typedef struct {
	const char *fmt;                 /* {n} = 頁碼、{N} = 最後一個號碼；NULL = 「{n}」 */
	int pos;                         /* 0 下中、1 下左、2 下右、3 上中、4 上左、5 上右 */
	int mirror;                      /* 偶數頁左右對調（雙面） */
	double size, margin;             /* 字的大小、離邊緣（點） */
	int from, to;                    /* 頁面範圍（從 0 起，含；-1 = 到最後） */
	int start;                       /* 第一頁是幾號 */
	double rgb[3];
	const char *font;
} PdfNumberOpts;
int pdf_stamp_numbers(PdfEdit *e, const PdfNumberOpts *o, char *err, size_t en);

enum { PA_HIGHLIGHT, PA_UNDERLINE, PA_STRIKEOUT, PA_NOTE, PA_FREETEXT, PA_INK, PA_SQUARE, PA_CIRCLE, PA_LINE, PA_ARROW,
       PA_SIGN_INK, PA_SIGN_IMAGE };
typedef struct {
	int type;
	double rect[4];                  /* 方框、橢圓：外框；便利貼、文字方塊：左上角；簽名：放的位置（看起來的座標） */
	double line[4];                  /* 直線、箭頭：起點、終點 */
	const double *quads;             /* 螢光筆、底線、刪除線：QuadPoints（每塊 8 個數字：左上、右上、左下、右下） */
	int nquads;
	const double *const *ink;        /* 畫筆：頁面座標；手寫簽名：0～1 的比例（簽名板） */
	const int *nink;
	int nstrokes;
	double rgb[3], width, opacity, font_size;
	const char *text, *author;
	cairo_surface_t *image;          /* 簽名圖片（ARGB32） */
	int replace;                     /* 取代 /Annots 的第 replace-1 個（0 = 加在最後） */
} PdfAnnotSpec;
int pdf_annot_add(PdfEdit *e, int page, const PdfAnnotSpec *s, char *err, size_t en);   /* 回傳物件編號，失敗 -1 */
int pdf_edit_image(PdfEdit *e, cairo_surface_t *img);                  /* ARGB32 → 影像 XObject（含 SMask）；回傳編號 */
void pdf_path_smooth(PdfBuf *b, const double *v, int n, const double *m);   /* 經過各點的平滑曲線（m 換座標） */

typedef struct { int index; char subtype[24]; double rect[4]; char *contents, *author; int signature, locked; } PdfAnnotInfo;
int pdf_annot_list(Pdf *p, int page, PdfAnnotInfo **out);   /* 可以編輯的註解（不含連結、表單欄位） */
void pdf_annot_list_free(PdfAnnotInfo *a, int n);
int pdf_annot_delete(PdfEdit *e, int page, int index);       /* index = 在 /Annots 裡的位置 */
int pdf_annot_set_rect(PdfEdit *e, int page, int index, const double r[4]);
int pdf_annot_set_contents(PdfEdit *e, int page, int index, const char *text);

/* ---- 填表單（pdf-form.c） ---------------------------------------------------- */

enum { PFF_TEXT, PFF_CHECK, PFF_RADIO, PFF_COMBO, PFF_LIST };
typedef struct {
	int page, type;
	int widget, field;               /* widget 與欄位的物件編號（同一個也可以；0 = 直接物件，不能改） */
	int readonly, multiline, password, comb, editable, notoggleoff, maxlen;
	int align;                       /* 0 靠左、1 置中、2 靠右 */
	int checked;                     /* 勾選框、圓形按鈕：這個 widget 是 on */
	double rect[4];                  /* 頁面座標 */
	double font_size, rgb[3];        /* /DA 的字級（0 = 自動）與顏色 */
	char name[512], on[64];          /* 完整名稱；勾選框、圓形按鈕的 on 狀態名稱 */
	char *value;                     /* 目前的值（UTF-8；選單是匯出值） */
	char **opts, **exports;          /* 選單：顯示的字、匯出值 */
	int nopts;
} PdfFormField;
int pdf_form_list(Pdf *p, int page, PdfFormField **out);   /* 這頁可以填的欄位（不含簽章、按鈕） */
void pdf_form_free(PdfFormField *f, int n);
int pdf_form_count(Pdf *p);                                  /* 整份文件可以填的欄位數 */
int pdf_form_set_text(PdfEdit *e, const PdfFormField *f, const char *utf8, char *err, size_t en);   /* 文字、選單 */
int pdf_form_set_check(PdfEdit *e, const PdfFormField *f, int on, char *err, size_t en);           /* 勾選框、圓形按鈕 */

/* ---- 數位簽章（pdf-sign.c） ------------------------------------------------ */

typedef struct PdfSigner PdfSigner;                 /* 載入的數位識別碼（私密金鑰＋憑證） */
PdfSigner *pdf_signer_load(const char *p12, const char *pw, char *err, size_t en);
const char *pdf_signer_name(PdfSigner *s);
char *pdf_signer_cert_pem(PdfSigner *s);            /* 呼叫者 free */
void pdf_signer_free(PdfSigner *s);
/* 讀卡機上的憑證（PKCS#11，pdf-p11.c）：自然人憑證、工商憑證等智慧卡 */
typedef struct {
	char module[4096];               /* 卡片的 PKCS#11 模組 */
	unsigned long slot;
	unsigned char id[64];            /* 憑證與私密金鑰共用的 CKA_ID */
	int idlen;
	char token[64], subject[256], issuer[256], valid_to[16];
	int pinpad;                      /* 讀卡機有自己的鍵盤：PIN 在讀卡機上輸入 */
	int pin_low, pin_final, pin_locked, min_pin, max_pin;
} PdfCardCert;
typedef struct PdfCard PdfCard;
struct x509_st;
/* 找出所有讀卡機上的簽章憑證（all = 連 CA 憑證都列，測試用）；沒有的話 err 是 nomodule／nocard／nocert */
int pdf_card_scan(const char *extra_module, int all, PdfCardCert **out, char *err, size_t en);
void pdf_card_free(PdfCardCert *c);
/* 登入卡片；err 是代碼：pin、pin-low、pin-locked、pin-len、pin-expired、nocard、nokey、nomodule、card-error … */
PdfCard *pdf_card_open(const PdfCardCert *c, const char *pin, struct x509_st **cert, char *err, size_t en);
unsigned char *pdf_card_sign(PdfCard *k, const unsigned char *hash, int hlen, int *outn, char *err, size_t en);
void pdf_card_close(PdfCard *k);
PdfSigner *pdf_signer_card(const PdfCardCert *c, const char *pin, char *err, size_t en);

/* 建立自簽的數位識別碼（.p12，RSA 2048） */
int pdf_is_p12(const char *path);                   /* 看起來是 .p12／.pfx 檔 */
int pdf_digital_id_create(const char *path, const char *name, const char *email, const char *org, const char *pw, char *err, size_t en);

typedef struct {
	int page;
	double rect[4];                  /* 外觀的位置（看起來的座標）；寬或高是 0 = 看不到的簽章 */
	const char *field;               /* 簽在已經有的空白簽章欄位（完整名稱）；NULL = 新增 */
	const char *reason, *location, *contact;
	const char *lbl_signer, *lbl_date, *lbl_reason, *lbl_location;   /* 外觀上的標籤（NULL = 中文） */
	const double *const *ink;        /* 外觀上的手寫簽名：筆畫（0～1）或圖片，都沒有就寫名字 */
	const int *nink;
	int nstrokes;
	double ink_rgb[3], aspect;
	cairo_surface_t *image;
	const char *tsa_url;             /* 加上時間戳記（RFC 3161，http://）；NULL = 不加 */
} PdfSignOpts;
unsigned char *pdf_sign(Pdf *p, PdfSigner *s, const PdfSignOpts *o, size_t *len, char *err, size_t en);   /* 原檔＋簽章的附加更新 */

enum { PS_EMPTY, PS_OK, PS_BAD, PS_BADRANGE, PS_UNSUPPORTED };
typedef struct {
	char field[256];
	int page;                        /* 外觀所在的頁（-1 = 不知道） */
	double rect[4];
	int status;                      /* PS_EMPTY = 還沒簽的欄位 */
	char subfilter[64], name[256], reason[512], location[256], contact[256], when[64];
	char signer[256], issuer[256], org[256], email[256], valid_from[16], valid_to[16];
	time_t sign_time;                /* 0 = 不知道 */
	int covers_all;                  /* 簽章涵蓋到檔案結尾（之後沒有修改） */
	int later;                       /* 之後的修改：0 沒有、1 只有註解／表單／其他簽章、2 頁面內容變了 */
	int docmdp, timestamp;           /* 認證簽章的 P；有時間戳記 */
	int ts_ok, ts_trusted;           /* 時間戳記：蓋在這個簽章上、本身沒被改過；時間戳記伺服器的憑證可信 */
	time_t ts_time;                  /* 時間戳記上的時間（ts_ok 時也拿來當簽署時間） */
	char tsa[256];                   /* 時間戳記伺服器的名字 */
	int trusted, self_signed;        /* 憑證鏈驗證（簽署時間）；不信任的原因在 trust_msg */
	int trust_code;                  /* X509_V_ERR_…（0 = 信任；-1 = 簽章裡沒有憑證） */
	char trust_msg[256];
	long long rev_len;               /* 簽署時的檔案長度 */
	char *cert_pem;                  /* 簽署人憑證 */
} PdfSigInfo;
int pdf_sig_list(Pdf *p, const char *pw, const char *trust_dir, PdfSigInfo **out);
void pdf_sig_list_free(PdfSigInfo *s, int n);

/* ---- 內容串流（pdf-content.c） --------------------------------------------- */

typedef struct { size_t start, end; char op[8]; PObj **arg; int narg; } PdfOp;   /* 運算子與它的運算元在串流裡的範圍 */
typedef struct { size_t start, end; } PdfRange;
typedef struct { int sop, elem, coff, clen; float tadv; } PdfGlyphDel;            /* 要刪的字（見 PdfChar） */
typedef struct { size_t at; const unsigned char *data; size_t len; } PdfInsert;    /* 在某個運算子後面插入 */
int pdf_content_ops(Pdf *p, const unsigned char *d, size_t n, PdfArena *ar, PdfOp **out);   /* *out 要 free */
int pdf_content_match(const PdfOp *ops, int n, int i);   /* BDC／BMC → EMC、BT → ET；-1 = 沒有 */
/* 刪掉某幾段、某幾個字（後面的字留在原位）；回傳新的內容（malloc） */
unsigned char *pdf_content_rewrite(Pdf *p, const unsigned char *d, size_t n, const PdfRange *rm, int nrm, const PdfGlyphDel *gd, int ngd,
                                   const PdfInsert *ins, int nins, size_t *outn);

/* 加密（pdf-obj.c） */
int pdf_crypt_init(Pdf *p, PObj *enc);
void pdf_decrypt_obj(Pdf *p, PObj *o, int num, int gen);
unsigned char *pdf_decrypt_stream(Pdf *p, PObj *stm, const unsigned char *in, size_t n, size_t *outn);
unsigned char *pdf_encrypt_bytes(Pdf *p, int stream, int num, int gen, const unsigned char *in, size_t n, size_t *outn);   /* 寫檔用；不用加密回傳 NULL */
int pdf_crypt_skip_stream(Pdf *p, PObj *dict);      /* 這個串流不加密（XRef、不加密的 Metadata、Identity 篩選器） */
int pdf_crypt_enc_num(Pdf *p);                      /* /Encrypt 字典的物件編號（它本身不加密） */

/* ---- 編碼表（pdf-tables.c） ------------------------------------------ */

extern const char *const pdf_enc_standard[256], *const pdf_enc_winansi[256], *const pdf_enc_macroman[256],
                  *const pdf_enc_symbol[256], *const pdf_enc_zapf[256];   /* 字碼 → 字形名稱（NULL = 沒有） */
extern const unsigned short pdf_pdfdoc_uni[256], pdf_symbol_uni[256], pdf_zapf_uni[256];   /* 字碼 → Unicode */
unsigned pdf_glyph_unicode(const char *name);       /* 字形名稱 → Unicode（AGL、uniXXXX、uXXXXX、afii…）；0 = 不知道 */
const char *pdf_unicode_glyph(unsigned u);          /* 反查（給替代字型用）；NULL = 沒有 */

/* ---- 函數、色彩空間（pdf-func.c） ----------------------------------- */

typedef struct PdfFunc PdfFunc;
PdfFunc *pdf_func_load(Pdf *p, PObj *o);            /* 陣列（每個輸出一個函數）或單一函數 */
int pdf_func_eval(PdfFunc *f, const float *in, int nin, float *out, int nout);   /* 回傳輸出個數 */
void pdf_func_free(PdfFunc *f);

enum { CS_GRAY, CS_RGB, CS_CMYK, CS_LAB, CS_INDEXED, CS_SEP, CS_PATTERN };
typedef struct PdfCS PdfCS;
struct PdfCS {
	int kind, n;                     /* n：分量數 */
	PdfCS *base;                     /* Indexed、Separation／DeviceN 的替代色彩空間、Pattern 的底色 */
	unsigned char *lookup;           /* Indexed：(hival+1)*base->n */
	int hival;
	PdfFunc *tint;                   /* Separation／DeviceN */
	float wp[3], range[4];           /* Lab */
	int none, all;                   /* Separation /None、/All */
};
PdfCS *pdf_cs_load(Pdf *p, PObj *o, PObj *res);     /* 失敗回傳 NULL */
void pdf_cs_free(PdfCS *cs);
void pdf_cs_rgb(const PdfCS *cs, const float *in, float rgb[3]);   /* 分量（0～1；Indexed 是索引值）→ RGB */
void pdf_cs_default(const PdfCS *cs, float *out);                  /* 初始顏色 */
const PdfCS *pdf_cs_device(int kind);                                /* 靜態的 DeviceGray／RGB／CMYK */
void pdf_cmyk_rgb(float c, float m, float y, float k, float rgb[3]);

/* ---- 字型（pdf-font.c、pdf-cmap.c） --------------------------------- */

typedef struct PdfCMap PdfCMap;
PdfCMap *pdf_cmap_load(Pdf *p, PObj *o);             /* 名稱（預先定義）或串流 */
PdfCMap *pdf_cmap_named(const char *name);
int pdf_cmap_next(const PdfCMap *cm, const unsigned char *s, int n, unsigned *code, int *cid);   /* 吃掉幾個位元組 */
int pdf_cmap_unicode(const PdfCMap *cm, unsigned code, int n, unsigned *out, int max);          /* ToUnicode（n = 字碼位元組數，0 = 不管）：回傳個數 */
int pdf_cmap_wmode(const PdfCMap *cm);
int pdf_cmap_is_unicode(const PdfCMap *cm);           /* 字碼本身就是 UTF-16（Uni…-UCS2／UTF16） */
void pdf_cmap_free(PdfCMap *cm);

typedef struct PdfFont PdfFont;
PdfFont *pdf_font_load(Pdf *p, PObj *fontdict);     /* 快取在 p->fonts */
void pdf_fonts_free(Pdf *p);
/* 一個字：從字串 s 讀一個字碼，回傳吃掉的位元組；gid 是要畫的字形、w 是字寬（千分之一 em）、uni 是 Unicode（最多 4 個） */
/* 直書（vert）時：wy = 往下走的距離（負的，通常 -1000），ox／oy = 字的原點相對於橫書原點的位置 */
typedef struct { unsigned code; int cid, gid, nuni, space, vert; double w, wy, ox, oy; unsigned uni[4]; } PdfGlyph;
int pdf_font_glyph(PdfFont *f, const unsigned char *s, int n, PdfGlyph *g);
cairo_font_face_t *pdf_font_face(PdfFont *f);       /* 沒有就 NULL（Type3 或載入失敗） */
int pdf_font_type3(PdfFont *f, PObj **procs, double fm[6], PObj **res);   /* Type3 的字形程序 */
PObj *pdf_font_charproc(PdfFont *f, unsigned code);
int pdf_font_wmode(PdfFont *f);
const char *pdf_font_name(PdfFont *f);
int pdf_font_embedded(PdfFont *f);

/* ---- 圖片（pdf-image.c） --------------------------------------------- */

/* 影像 XObject（obj = stream）或行內影像（obj = 字典，raw／rawn = 資料）→ cairo 圖面。
 * maxw／maxh > 0：圖比這個大兩倍以上就在解的時候先縮小。stencil = ImageMask（A8，用目前顏色畫） */
typedef struct { cairo_surface_t *s; int stencil, w, h, interpolate; } PdfImg;
int pdf_image_load(Pdf *p, PObj *obj, PObj *res, const unsigned char *raw, size_t rawn, int maxw, int maxh, PdfImg *out);

/* ---- 繪製（pdf-render.c） -------------------------------------------- */

typedef struct {   /* 一個字在頁面上的位置（PDF 座標，未旋轉的頁面空間；y 向上） */
	float x0, y0, x1, y1;            /* 外框 */
	float size;                      /* 字的大小（頁面單位） */
	unsigned uni;                    /* 0 = 這個字是後面那個的一部分（例如連字 ffi 的第二、三個字） */
	unsigned char space_before, vert, newline;
	/* 改字用：這個字在內容串流的哪裡（只記最上層；在表單 XObject 裡的 sop = -1，不能直接改） */
	unsigned char clen, alpha;       /* 字碼長度；填色透明度 0～255 */
	unsigned short elem;             /* TJ 陣列的第幾個元素（Tj 是 0） */
	int sop, sbt, coff;              /* show-text 運算子、BT 的位置；字碼在字串裡的位置 */
	int top;                         /* 畫出這個字的最上層運算子位置（在表單裡的字就是那個 Do） */
	float ox, oy, angle, tadv;       /* 基線上的原點、文字方向（弧度）；刪掉時要補的位移（TJ 的數字，千分之一字級） */
	unsigned rgb;                    /* 填色 */
} PdfChar;
typedef struct { PdfChar *c; int n, cap; float *ctm; } PdfText;   /* ctm：pdf_page_text_ctm 才有，每個字 6 個數字 */

typedef struct {
	double scale;                    /* 1 = 72 dpi */
	int ox, oy, w, h;                /* 要畫的區域（裝置像素，0 0 0 0 = 整頁） */
	int rotate;                      /* 額外旋轉（使用者轉頁面） */
	int annots;                      /* 畫註解（表單、印章…） */
	int print;                       /* 列印用（看 /Print 而不是 /View） */
	volatile int *cancel;            /* 非 0 就盡快停 */
} PdfRenderOpts;

/* 整頁的裝置大小（像素） */
void pdf_page_size(Pdf *p, int page, double scale, int rotate, double *w, double *h);
/* 頁面座標 → 裝置座標的矩陣（含 CropBox、旋轉） */
void pdf_page_ctm(Pdf *p, int page, double scale, int rotate, cairo_matrix_t *m);
/* 畫到新的 ARGB 圖面；失敗 NULL */
cairo_surface_t *pdf_render(Pdf *p, int page, const PdfRenderOpts *o);
/* 收集文字（不畫圖） */
int pdf_page_text(Pdf *p, int page, PdfText *out);
int pdf_page_text_ctm(Pdf *p, int page, PdfText *out);   /* 同上，另外記每個字當時的 CTM（改字用） */
void pdf_text_free(PdfText *t);

/* ---- 文件結構：大綱、連結 ------------------------------------------- */

typedef struct PdfOutline PdfOutline;
struct PdfOutline { char *title; int page; double y; int open; PdfOutline *kids, *next; char *uri; };
PdfOutline *pdf_outline(Pdf *p);
void pdf_outline_free(PdfOutline *o);
typedef struct { double r[4]; int page; double y; char *uri; } PdfLink;   /* page < 0 = 外部網址 */
int pdf_links(Pdf *p, int page, PdfLink **out);
void pdf_links_free(PdfLink *l, int n);
int pdf_dest_page(Pdf *p, PObj *dest, double *y);   /* 目的地 → 第幾頁（從 0 起）；-1 = 找不到 */
int pdf_page_index(Pdf *p, PObj *pageref);

/* ---- 改文字、浮水印（pdf-edit.c） --------------------------------------------- */

/* 新的字用的字型：自動（跟原本的字一樣的種類）、黑體、明體、楷體；粗體 -1 = 自動 */
enum { PF_AUTO, PF_SANS, PF_SERIF, PF_KAI };
/* 第 a 個字「自動」會用哪一種字型、要不要粗體（介面顯示用） */
int pdf_text_font(Pdf *p, int page, const PdfText *t, int a, int *bold);
/* 把第 page 頁的第 a～b-1 個字（t 要是剛從同一個版本抽出來的）換成 text（空字串 = 刪掉） */
int pdf_text_replace(PdfEdit *e, int page, const PdfText *t, int a, int b, const char *text, int font, int bold, char *err, size_t en);
/* 在頁面上加一段文字（可以選取、搜尋）；(ux, uy) 是第一行的基線起點，angle 是方向（弧度）；font 是 PF_…（PF_AUTO = 黑體） */
int pdf_text_add(PdfEdit *e, int page, double ux, double uy, double size, double angle, const double rgb[3], const char *text, int font, int bold, char *err, size_t en);

enum { WM_MARKED, WM_BACKGROUND, WM_HEADER, WM_ANNOT, WM_LAYER, WM_TEXT, WM_IMAGE, WM_FORM };
typedef struct {
	int kind;
	char label[200];                 /* 圖層名稱、文字內容 */
	unsigned long long key;          /* 同一個東西（文字、圖片、圖案的雜湊） */
	int npages, first;               /* 出現在幾頁、第一次出現在第幾頁 */
	int def;                         /* 預設要不要移除（確定是浮水印的） */
} PdfWm;
int pdf_wm_scan(Pdf *p, PdfWm **out);   /* 找可能是浮水印的東西 */
/* 移除勾選的（sel[i]）；touched[頁] 設成 1；回傳移除了幾處 */
int pdf_wm_remove(PdfEdit *e, const PdfWm *w, int n, const unsigned char *sel, unsigned char *touched, char *err, size_t en);

#endif
