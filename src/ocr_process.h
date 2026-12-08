/* ocr_process.h —— 原生 C++ PaddleOCR 引擎接口（直连 onnxruntime.dll） */
#ifndef OCR_PROCESS_H
#define OCR_PROCESS_H

#include "image.h"

struct cJSON;
typedef struct OcrResult {
    wchar_t *text;
    wchar_t *error;
    struct cJSON *lines;  /* 行文本和相对选区的四点坐标，供后续原位排版使用 */
    struct cJSON *table;  /* 可靠识别行列时才存在 */
} OcrResult;

#ifdef __cplusplus
extern "C" {
#endif

/* 首次在主线程启动后台预热，不阻塞界面。 */
void ocr_preload(const wchar_t *exe_dir);
BOOL ocr_recognize(const ImageBuffer *image, OcrResult *out);
void ocr_result_free(OcrResult *out);
void ocr_stop(void);
/* 自测：渲染合成图片并校验英/日/韩识别与表格检测。 */
BOOL ocr_selftest(const wchar_t *exe_dir);

#ifdef __cplusplus
}
#endif

#endif
