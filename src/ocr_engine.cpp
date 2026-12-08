/* ocr_engine.cpp —— 原生 C++ PaddleOCR 引擎（直连 onnxruntime.dll，无 Python / OpenCV 依赖）
 *
 * 完整实现：
 *   1. 动态加载 ocr\onnxruntime.dll（OrtGetApiBase），主程序保持仅依赖系统 DLL。
 *   2. 三套模型：PP-OCRv6_det_tiny.onnx（检测）、PP-OCRv6_rec_small.onnx（中英日主识别）、
 *      korean_PP-OCRv5_rec_mobile.onnx（不确定裁片韩语复核）。字典直接从模型 metadata 读取。
 *   3. DBNet 检测后处理（2x2 膨胀 -> 连通域 -> 凸包 -> 旋转卡壳最小外接矩形 -> Unclip 1.6）。
 *   4. 双线性四边形裁剪 + 按宽高比分批 CTC 贪心解码。
 *   5. 表格检测（有线网格 / 无线列槽）与逐行区域布局（含同行水平隔离、垂直留白、背景/前景色采样）。
 */
extern "C" {
#include "ocr_process.h"
#include "util.h"
#include "cJSON.h"
}
#include "onnxruntime_c_api.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

namespace {

constexpr int   MAX_DIMENSION = 8192;
constexpr size_t MAX_PIXELS   = 20000000u;
constexpr int   MAX_LINES     = 512;
constexpr int   DET_LIMIT_LEN = 1280;
constexpr float DET_THRESH    = 0.3f;
constexpr float DET_BOX_THRESH = 0.5f;
constexpr float DET_UNCLIP    = 1.6f;
constexpr int   REC_IMG_H     = 48;
constexpr int   REC_BATCH     = 8;
constexpr float RETRY_SCORE   = 0.985f;
constexpr float MIN_SCORE     = 0.45f;
constexpr int   TABLE_MAX_COLS = 4;

struct Pt2f { float x, y; };

struct OcrBox {
    Pt2f p[4]; /* tl, tr, br, bl */
};

struct OcrLine {
    std::string text; /* UTF-8 */
    int box[4][2];
    int left, top, right, bottom;
};

struct Region {
    int bounds[4];
    int limit[4];
    int bg[3];
    int fg[3];
    bool centered;
};

struct TableResult {
    bool valid = false;
    std::vector<std::vector<std::string>> rows;
    std::vector<int> widths;
    std::vector<int> heights;
    std::vector<Region> regions;
};

/* ---------- 全局引擎状态 ---------- */

typedef const OrtApiBase *(ORT_API_CALL *PFN_OrtGetApiBase)(void);

struct NativeOcrEngine {
    CRITICAL_SECTION lock;
    bool lock_init = false;

    wchar_t dir[MAX_PATH] = {};
    HANDLE  preload_thread = NULL;

    HMODULE ort_dll = NULL;
    const OrtApi *api = NULL;
    OrtEnv *env = NULL;
    OrtMemoryInfo *mem_info = NULL;

    OrtSession *det_sess = NULL;
    OrtSession *multi_sess = NULL;
    OrtSession *korean_sess = NULL;

    std::string det_in, det_out;
    std::string multi_in, multi_out;
    std::string korean_in, korean_out;

    std::vector<std::string> multi_dict;
    std::vector<std::string> korean_dict;

    bool loaded = false;
    bool failed = false;
    std::wstring init_error;
};

static NativeOcrEngine g_eng;

static void ensure_lock()
{
    if (!g_eng.lock_init) {
        InitializeCriticalSection(&g_eng.lock);
        g_eng.lock_init = true;
    }
}

/* ---------- ORT 辅助 ---------- */

static std::string ort_check(OrtStatus *st)
{
    if (!st) return {};
    const char *msg = g_eng.api->GetErrorMessage(st);
    std::string out = msg ? msg : "ONNX Runtime error";
    g_eng.api->ReleaseStatus(st);
    return out;
}

static bool get_io_names(OrtSession *sess, std::string &in_name, std::string &out_name)
{
    OrtAllocator *alloc = NULL;
    if (g_eng.api->GetAllocatorWithDefaultOptions(&alloc) != NULL || !alloc) return false;
    char *in_s = NULL;
    char *out_s = NULL;
    OrtStatus *s1 = g_eng.api->SessionGetInputName(sess, 0, alloc, &in_s);
    OrtStatus *s2 = g_eng.api->SessionGetOutputName(sess, 0, alloc, &out_s);
    bool ok = (s1 == NULL && s2 == NULL && in_s && out_s);
    if (in_s)  { in_name = in_s;   (void)g_eng.api->AllocatorFree(alloc, in_s); }
    if (out_s) { out_name = out_s; (void)g_eng.api->AllocatorFree(alloc, out_s); }
    if (s1) g_eng.api->ReleaseStatus(s1);
    if (s2) g_eng.api->ReleaseStatus(s2);
    return ok;
}

static bool load_dict_from_metadata(OrtSession *sess, std::vector<std::string> &dict)
{
    dict.clear();
    OrtAllocator *alloc = NULL;
    if (g_eng.api->GetAllocatorWithDefaultOptions(&alloc) != NULL || !alloc) return false;
    OrtModelMetadata *meta = NULL;
    OrtStatus *st = g_eng.api->SessionGetModelMetadata(sess, &meta);
    if (st || !meta) {
        if (st) g_eng.api->ReleaseStatus(st);
        return false;
    }
    char *val = NULL;
    st = g_eng.api->ModelMetadataLookupCustomMetadataMap(meta, alloc, "character", &val);
    g_eng.api->ReleaseModelMetadata(meta);
    if (st || !val) {
        if (st) g_eng.api->ReleaseStatus(st);
        return false;
    }

    /* 0 = blank, 1..N = 字典逐行, N+1 = 空格（与 RapidOCR CTCLabelDecode 一致） */
    dict.emplace_back("");
    const char *p = val;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        dict.emplace_back(p, (size_t)(eol - p));
        p = eol;
        if (*p == '\r') p++;
        if (*p == '\n') p++;
    }
    dict.emplace_back(" ");
    (void)g_eng.api->AllocatorFree(alloc, val);
    return dict.size() > 2;
}

static void release_engine_locked()
{
    if (g_eng.api) {
        if (g_eng.det_sess)    { g_eng.api->ReleaseSession(g_eng.det_sess);    g_eng.det_sess = NULL; }
        if (g_eng.multi_sess)  { g_eng.api->ReleaseSession(g_eng.multi_sess);  g_eng.multi_sess = NULL; }
        if (g_eng.korean_sess) { g_eng.api->ReleaseSession(g_eng.korean_sess); g_eng.korean_sess = NULL; }
        if (g_eng.mem_info)    { g_eng.api->ReleaseMemoryInfo(g_eng.mem_info); g_eng.mem_info = NULL; }
        if (g_eng.env)         { g_eng.api->ReleaseEnv(g_eng.env);             g_eng.env = NULL; }
    }
    if (g_eng.ort_dll) {
        FreeLibrary(g_eng.ort_dll);
        g_eng.ort_dll = NULL;
    }
    g_eng.api = NULL;
    g_eng.multi_dict.clear();
    g_eng.korean_dict.clear();
    g_eng.loaded = false;
    g_eng.failed = false;
    g_eng.init_error.clear();
}

static bool init_engine_locked()
{
    if (g_eng.loaded) return true;
    if (g_eng.failed) return false;

    if (!g_eng.dir[0]) {
        g_eng.failed = true;
        g_eng.init_error = L"未找到 OCR 目录。请完整解压发布包，或运行 setup-ocr.ps1。\n也可从托盘选择「看图翻译（上传截图）」。";
        return false;
    }

    wchar_t dll_path[MAX_PATH];
    wchar_t det_path[MAX_PATH], multi_path[MAX_PATH], korean_path[MAX_PATH];
    swprintf_s(dll_path,    MAX_PATH, L"%ls\\onnxruntime.dll", g_eng.dir);
    swprintf_s(det_path,    MAX_PATH, L"%ls\\models\\PP-OCRv6_det_tiny.onnx", g_eng.dir);
    swprintf_s(multi_path,  MAX_PATH, L"%ls\\models\\PP-OCRv6_rec_small.onnx", g_eng.dir);
    swprintf_s(korean_path, MAX_PATH, L"%ls\\models\\korean_PP-OCRv5_rec_mobile.onnx", g_eng.dir);

    if (GetFileAttributesW(dll_path) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(det_path) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(multi_path) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(korean_path) == INVALID_FILE_ATTRIBUTES) {
        g_eng.failed = true;
        g_eng.init_error = L"未找到本地 OCR 运行时或模型。请完整解压发布包，或运行 setup-ocr.ps1。\n也可从托盘选择「看图翻译（上传截图）」。";
        return false;
    }

    /* LOAD_WITH_ALTERED_SEARCH_PATH 使 onnxruntime.dll 优先加载同目录的 VC++ 运行库 */
    g_eng.ort_dll = LoadLibraryExW(dll_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_eng.ort_dll) {
        DWORD err = GetLastError();
        LOG_ERR("ocr", L"加载 onnxruntime.dll 失败（错误 %lu）", err);
        g_eng.failed = true;
        g_eng.init_error = L"无法加载本地 OCR 引擎（onnxruntime.dll），请重新运行 setup-ocr.ps1。";
        return false;
    }

    auto get_base = (PFN_OrtGetApiBase)(void *)GetProcAddress(g_eng.ort_dll, "OrtGetApiBase");
    const OrtApiBase *base = get_base ? get_base() : NULL;
    g_eng.api = base ? base->GetApi(ORT_API_VERSION) : NULL;
    if (!g_eng.api) {
        LOG_ERR("ocr", L"onnxruntime.dll 版本不兼容（需要 ORT API %d）", ORT_API_VERSION);
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"本地 OCR 引擎版本不匹配，请重新运行 setup-ocr.ps1。";
        return false;
    }

    OrtStatus *st = g_eng.api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "ScreenshotTranslator", &g_eng.env);
    if (st) {
        LOG_ERR("ocr", L"CreateEnv 失败：%hs", ort_check(st).c_str());
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"OCR 引擎初始化失败。";
        return false;
    }

    st = g_eng.api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &g_eng.mem_info);
    if (st) {
        LOG_ERR("ocr", L"CreateCpuMemoryInfo 失败：%hs", ort_check(st).c_str());
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"OCR 引擎初始化失败。";
        return false;
    }

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int threads = (int)si.dwNumberOfProcessors;
    if (threads > 4) threads = 4;
    if (threads < 1) threads = 1;

    OrtSessionOptions *opts = NULL;
    st = g_eng.api->CreateSessionOptions(&opts);
    if (!st && opts) {
        (void)ort_check(g_eng.api->SetIntraOpNumThreads(opts, threads));
        (void)ort_check(g_eng.api->SetInterOpNumThreads(opts, 1));
        (void)ort_check(g_eng.api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL));
    } else {
        if (st) g_eng.api->ReleaseStatus(st);
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"OCR 会话配置失败。";
        return false;
    }

    ULONGLONG t0 = GetTickCount64();
    OrtStatus *s1 = g_eng.api->CreateSession(g_eng.env, det_path,    opts, &g_eng.det_sess);
    OrtStatus *s2 = g_eng.api->CreateSession(g_eng.env, multi_path,  opts, &g_eng.multi_sess);
    OrtStatus *s3 = g_eng.api->CreateSession(g_eng.env, korean_path, opts, &g_eng.korean_sess);
    g_eng.api->ReleaseSessionOptions(opts);

    if (s1 || s2 || s3 || !g_eng.det_sess || !g_eng.multi_sess || !g_eng.korean_sess) {
        LOG_ERR("ocr", L"加载 ONNX 模型失败：%hs | %hs | %hs",
                ort_check(s1).c_str(), ort_check(s2).c_str(), ort_check(s3).c_str());
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"OCR 模型加载失败，请重新运行 setup-ocr.ps1。";
        return false;
    }

    if (!get_io_names(g_eng.det_sess,    g_eng.det_in,    g_eng.det_out) ||
        !get_io_names(g_eng.multi_sess,  g_eng.multi_in,  g_eng.multi_out) ||
        !get_io_names(g_eng.korean_sess, g_eng.korean_in, g_eng.korean_out) ||
        !load_dict_from_metadata(g_eng.multi_sess,  g_eng.multi_dict) ||
        !load_dict_from_metadata(g_eng.korean_sess, g_eng.korean_dict)) {
        LOG_ERR("ocr", L"读取 ONNX 模型元数据或字典失败");
        release_engine_locked();
        g_eng.failed = true;
        g_eng.init_error = L"OCR 模型字典损坏，请重新运行 setup-ocr.ps1。";
        return false;
    }

    g_eng.loaded = true;
    LOG_INFO("ocr", L"原生 PaddleOCR 引擎就绪（%llu ms，主字典 %zu，韩语字典 %zu）",
             GetTickCount64() - t0, g_eng.multi_dict.size(), g_eng.korean_dict.size());
    return true;
}

static DWORD WINAPI preload_thread_proc(LPVOID)
{
    EnterCriticalSection(&g_eng.lock);
    init_engine_locked();
    LeaveCriticalSection(&g_eng.lock);
    return 0;
}

/* ---------- 图像重采样与几何算法 ---------- */

/* 双线性缩放 BGRA -> 归一化 CHW float32（通道顺序 BGR，与 RapidOCR 一致） */
static void resize_bgra_to_chw(const uint8_t *bgra, int sw, int sh,
                               int dw, int dh, float *dst_chw)
{
    const float sx = (float)sw / (float)dw;
    const float sy = (float)sh / (float)dh;
    const size_t plane = (size_t)dw * (size_t)dh;
    float *c0 = dst_chw;
    float *c1 = dst_chw + plane;
    float *c2 = dst_chw + plane * 2;

    for (int y = 0; y < dh; y++) {
        float fy = (y + 0.5f) * sy - 0.5f;
        int y0 = (int)std::floor(fy);
        float wy = fy - (float)y0;
        if (y0 < 0) { y0 = 0; wy = 0.0f; }
        int y1 = y0 + 1;
        if (y1 >= sh) { y1 = sh - 1; }
        const uint8_t *row0 = bgra + (size_t)y0 * sw * 4;
        const uint8_t *row1 = bgra + (size_t)y1 * sw * 4;
        size_t out_row = (size_t)y * dw;

        for (int x = 0; x < dw; x++) {
            float fx = (x + 0.5f) * sx - 0.5f;
            int x0 = (int)std::floor(fx);
            float wx = fx - (float)x0;
            if (x0 < 0) { x0 = 0; wx = 0.0f; }
            int x1 = x0 + 1;
            if (x1 >= sw) { x1 = sw - 1; }

            const uint8_t *p00 = row0 + x0 * 4;
            const uint8_t *p10 = row0 + x1 * 4;
            const uint8_t *p01 = row1 + x0 * 4;
            const uint8_t *p11 = row1 + x1 * 4;
            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;

            float b = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
            float g = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
            float r = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;

            /* (v / 255 - 0.5) / 0.5 == v * (2 / 255) - 1 */
            constexpr float K = 2.0f / 255.0f;
            c0[out_row + x] = b * K - 1.0f;
            c1[out_row + x] = g * K - 1.0f;
            c2[out_row + x] = r * K - 1.0f;
        }
    }
}

/* Andrew 单调链 2D 凸包 */
static float cross2d(const Pt2f &o, const Pt2f &a, const Pt2f &b)
{
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

static std::vector<Pt2f> convex_hull(std::vector<Pt2f> pts)
{
    if (pts.size() <= 2) return pts;
    std::sort(pts.begin(), pts.end(), [](const Pt2f &a, const Pt2f &b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    std::vector<Pt2f> h;
    h.reserve(pts.size() * 2);
    for (const auto &p : pts) {
        while (h.size() >= 2 && cross2d(h[h.size() - 2], h.back(), p) <= 0.0f) h.pop_back();
        h.push_back(p);
    }
    size_t lower = h.size() + 1;
    for (int i = (int)pts.size() - 2; i >= 0; i--) {
        while (h.size() >= lower && cross2d(h[h.size() - 2], h.back(), pts[i]) <= 0.0f) h.pop_back();
        h.push_back(pts[i]);
    }
    if (!h.empty()) h.pop_back();
    return h;
}

struct RotRect {
    float cx, cy;
    float w, h;
    float ux, uy; /* 沿 w 方向的单位向量 */
};

/* 最小面积外接矩形（枚举凸包边方向；凸包顶点数很少，极快且无退化问题） */
static RotRect min_area_rect(const std::vector<Pt2f> &hull)
{
    RotRect best = {0, 0, 0, 0, 1, 0};
    if (hull.empty()) return best;
    if (hull.size() == 1) {
        best.cx = hull[0].x; best.cy = hull[0].y;
        return best;
    }

    float best_area = 1e30f;
    size_t n = hull.size();
    for (size_t i = 0; i < n; i++) {
        Pt2f a = hull[i], b = hull[(i + 1) % n];
        float dx = b.x - a.x, dy = b.y - a.y;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1e-6f) continue;
        float ux = dx / len, uy = dy / len;
        float vx = -uy, vy = ux;

        float min_u = 1e30f, max_u = -1e30f;
        float min_v = 1e30f, max_v = -1e30f;
        for (const auto &p : hull) {
            float pu = p.x * ux + p.y * uy;
            float pv = p.x * vx + p.y * vy;
            if (pu < min_u) min_u = pu;
            if (pu > max_u) max_u = pu;
            if (pv < min_v) min_v = pv;
            if (pv > max_v) max_v = pv;
        }
        float w = max_u - min_u;
        float h = max_v - min_v;
        float area = w * h;
        if (area < best_area) {
            best_area = area;
            float cu = 0.5f * (min_u + max_u);
            float cv = 0.5f * (min_v + max_v);
            best.cx = cu * ux + cv * vx;
            best.cy = cu * uy + cv * vy;
            best.w = w;
            best.h = h;
            best.ux = ux;
            best.uy = uy;
        }
    }
    return best;
}

static OcrBox order_box_clockwise(const Pt2f corners[4])
{
    std::array<Pt2f, 4> pts = { corners[0], corners[1], corners[2], corners[3] };
    std::sort(pts.begin(), pts.end(), [](const Pt2f &a, const Pt2f &b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    Pt2f tl = pts[0].y <= pts[1].y ? pts[0] : pts[1];
    Pt2f bl = pts[0].y <= pts[1].y ? pts[1] : pts[0];
    Pt2f tr = pts[2].y <= pts[3].y ? pts[2] : pts[3];
    Pt2f br = pts[2].y <= pts[3].y ? pts[3] : pts[2];
    return OcrBox{{ tl, tr, br, bl }};
}

/* ---------- DBNet 文本检测 ---------- */

static bool run_detector(const uint8_t *bgra, int w, int h, std::vector<OcrBox> &out_boxes)
{
    out_boxes.clear();

    float ratio = 1.0f;
    int max_side = w > h ? w : h;
    if (max_side > DET_LIMIT_LEN) ratio = (float)DET_LIMIT_LEN / (float)max_side;
    int rw = std::max(32, (int)std::round((float)w * ratio / 32.0f) * 32);
    int rh = std::max(32, (int)std::round((float)h * ratio / 32.0f) * 32);

    std::vector<float> input_data((size_t)3 * rh * rw);
    resize_bgra_to_chw(bgra, w, h, rw, rh, input_data.data());

    int64_t in_shape[4] = { 1, 3, rh, rw };
    OrtValue *in_tensor = NULL;
    OrtStatus *st = g_eng.api->CreateTensorWithDataAsOrtValue(
        g_eng.mem_info, input_data.data(), input_data.size() * sizeof(float),
        in_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_tensor);
    if (st || !in_tensor) {
        if (st) LOG_ERR("ocr", L"det CreateTensor 失败：%hs", ort_check(st).c_str());
        return false;
    }

    const char *in_names[1]  = { g_eng.det_in.c_str() };
    const char *out_names[1] = { g_eng.det_out.c_str() };
    OrtValue *out_tensor = NULL;
    st = g_eng.api->Run(g_eng.det_sess, NULL, in_names, (const OrtValue *const *)&in_tensor, 1,
                        out_names, 1, &out_tensor);
    g_eng.api->ReleaseValue(in_tensor);
    if (st || !out_tensor) {
        if (st) LOG_ERR("ocr", L"det Run 失败：%hs", ort_check(st).c_str());
        return false;
    }

    float *pred = NULL;
    st = g_eng.api->GetTensorMutableData(out_tensor, (void **)&pred);
    if (st || !pred) {
        if (st) g_eng.api->ReleaseStatus(st);
        g_eng.api->ReleaseValue(out_tensor);
        return false;
    }

    const size_t total = (size_t)rw * (size_t)rh;
    std::vector<uint8_t> bin(total, 0);
    for (size_t i = 0; i < total; i++) {
        if (pred[i] > DET_THRESH) bin[i] = 1;
    }

    /* 2x2 膨胀（与 RapidOCR use_dilation=True 一致） */
    std::vector<uint8_t> dil(total, 0);
    for (int y = 0; y < rh; y++) {
        int y1 = (y + 1 < rh) ? y + 1 : y;
        for (int x = 0; x < rw; x++) {
            int x1 = (x + 1 < rw) ? x + 1 : x;
            if (bin[(size_t)y * rw + x]  || bin[(size_t)y * rw + x1] ||
                bin[(size_t)y1 * rw + x] || bin[(size_t)y1 * rw + x1]) {
                dil[(size_t)y * rw + x] = 1;
            }
        }
    }

    /* 8 连通域提取 + 凸包 + 最小外接矩形 + Unclip */
    std::vector<uint8_t> visited(total, 0);
    std::vector<int> queue;
    queue.reserve(4096);
    std::vector<Pt2f> border_pts;

    const float scale_x = (float)w / (float)rw;
    const float scale_y = (float)h / (float)rh;

    for (int sy = 0; sy < rh; sy++) {
        for (int sx = 0; sx < rw; sx++) {
            size_t idx0 = (size_t)sy * rw + sx;
            if (!dil[idx0] || visited[idx0]) continue;

            queue.clear();
            border_pts.clear();
            visited[idx0] = 1;
            queue.push_back((int)idx0);

            int xmin = sx, xmax = sx, ymin = sy, ymax = sy;
            for (size_t q = 0; q < queue.size(); q++) {
                int idx = queue[q];
                int cx = idx % rw;
                int cy = idx / rw;
                if (cx < xmin) xmin = cx;
                if (cx > xmax) xmax = cx;
                if (cy < ymin) ymin = cy;
                if (cy > ymax) ymax = cy;

                bool is_border = (cx == 0 || cy == 0 || cx == rw - 1 || cy == rh - 1);
                for (int dy = -1; dy <= 1; dy++) {
                    int ny = cy + dy;
                    if (ny < 0 || ny >= rh) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        if (dx == 0 && dy == 0) continue;
                        int nx = cx + dx;
                        if (nx < 0 || nx >= rw) continue;
                        size_t nidx = (size_t)ny * rw + nx;
                        if (!dil[nidx]) {
                            if (dx == 0 || dy == 0) is_border = true;
                        } else if (!visited[nidx]) {
                            visited[nidx] = 1;
                            queue.push_back((int)nidx);
                        }
                    }
                }
                if (is_border) border_pts.push_back({ (float)cx, (float)cy });
            }

            if (queue.size() < 4 || border_pts.size() < 3) continue;

            auto hull = convex_hull(std::move(border_pts));
            if (hull.size() < 3) continue;
            RotRect rr = min_area_rect(hull);
            if (std::min(rr.w, rr.h) < 3.0f) continue;

            /* fast box_score：AABB 内概率均值 */
            double sum = 0.0;
            int cnt = 0;
            for (int y = ymin; y <= ymax; y++) {
                const float *row = pred + (size_t)y * rw;
                for (int x = xmin; x <= xmax; x++) {
                    sum += row[x];
                    cnt++;
                }
            }
            if (cnt == 0 || (float)(sum / cnt) < DET_BOX_THRESH) continue;

            /* DBNet Unclip：对矩形向外扩 d = area * unclip_ratio / perimeter */
            float area = rr.w * rr.h;
            float perim = 2.0f * (rr.w + rr.h);
            float d = (perim > 1e-6f) ? (area * DET_UNCLIP / perim) : 0.0f;
            float ew = rr.w + 2.0f * d;
            float eh = rr.h + 2.0f * d;
            if (std::min(ew, eh) < 5.0f) continue;

            float hw = ew * 0.5f, hh = eh * 0.5f;
            float ux = rr.ux, uy = rr.uy;
            float vx = -uy,   vy = ux;
            Pt2f raw[4] = {
                { rr.cx - hw * ux - hh * vx, rr.cy - hw * uy - hh * vy },
                { rr.cx + hw * ux - hh * vx, rr.cy + hw * uy - hh * vy },
                { rr.cx + hw * ux + hh * vx, rr.cy + hw * uy + hh * vy },
                { rr.cx - hw * ux + hh * vx, rr.cy - hw * uy + hh * vy }
            };
            OcrBox box = order_box_clockwise(raw);
            for (int k = 0; k < 4; k++) {
                box.p[k].x = std::clamp(box.p[k].x * scale_x, 0.0f, (float)(w - 1));
                box.p[k].y = std::clamp(box.p[k].y * scale_y, 0.0f, (float)(h - 1));
            }
            out_boxes.push_back(box);
            if ((int)out_boxes.size() >= MAX_LINES + 1) break;
        }
        if ((int)out_boxes.size() >= MAX_LINES + 1) break;
    }

    g_eng.api->ReleaseValue(out_tensor);

    /* 与 RapidOCR sorted_boxes 一致：按 y 再按 x 排序，同行（Δy < 10）按 x 局部冒泡 */
    std::sort(out_boxes.begin(), out_boxes.end(), [](const OcrBox &a, const OcrBox &b) {
        return a.p[0].y < b.p[0].y || (a.p[0].y == b.p[0].y && a.p[0].x < b.p[0].x);
    });
    for (int i = 0; i + 1 < (int)out_boxes.size(); i++) {
        for (int j = i; j >= 0; j--) {
            if (std::fabs(out_boxes[j + 1].p[0].y - out_boxes[j].p[0].y) < 10.0f &&
                out_boxes[j + 1].p[0].x < out_boxes[j].p[0].x) {
                std::swap(out_boxes[j], out_boxes[j + 1]);
            } else {
                break;
            }
        }
    }
    return true;
}

/* ---------- 裁片与 CTC 文本识别 ---------- */

struct CropImg {
    int w = 0, h = 0;
    std::vector<uint8_t> bgr; /* h * w * 3 */
};

static float dist2f(const Pt2f &a, const Pt2f &b)
{
    float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

static CropImg crop_quad(const uint8_t *bgra, int sw, int sh, const OcrBox &box)
{
    int cw = std::max(1, (int)std::round(std::max(dist2f(box.p[0], box.p[1]),
                                                  dist2f(box.p[3], box.p[2]))));
    int ch = std::max(1, (int)std::round(std::max(dist2f(box.p[0], box.p[3]),
                                                  dist2f(box.p[1], box.p[2]))));

    CropImg img;
    img.w = cw;
    img.h = ch;
    img.bgr.resize((size_t)cw * ch * 3);

    const Pt2f &tl = box.p[0], &tr = box.p[1], &br = box.p[2], &bl = box.p[3];
    for (int y = 0; y < ch; y++) {
        float v = (ch > 1) ? ((float)y / (float)(ch - 1)) : 0.0f;
        float lx = tl.x + (bl.x - tl.x) * v;
        float ly = tl.y + (bl.y - tl.y) * v;
        float rx = tr.x + (br.x - tr.x) * v;
        float ry = tr.y + (br.y - tr.y) * v;

        for (int x = 0; x < cw; x++) {
            float u = (cw > 1) ? ((float)x / (float)(cw - 1)) : 0.0f;
            float fx = lx + (rx - lx) * u;
            float fy = ly + (ry - ly) * u;

            int x0 = (int)std::floor(fx);
            int y0 = (int)std::floor(fy);
            float wx = fx - (float)x0;
            float wy = fy - (float)y0;
            if (x0 < 0) { x0 = 0; wx = 0.0f; }
            if (y0 < 0) { y0 = 0; wy = 0.0f; }
            int x1 = std::min(x0 + 1, sw - 1);
            int y1 = std::min(y0 + 1, sh - 1);
            if (x0 >= sw) x0 = sw - 1;
            if (y0 >= sh) y0 = sh - 1;

            const uint8_t *p00 = bgra + ((size_t)y0 * sw + x0) * 4;
            const uint8_t *p10 = bgra + ((size_t)y0 * sw + x1) * 4;
            const uint8_t *p01 = bgra + ((size_t)y1 * sw + x0) * 4;
            const uint8_t *p11 = bgra + ((size_t)y1 * sw + x1) * 4;
            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;

            uint8_t *dst = &img.bgr[((size_t)y * cw + x) * 3];
            dst[0] = (uint8_t)std::clamp((int)std::round(p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11), 0, 255);
            dst[1] = (uint8_t)std::clamp((int)std::round(p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11), 0, 255);
            dst[2] = (uint8_t)std::clamp((int)std::round(p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11), 0, 255);
        }
    }

    /* 竖排裁片逆时针旋转 90°（与 RapidOCR get_rotate_crop_image 一致） */
    if ((float)ch / (float)cw >= 1.5f) {
        CropImg rot;
        rot.w = ch;
        rot.h = cw;
        rot.bgr.resize(img.bgr.size());
        for (int y = 0; y < ch; y++) {
            for (int x = 0; x < cw; x++) {
                int nx = y;
                int ny = cw - 1 - x;
                const uint8_t *s = &img.bgr[((size_t)y * cw + x) * 3];
                uint8_t *d = &rot.bgr[((size_t)ny * rot.w + nx) * 3];
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
            }
        }
        return rot;
    }
    return img;
}

static void resize_bgr_to_rec_slot(const CropImg &crop, int target_w, int pad_w, float *dst_chw)
{
    const float sx = (float)crop.w / (float)target_w;
    const float sy = (float)crop.h / (float)REC_IMG_H;
    const size_t plane = (size_t)REC_IMG_H * (size_t)pad_w;
    float *c0 = dst_chw;
    float *c1 = dst_chw + plane;
    float *c2 = dst_chw + plane * 2;
    constexpr float K = 2.0f / 255.0f;

    for (int y = 0; y < REC_IMG_H; y++) {
        float fy = (y + 0.5f) * sy - 0.5f;
        int y0 = (int)std::floor(fy);
        float wy = fy - (float)y0;
        if (y0 < 0) { y0 = 0; wy = 0.0f; }
        int y1 = std::min(y0 + 1, crop.h - 1);
        const uint8_t *row0 = crop.bgr.data() + (size_t)y0 * crop.w * 3;
        const uint8_t *row1 = crop.bgr.data() + (size_t)y1 * crop.w * 3;
        size_t out_row = (size_t)y * pad_w;

        for (int x = 0; x < target_w; x++) {
            float fx = (x + 0.5f) * sx - 0.5f;
            int x0 = (int)std::floor(fx);
            float wx = fx - (float)x0;
            if (x0 < 0) { x0 = 0; wx = 0.0f; }
            int x1 = std::min(x0 + 1, crop.w - 1);

            const uint8_t *p00 = row0 + x0 * 3;
            const uint8_t *p10 = row0 + x1 * 3;
            const uint8_t *p01 = row1 + x0 * 3;
            const uint8_t *p11 = row1 + x1 * 3;
            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;

            c0[out_row + x] = (p00[0]*w00 + p10[0]*w10 + p01[0]*w01 + p11[0]*w11) * K - 1.0f;
            c1[out_row + x] = (p00[1]*w00 + p10[1]*w10 + p01[1]*w01 + p11[1]*w11) * K - 1.0f;
            c2[out_row + x] = (p00[2]*w00 + p10[2]*w10 + p01[2]*w01 + p11[2]*w11) * K - 1.0f;
        }
    }
}

static bool run_rec_batch(OrtSession *sess, const std::string &in_name, const std::string &out_name,
                          const std::vector<std::string> &dict,
                          const std::vector<CropImg> &crops, const std::vector<int> &indices,
                          std::vector<std::string> &out_texts, std::vector<float> &out_scores)
{
    if (indices.empty()) return true;

    std::vector<int> order = indices;
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return (float)crops[a].w / (float)crops[a].h < (float)crops[b].w / (float)crops[b].h;
    });

    for (size_t start = 0; start < order.size(); start += REC_BATCH) {
        size_t end = std::min(start + REC_BATCH, order.size());
        int bsz = (int)(end - start);

        float max_wh = 320.0f / (float)REC_IMG_H;
        for (size_t i = start; i < end; i++) {
            float r = (float)crops[order[i]].w / (float)crops[order[i]].h;
            if (r > max_wh) max_wh = r;
        }
        int pad_w = std::max(32, (int)(REC_IMG_H * max_wh));
        size_t per_img = (size_t)3 * REC_IMG_H * pad_w;
        std::vector<float> batch_buf((size_t)bsz * per_img, 0.0f);

        for (int b = 0; b < bsz; b++) {
            const CropImg &crop = crops[order[start + b]];
            int tw = (int)std::ceil(REC_IMG_H * ((float)crop.w / (float)crop.h));
            if (tw > pad_w) tw = pad_w;
            if (tw < 1) tw = 1;
            resize_bgr_to_rec_slot(crop, tw, pad_w, batch_buf.data() + (size_t)b * per_img);
        }

        int64_t in_shape[4] = { bsz, 3, REC_IMG_H, pad_w };
        OrtValue *in_tensor = NULL;
        OrtStatus *st = g_eng.api->CreateTensorWithDataAsOrtValue(
            g_eng.mem_info, batch_buf.data(), batch_buf.size() * sizeof(float),
            in_shape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in_tensor);
        if (st || !in_tensor) {
            if (st) LOG_ERR("ocr", L"rec CreateTensor 失败：%hs", ort_check(st).c_str());
            return false;
        }

        const char *in_names[1]  = { in_name.c_str() };
        const char *out_names[1] = { out_name.c_str() };
        OrtValue *out_tensor = NULL;
        st = g_eng.api->Run(sess, NULL, in_names, (const OrtValue *const *)&in_tensor, 1,
                            out_names, 1, &out_tensor);
        g_eng.api->ReleaseValue(in_tensor);
        if (st || !out_tensor) {
            if (st) LOG_ERR("ocr", L"rec Run 失败：%hs", ort_check(st).c_str());
            return false;
        }

        OrtTensorTypeAndShapeInfo *info = NULL;
        st = g_eng.api->GetTensorTypeAndShape(out_tensor, &info);
        if (st || !info) {
            if (st) g_eng.api->ReleaseStatus(st);
            g_eng.api->ReleaseValue(out_tensor);
            return false;
        }
        int64_t dims[3] = { 0, 0, 0 };
        size_t ndims = 0;
        (void)ort_check(g_eng.api->GetDimensionsCount(info, &ndims));
        if (ndims == 3) (void)ort_check(g_eng.api->GetDimensions(info, dims, 3));
        g_eng.api->ReleaseTensorTypeAndShapeInfo(info);

        float *logits = NULL;
        st = g_eng.api->GetTensorMutableData(out_tensor, (void **)&logits);
        if (st || !logits || ndims != 3) {
            if (st) g_eng.api->ReleaseStatus(st);
            g_eng.api->ReleaseValue(out_tensor);
            return false;
        }

        int T = (int)dims[1];
        int C = (int)dims[2];
        for (int b = 0; b < bsz; b++) {
            int orig_idx = order[start + b];
            std::string text;
            double prob_sum = 0.0;
            int prob_cnt = 0;
            int prev_id = -1;

            const float *seq = logits + (size_t)b * T * C;
            for (int t = 0; t < T; t++) {
                const float *row = seq + (size_t)t * C;
                int best_id = 0;
                float best_val = row[0];
                for (int c = 1; c < C; c++) {
                    if (row[c] > best_val) { best_val = row[c]; best_id = c; }
                }
                if (best_id > 0 && best_id != prev_id && best_id < (int)dict.size()) {
                    text += dict[best_id];
                    prob_sum += best_val;
                    prob_cnt++;
                }
                prev_id = best_id;
            }
            out_texts[orig_idx] = std::move(text);
            out_scores[orig_idx] = prob_cnt > 0 ? (float)(prob_sum / prob_cnt) : 0.0f;
        }
        g_eng.api->ReleaseValue(out_tensor);
    }
    return true;
}

static std::string trim_utf8(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}

static bool has_hangul_utf8(const std::string &s)
{
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = 0;
        if (c < 0x80) { cp = c; i += 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) |
                 ((unsigned char)s[i + 2] & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c & 0x07) << 18) | (((unsigned char)s[i + 1] & 0x3F) << 12) |
                 (((unsigned char)s[i + 2] & 0x3F) << 6) | ((unsigned char)s[i + 3] & 0x3F);
            i += 4;
        } else {
            i += 1;
        }
        if ((cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0x3130 && cp <= 0x318F)) return true;
    }
    return false;
}

static bool choose_korean(float primary_score, const std::string &korean, float korean_score)
{
    if (trim_utf8(korean).empty()) return false;
    if (has_hangul_utf8(korean)) {
        return korean_score >= 0.80f && korean_score >= primary_score - 0.12f;
    }
    return korean_score >= 0.80f && korean_score > primary_score + 0.08f;
}

/* ---------- 色彩采样与表格/行排版 ---------- */

static void sample_background(const uint8_t *bgra, int w, int h, Region &reg)
{
    int l = std::clamp(reg.bounds[0], 0, w);
    int t = std::clamp(reg.bounds[1], 0, h);
    int r = std::clamp(reg.bounds[2], 0, w);
    int b = std::clamp(reg.bounds[3], 0, h);
    int pad = std::max(2, std::min(6, (b - t) / 3));

    /* 量化到 32x32x32 桶统计出现最多的背景色 */
    std::vector<std::array<uint8_t, 3>> samples;
    auto push_rect = [&](int x0, int y0, int x1, int y1) {
        for (int y = y0; y < y1; y++) {
            const uint8_t *row = bgra + (size_t)y * w * 4;
            for (int x = x0; x < x1; x++) {
                samples.push_back({ row[x * 4 + 2], row[x * 4 + 1], row[x * 4 + 0] });
            }
        }
    };
    if (t > 0) push_rect(l, std::max(0, t - pad), r, t);
    if (b < h) push_rect(l, b, r, std::min(h, b + pad));
    if (l > 0) push_rect(std::max(0, l - pad), t, l, b);
    if (r < w) push_rect(r, t, std::min(w, r + pad), b);
    if (samples.empty()) {
        reg.bg[0] = reg.bg[1] = reg.bg[2] = 32;
        return;
    }

    int counts[32 * 32 * 32] = {};
    int best_key = 0, best_cnt = 0;
    for (const auto &px : samples) {
        int key = ((px[0] >> 3) << 10) | ((px[1] >> 3) << 5) | (px[2] >> 3);
        int c = ++counts[key];
        if (c > best_cnt) { best_cnt = c; best_key = key; }
    }
    double sr = 0, sg = 0, sb = 0;
    int n = 0;
    for (const auto &px : samples) {
        int key = ((px[0] >> 3) << 10) | ((px[1] >> 3) << 5) | (px[2] >> 3);
        if (key == best_key) { sr += px[0]; sg += px[1]; sb += px[2]; n++; }
    }
    if (n > 0) {
        reg.bg[0] = std::clamp((int)std::round(sr / n), 0, 255);
        reg.bg[1] = std::clamp((int)std::round(sg / n), 0, 255);
        reg.bg[2] = std::clamp((int)std::round(sb / n), 0, 255);
    }
}

static void sample_foreground(const uint8_t *bgra, int w, int h, Region &reg)
{
    int l = std::clamp(reg.bounds[0], 0, w);
    int t = std::clamp(reg.bounds[1], 0, h);
    int r = std::clamp(reg.bounds[2], 0, w);
    int b = std::clamp(reg.bounds[3], 0, h);
    if (r <= l || b <= t) {
        reg.fg[0] = reg.fg[1] = reg.fg[2] = 255;
        return;
    }

    float bg_lum = reg.bg[0] * 0.299f + reg.bg[1] * 0.587f + reg.bg[2] * 0.114f;
    std::vector<float> dists;
    dists.reserve((size_t)(r - l) * (b - t));
    for (int y = t; y < b; y++) {
        const uint8_t *row = bgra + (size_t)y * w * 4;
        for (int x = l; x < r; x++) {
            float lum = row[x * 4 + 2] * 0.299f + row[x * 4 + 1] * 0.587f + row[x * 4 + 0] * 0.114f;
            dists.push_back(std::fabs(lum - bg_lum));
        }
    }
    std::vector<float> sorted = dists;
    size_t p75 = (size_t)((sorted.size() - 1) * 0.75);
    std::nth_element(sorted.begin(), sorted.begin() + p75, sorted.end());
    float thresh = std::max(18.0f, sorted[p75]);

    double sr = 0, sg = 0, sb = 0;
    int cnt = 0;
    size_t idx = 0;
    for (int y = t; y < b; y++) {
        const uint8_t *row = bgra + (size_t)y * w * 4;
        for (int x = l; x < r; x++, idx++) {
            if (dists[idx] >= thresh) {
                sr += row[x * 4 + 2];
                sg += row[x * 4 + 1];
                sb += row[x * 4 + 0];
                cnt++;
            }
        }
    }
    if (cnt == 0) {
        int v = (bg_lum < 128.0f) ? 255 : 16;
        reg.fg[0] = reg.fg[1] = reg.fg[2] = v;
    } else {
        reg.fg[0] = std::clamp((int)std::round(sr / cnt), 0, 255);
        reg.fg[1] = std::clamp((int)std::round(sg / cnt), 0, 255);
        reg.fg[2] = std::clamp((int)std::round(sb / cnt), 0, 255);
    }
}

static float vec_median(std::vector<float> v)
{
    if (v.empty()) return 0.0f;
    size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + m, v.end());
    float hi = v[m];
    if (v.size() & 1) return hi;
    float lo = *std::max_element(v.begin(), v.begin() + m);
    return 0.5f * (lo + hi);
}

static TableResult group_table(const std::vector<OcrLine> &lines, int w, int h, const uint8_t *bgra)
{
    TableResult empty;
    if (lines.size() < 6 || (int)lines.size() > MAX_LINES) return empty;
    for (const auto &ln : lines) {
        if (ln.right <= ln.left || ln.bottom <= ln.top) return empty;
    }

    std::vector<float> hs;
    hs.reserve(lines.size());
    for (const auto &ln : lines) hs.push_back((float)(ln.bottom - ln.top));
    float text_h = vec_median(hs);

    auto assemble = [&](const std::vector<float> &xcuts, const std::vector<float> &ycuts) -> TableResult {
        TableResult res;
        std::vector<float> xedges = { 0.0f };
        xedges.insert(xedges.end(), xcuts.begin(), xcuts.end());
        xedges.push_back((float)w);
        std::vector<float> yedges = { 0.0f };
        yedges.insert(yedges.end(), ycuts.begin(), ycuts.end());
        yedges.push_back((float)h);

        int ncols = (int)xedges.size() - 1;
        int nrows = (int)yedges.size() - 1;
        if (ncols < 2 || ncols > TABLE_MAX_COLS || nrows < 3) return res;

        std::vector<std::vector<std::vector<int>>> cells(nrows, std::vector<std::vector<int>>(ncols));
        for (int idx = 0; idx < (int)lines.size(); idx++) {
            const auto &ln = lines[idx];
            float mx = 0.5f * (ln.left + ln.right);
            float my = 0.5f * (ln.top + ln.bottom);
            int col = 0, row = 0;
            for (float c : xcuts) if (mx > c) col++;
            for (float c : ycuts) if (my > c) row++;
            if (ln.left < xedges[col] - 2.0f || ln.right > xedges[col + 1] + 2.0f ||
                ln.top  < yedges[row] - 2.0f || ln.bottom > yedges[row + 1] + 2.0f) {
                return res;
            }
            cells[row][col].push_back(idx);
        }

        int first = 0, last = nrows;
        auto row_has_any = [&](int r) {
            for (int c = 0; c < ncols; c++) if (!cells[r][c].empty()) return true;
            return false;
        };
        while (first < last && !row_has_any(first)) first++;
        while (last > first && !row_has_any(last - 1)) last--;
        int used_rows = last - first;
        if (used_rows < 3) return res;

        int full_rows = 0;
        for (int r = first; r < last; r++) {
            if (!row_has_any(r)) return res;
            bool all_ok = true;
            for (int c = 0; c < ncols; c++) if (cells[r][c].empty()) all_ok = false;
            if (all_ok) full_rows++;
        }
        if (full_rows < 3) return res;

        res.rows.resize(used_rows, std::vector<std::string>(ncols));
        res.regions.reserve((size_t)used_rows * ncols);
        for (int ri = 0; ri < used_rows; ri++) {
            int r = first + ri;
            for (int c = 0; c < ncols; c++) {
                auto &cell = cells[r][c];
                if (cell.empty()) { res.rows.clear(); return res; }
                std::sort(cell.begin(), cell.end(), [&](int a, int b) {
                    return lines[a].top < lines[b].top ||
                           (lines[a].top == lines[b].top && lines[a].left < lines[b].left);
                });
                std::string joined;
                int bx = lines[cell[0]].left, by = lines[cell[0]].top;
                int br = lines[cell[0]].right, bb = lines[cell[0]].bottom;
                for (size_t k = 0; k < cell.size(); k++) {
                    const auto &ln = lines[cell[k]];
                    if (k > 0) joined += "\n";
                    joined += ln.text;
                    if (ln.left < bx) bx = ln.left;
                    if (ln.top  < by) by = ln.top;
                    if (ln.right > br) br = ln.right;
                    if (ln.bottom > bb) bb = ln.bottom;
                }
                res.rows[ri][c] = std::move(joined);
                Region reg;
                reg.bounds[0] = bx; reg.bounds[1] = by; reg.bounds[2] = br; reg.bounds[3] = bb;
                reg.limit[0] = (int)xedges[c];     reg.limit[1] = (int)yedges[r];
                reg.limit[2] = (int)xedges[c + 1]; reg.limit[3] = (int)yedges[r + 1];
                reg.bg[0] = reg.bg[1] = reg.bg[2] = 32;
                reg.fg[0] = reg.fg[1] = reg.fg[2] = 255;
                reg.centered = (ri == 0);
                sample_background(bgra, w, h, reg);
                sample_foreground(bgra, w, h, reg);
                res.regions.push_back(reg);
            }
        }
        for (int c = 0; c < ncols; c++) {
            res.widths.push_back(std::max(1, (int)std::round(xedges[c + 1] - xedges[c])));
        }
        for (int r = first; r < last; r++) {
            res.heights.push_back(std::max(1, (int)std::round(yedges[r + 1] - yedges[r])));
        }
        res.valid = true;
        return res;
    };

    /* 1. 有线表格：沿扫描线统计相邻像素灰度差中位数，检测 1px 细网格线 */
    auto detect_rules = [&](bool vertical) -> std::vector<float> {
        int extent = vertical ? w : h;
        int other  = vertical ? h : w;
        int step = std::max(1, other / 256);
        std::vector<int> positions;
        std::vector<float> diffs;
        diffs.reserve(other / step + 2);

        for (int pos = 0; pos + 1 < extent; pos++) {
            diffs.clear();
            for (int s = 0; s < other; s += step) {
                const uint8_t *p1 = vertical ? (bgra + ((size_t)s * w + pos) * 4)
                                             : (bgra + ((size_t)pos * w + s) * 4);
                const uint8_t *p2 = vertical ? (p1 + 4) : (p1 + (size_t)w * 4);
                float g1 = (p1[0] + p1[1] + p1[2]) / 3.0f;
                float g2 = (p2[0] + p2[1] + p2[2]) / 3.0f;
                diffs.push_back(std::fabs(g2 - g1));
            }
            if (vec_median(diffs) >= 6.0f) positions.push_back(pos);
        }

        std::vector<std::vector<int>> clusters;
        for (int pos : positions) {
            if (!clusters.empty() && pos - clusters.back().back() <= 3) {
                clusters.back().push_back(pos);
            } else {
                clusters.push_back({ pos });
            }
        }
        std::vector<float> cuts;
        for (const auto &g : clusters) {
            float mid = (float)(g.front() + g.back() + 1) * 0.5f;
            if (mid > text_h * 0.5f && mid < (float)extent - text_h * 0.5f) {
                cuts.push_back(std::round(mid));
            }
        }
        return cuts;
    };

    auto xcuts = detect_rules(true);
    auto ycuts = detect_rules(false);
    if (xcuts.size() >= 1 && xcuts.size() <= 3 && ycuts.size() >= 2 && (int)ycuts.size() <= MAX_LINES) {
        TableResult t = assemble(xcuts, ycuts);
        if (t.valid) return t;
    }

    /* 2. 无线表格回退：按行带 + 列空白槽检测 */
    std::vector<int> ord(lines.size());
    std::iota(ord.begin(), ord.end(), 0);
    std::sort(ord.begin(), ord.end(), [&](int a, int b) {
        int sa = lines[a].top + lines[a].bottom;
        int sb = lines[b].top + lines[b].bottom;
        return sa < sb || (sa == sb && lines[a].left < lines[b].left);
    });
    std::vector<std::vector<int>> bands;
    for (int idx : ord) {
        float cy = 0.5f * (lines[idx].top + lines[idx].bottom);
        if (!bands.empty()) {
            std::vector<float> bc;
            for (int k : bands.back()) bc.push_back(0.5f * (lines[k].top + lines[k].bottom));
            if (std::fabs(cy - vec_median(bc)) <= text_h * 0.5f) {
                bands.back().push_back(idx);
                continue;
            }
        }
        bands.push_back({ idx });
    }
    if (bands.size() < 3) return empty;

    std::vector<std::pair<int, int>> spans;
    for (const auto &ln : lines) spans.push_back({ ln.left, ln.right });
    std::sort(spans.begin(), spans.end());
    std::vector<std::pair<int, int>> merged;
    for (auto &sp : spans) {
        if (!merged.empty() && sp.first <= merged.back().second) {
            if (sp.second > merged.back().second) merged.back().second = sp.second;
        } else {
            merged.push_back(sp);
        }
    }
    std::vector<std::pair<int, int>> gutters;
    for (size_t i = 0; i + 1 < merged.size(); i++) {
        int gap = merged[i + 1].first - merged[i].second;
        if ((float)gap >= std::max(10.0f, text_h * 0.8f)) {
            gutters.push_back({ merged[i].second, merged[i + 1].first });
        }
    }
    if (gutters.empty() || gutters.size() > 3) return empty;
    for (auto &g : gutters) {
        if ((float)(g.second - g.first) < text_h * 1.5f) return empty;
    }

    xcuts.clear();
    for (auto &g : gutters) xcuts.push_back(0.5f * (g.first + g.second));
    int ncols = (int)xcuts.size() + 1;
    std::vector<std::vector<float>> col_starts(ncols);
    for (const auto &band : bands) {
        std::vector<std::vector<int>> row(ncols);
        for (int idx : band) {
            float cx = 0.5f * (lines[idx].left + lines[idx].right);
            int c = 0;
            for (float cut : xcuts) if (cx > cut) c++;
            row[c].push_back(idx);
        }
        for (int c = 0; c < ncols; c++) {
            if (row[c].empty()) return empty;
            int min_l = lines[row[c][0]].left;
            for (int idx : row[c]) if (lines[idx].left < min_l) min_l = lines[idx].left;
            col_starts[c].push_back((float)min_l);
        }
    }
    for (const auto &starts : col_starts) {
        float anchor = vec_median(starts);
        int aligned = 0;
        for (float s : starts) {
            if (std::fabs(s - anchor) <= std::max(3.0f, text_h * 0.35f)) aligned++;
        }
        if (aligned < std::max(3, (int)starts.size() - 1)) return empty;
    }
    ycuts.clear();
    for (size_t i = 0; i + 1 < bands.size(); i++) {
        int max_b = lines[bands[i][0]].bottom;
        for (int k : bands[i]) if (lines[k].bottom > max_b) max_b = lines[k].bottom;
        int min_t = lines[bands[i + 1][0]].top;
        for (int k : bands[i + 1]) if (lines[k].top < min_t) min_t = lines[k].top;
        ycuts.push_back(0.5f * (max_b + min_t));
    }
    return assemble(xcuts, ycuts);
}

static std::vector<std::pair<int, int>> infer_columns(const std::vector<OcrLine> &lines, int w)
{
    if (lines.size() < 4) return { { 0, w } };
    std::vector<int> lefts;
    lefts.reserve(lines.size());
    for (const auto &ln : lines) lefts.push_back(ln.left);
    std::sort(lefts.begin(), lefts.end());

    std::vector<std::vector<int>> clusters;
    for (int l : lefts) {
        if (!clusters.empty() && l - clusters.back().back() <= 12) clusters.back().push_back(l);
        else clusters.push_back({ l });
    }
    std::vector<int> anchors;
    for (const auto &cl : clusters) {
        if (cl.size() >= 2) {
            int sum = 0;
            for (int v : cl) sum += v;
            anchors.push_back((int)std::round((double)sum / (double)cl.size()));
        }
    }
    if (anchors.size() < 2 || (int)anchors.size() > TABLE_MAX_COLS) return { { 0, w } };
    for (size_t i = 0; i + 1 < anchors.size(); i++) {
        if ((float)(anchors[i + 1] - anchors[i]) < std::max(80.0f, (float)w * 0.10f)) {
            return { { 0, w } };
        }
    }
    std::vector<std::pair<int, int>> cols;
    int prev = 0;
    for (size_t i = 1; i < anchors.size(); i++) {
        cols.push_back({ prev, anchors[i] });
        prev = anchors[i];
    }
    cols.push_back({ prev, w });
    return cols;
}

static TableResult line_table(const std::vector<OcrLine> &lines, int w, int h, const uint8_t *bgra)
{
    TableResult res;
    if (lines.empty()) return res;

    auto cols = infer_columns(lines, w);
    std::vector<int> line_col(lines.size(), 0);
    for (size_t i = 0; i < lines.size(); i++) {
        float cx = 0.5f * (lines[i].left + lines[i].right);
        int best = 0;
        float best_d = 1e30f;
        for (size_t c = 0; c < cols.size(); c++) {
            float d = std::fabs(cx - 0.5f * (cols[c].first + cols[c].second));
            if (d < best_d) { best_d = d; best = (int)c; }
        }
        line_col[i] = best;
    }

    /* 同列同行内按水平中点隔离并排文本 */
    std::vector<std::pair<int, int>> hlimits(lines.size());
    for (size_t i = 0; i < lines.size(); i++) {
        int col = line_col[i];
        int lim_l = cols[col].first;
        int lim_r = cols[col].second;
        int hi = std::max(1, lines[i].bottom - lines[i].top);
        for (size_t j = 0; j < lines.size(); j++) {
            if (i == j || line_col[j] != col) continue;
            int ov_y = std::min(lines[i].bottom, lines[j].bottom) - std::max(lines[i].top, lines[j].top);
            int hj = std::max(1, lines[j].bottom - lines[j].top);
            if ((float)ov_y <= (float)std::min(hi, hj) * 0.35f) continue;
            if (lines[j].right <= lines[i].left + 2) {
                lim_l = std::max(lim_l, (lines[j].right + lines[i].left) / 2);
            } else if (lines[j].left >= lines[i].right - 2) {
                lim_r = std::min(lim_r, (lines[i].right + lines[j].left) / 2);
            }
        }
        lim_l = std::min(lim_l, lines[i].left);
        lim_r = std::max(lim_r, lines[i].right);
        hlimits[i] = { lim_l, lim_r };
    }

    res.widths.push_back(w);
    res.rows.reserve(lines.size());
    res.heights.reserve(lines.size());
    res.regions.reserve(lines.size());

    for (size_t i = 0; i < lines.size(); i++) {
        const auto &ln = lines[i];
        int line_h = std::max(1, ln.bottom - ln.top);
        res.heights.push_back(line_h);
        res.rows.push_back({ ln.text });

        int lim_l = hlimits[i].first, lim_r = hlimits[i].second;
        int v_slack = std::max(4, (int)std::round(line_h * 0.6f));
        int lim_t = std::max(0, ln.top - v_slack);
        int lim_b = std::min(h, ln.bottom + v_slack);
        for (size_t j = 0; j < lines.size(); j++) {
            if (i == j) continue;
            if (std::min(lim_r, hlimits[j].second) <= std::max(lim_l, hlimits[j].first)) continue;
            if (lines[j].bottom <= ln.top + 2) {
                lim_t = std::max(lim_t, (lines[j].bottom + ln.top) / 2);
            } else if (lines[j].top >= ln.bottom - 2) {
                lim_b = std::min(lim_b, (ln.bottom + lines[j].top) / 2);
            }
        }
        lim_t = std::min(lim_t, ln.top);
        lim_b = std::max(lim_b, ln.bottom);

        int col = line_col[i];
        int col_l = cols[col].first, col_r = cols[col].second;
        int col_w = col_r - col_l;
        float center = 0.5f * (ln.left + ln.right);
        float tol = std::max(8.0f, (float)(cols.size() > 1 ? col_w : w) * 0.10f);
        bool centered = std::fabs(center - 0.5f * (col_l + col_r)) <= tol;
        if (cols.size() > 1) {
            centered = centered &&
                       (float)(ln.left - col_l) > (float)col_w * 0.12f &&
                       (float)(ln.right - ln.left) < (float)col_w * 0.78f;
        }

        Region reg;
        reg.bounds[0] = ln.left; reg.bounds[1] = ln.top;
        reg.bounds[2] = ln.right; reg.bounds[3] = ln.bottom;
        reg.limit[0] = lim_l; reg.limit[1] = lim_t;
        reg.limit[2] = lim_r; reg.limit[3] = lim_b;
        reg.bg[0] = reg.bg[1] = reg.bg[2] = 32;
        reg.fg[0] = reg.fg[1] = reg.fg[2] = 255;
        reg.centered = centered;
        sample_background(bgra, w, h, reg);
        sample_foreground(bgra, w, h, reg);
        res.regions.push_back(reg);
    }
    res.valid = true;
    return res;
}

static cJSON *table_to_json(const TableResult &t)
{
    if (!t.valid) return NULL;
    cJSON *root = cJSON_CreateObject();
    cJSON *rows = cJSON_AddArrayToObject(root, "rows");
    for (const auto &r : t.rows) {
        cJSON *arr = cJSON_CreateArray();
        for (const auto &cell : r) cJSON_AddItemToArray(arr, cJSON_CreateString(cell.c_str()));
        cJSON_AddItemToArray(rows, arr);
    }
    cJSON *widths = cJSON_AddArrayToObject(root, "widths");
    for (int v : t.widths) cJSON_AddItemToArray(widths, cJSON_CreateNumber(v));
    cJSON *heights = cJSON_AddArrayToObject(root, "heights");
    for (int v : t.heights) cJSON_AddItemToArray(heights, cJSON_CreateNumber(v));
    cJSON *regions = cJSON_AddArrayToObject(root, "regions");
    for (const auto &reg : t.regions) {
        cJSON *obj = cJSON_CreateObject();
        cJSON *b = cJSON_AddArrayToObject(obj, "bounds");
        cJSON *l = cJSON_AddArrayToObject(obj, "limit");
        for (int k = 0; k < 4; k++) {
            cJSON_AddItemToArray(b, cJSON_CreateNumber(reg.bounds[k]));
            cJSON_AddItemToArray(l, cJSON_CreateNumber(reg.limit[k]));
        }
        cJSON *bg = cJSON_AddArrayToObject(obj, "background");
        cJSON *fg = cJSON_AddArrayToObject(obj, "foreground");
        for (int k = 0; k < 3; k++) {
            cJSON_AddItemToArray(bg, cJSON_CreateNumber(reg.bg[k]));
            cJSON_AddItemToArray(fg, cJSON_CreateNumber(reg.fg[k]));
        }
        cJSON_AddBoolToObject(obj, "centered", reg.centered);
        cJSON_AddItemToArray(regions, obj);
    }
    return root;
}

static BOOL set_error(OcrResult *out, const wchar_t *msg)
{
    size_t n = wcslen(msg) + 1;
    out->error = (wchar_t *)heap_alloc(n * sizeof(wchar_t));
    if (out->error) wstr_copy(out->error, n, msg);
    return FALSE;
}

} /* anonymous namespace */

extern "C" {

void ocr_preload(const wchar_t *exe_dir)
{
    ensure_lock();
    if (!exe_dir || swprintf_s(g_eng.dir, MAX_PATH, L"%ls\\ocr", exe_dir) < 0) {
        g_eng.dir[0] = 0;
        return;
    }
    if (g_eng.preload_thread == NULL) {
        g_eng.preload_thread = CreateThread(NULL, 0, preload_thread_proc, NULL, 0, NULL);
        if (g_eng.preload_thread) {
            LOG_INFO("ocr", L"原生 PaddleOCR 后台预热已启动");
        }
    }
}

BOOL ocr_recognize(const ImageBuffer *image, OcrResult *out)
{
    if (!out) return FALSE;
    memset(out, 0, sizeof(*out));

    if (!image || !image->bits || image->width <= 0 || image->height <= 0 ||
        image->width > MAX_DIMENSION || image->height > MAX_DIMENSION ||
        (size_t)image->width * (size_t)image->height > MAX_PIXELS ||
        image->stride != image->width * 4) {
        return set_error(out, L"选区过大或无效，请缩小选区后重试。");
    }

    ensure_lock();
    ULONGLONG t0 = GetTickCount64();

    EnterCriticalSection(&g_eng.lock);
    if (!init_engine_locked()) {
        std::wstring err = g_eng.init_error.empty()
                           ? L"PaddleOCR 初始化失败，请检查本地 OCR 文件。截图未上传。"
                           : g_eng.init_error;
        LeaveCriticalSection(&g_eng.lock);
        return set_error(out, err.c_str());
    }

    const uint8_t *bgra = (const uint8_t *)image->bits;
    int w = image->width, h = image->height;

    std::vector<OcrBox> boxes;
    if (!run_detector(bgra, w, h, boxes)) {
        LeaveCriticalSection(&g_eng.lock);
        return set_error(out, L"本地 OCR 文本检测失败，请重试。");
    }
    if ((int)boxes.size() > MAX_LINES) {
        LeaveCriticalSection(&g_eng.lock);
        return set_error(out, L"截图文字行过多，请缩小选区。");
    }

    std::vector<OcrLine> lines;
    if (!boxes.empty()) {
        std::vector<CropImg> crops;
        crops.reserve(boxes.size());
        for (const auto &b : boxes) crops.push_back(crop_quad(bgra, w, h, b));

        std::vector<int> all_idx(crops.size());
        std::iota(all_idx.begin(), all_idx.end(), 0);
        std::vector<std::string> texts(crops.size());
        std::vector<float> scores(crops.size(), 0.0f);

        if (!run_rec_batch(g_eng.multi_sess, g_eng.multi_in, g_eng.multi_out,
                           g_eng.multi_dict, crops, all_idx, texts, scores)) {
            LeaveCriticalSection(&g_eng.lock);
            return set_error(out, L"本地 OCR 文本识别失败，请重试。");
        }

        std::vector<int> uncertain;
        for (size_t i = 0; i < crops.size(); i++) {
            std::string trimmed = trim_utf8(texts[i]);
            if (scores[i] < RETRY_SCORE || trimmed.empty() || trimmed != texts[i]) {
                uncertain.push_back((int)i);
            }
        }
        if (!uncertain.empty()) {
            std::vector<std::string> k_texts(crops.size());
            std::vector<float> k_scores(crops.size(), 0.0f);
            if (run_rec_batch(g_eng.korean_sess, g_eng.korean_in, g_eng.korean_out,
                              g_eng.korean_dict, crops, uncertain, k_texts, k_scores)) {
                for (int idx : uncertain) {
                    if (choose_korean(scores[idx], k_texts[idx], k_scores[idx])) {
                        texts[idx] = std::move(k_texts[idx]);
                        scores[idx] = k_scores[idx];
                    }
                }
            }
        }

        for (size_t i = 0; i < boxes.size(); i++) {
            std::string t = trim_utf8(texts[i]);
            if (t.empty() || scores[i] < MIN_SCORE) continue;
            OcrLine ln;
            ln.text = std::move(t);
            ln.left = w - 1; ln.top = h - 1; ln.right = 0; ln.bottom = 0;
            for (int k = 0; k < 4; k++) {
                int x = std::clamp((int)std::round(boxes[i].p[k].x), 0, w - 1);
                int y = std::clamp((int)std::round(boxes[i].p[k].y), 0, h - 1);
                ln.box[k][0] = x;
                ln.box[k][1] = y;
                if (x < ln.left) ln.left = x;
                if (x > ln.right) ln.right = x;
                if (y < ln.top) ln.top = y;
                if (y > ln.bottom) ln.bottom = y;
            }
            lines.push_back(std::move(ln));
        }
    }
    LeaveCriticalSection(&g_eng.lock);

    std::string full_text;
    cJSON *j_lines = cJSON_CreateArray();
    for (size_t i = 0; i < lines.size(); i++) {
        if (i > 0) full_text += "\n";
        full_text += lines[i].text;
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "text", lines[i].text.c_str());
        cJSON *j_box = cJSON_AddArrayToObject(item, "box");
        for (int k = 0; k < 4; k++) {
            cJSON *pt = cJSON_CreateArray();
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(lines[i].box[k][0]));
            cJSON_AddItemToArray(pt, cJSON_CreateNumber(lines[i].box[k][1]));
            cJSON_AddItemToArray(j_box, pt);
        }
        cJSON_AddItemToArray(j_lines, item);
    }

    TableResult table = group_table(lines, w, h, bgra);
    if (!table.valid) table = line_table(lines, w, h, bgra);

    out->text = u8_to_u16(full_text.c_str());
    out->lines = j_lines;
    out->table = table.valid ? table_to_json(table) : NULL;

    if (!out->text) {
        ocr_result_free(out);
        return set_error(out, L"无法读取 PaddleOCR 结果，请重试。");
    }

    LOG_INFO("ocr", L"原生 OCR 完成：%zu 行，%llu ms", lines.size(), GetTickCount64() - t0);
    return TRUE;
}

void ocr_result_free(OcrResult *out)
{
    if (!out) return;
    heap_free(out->text);
    heap_free(out->error);
    cJSON_Delete(out->lines);
    cJSON_Delete(out->table);
    memset(out, 0, sizeof(*out));
}

void ocr_stop(void)
{
    if (!g_eng.lock_init) return;
    if (g_eng.preload_thread) {
        WaitForSingleObject(g_eng.preload_thread, 10000);
        CloseHandle(g_eng.preload_thread);
        g_eng.preload_thread = NULL;
    }
    EnterCriticalSection(&g_eng.lock);
    release_engine_locked();
    LeaveCriticalSection(&g_eng.lock);
}

static bool render_test_dib(int w, int h, COLORREF bg,
                            void (*paint_fn)(HDC, int, int),
                            ImageBuffer *out)
{
    if (!image_create(out, w, h)) return false;
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!bmp || !bits) { image_free(out); return false; }

    HDC dc = CreateCompatibleDC(NULL);
    HGDIOBJ old = SelectObject(dc, bmp);
    RECT rc = { 0, 0, w, h };
    HBRUSH br = CreateSolidBrush(bg);
    FillRect(dc, &rc, br);
    DeleteObject(br);
    SetBkMode(dc, TRANSPARENT);
    paint_fn(dc, w, h);
    GdiFlush();
    memcpy(out->bits, bits, (size_t)out->stride * (size_t)h);

    SelectObject(dc, old);
    DeleteDC(dc);
    DeleteObject(bmp);
    return true;
}

static void paint_selftest_table(HDC dc, int w, int h)
{
    HPEN vpen = CreatePen(PS_SOLID, 1, RGB(110, 110, 110));
    HPEN hpen = CreatePen(PS_SOLID, 1, RGB(55, 55, 55));
    HGDIOBJ op = SelectObject(dc, vpen);
    MoveToEx(dc, 160, 0, NULL); LineTo(dc, 160, h);
    SelectObject(dc, hpen);
    for (int y = 40; y < h; y += 40) { MoveToEx(dc, 0, y, NULL); LineTo(dc, w, y); }
    SelectObject(dc, op);
    DeleteObject(vpen); DeleteObject(hpen);

    HFONT font = CreateFontW(-18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, font);
    SetTextColor(dc, RGB(235, 235, 235));
    const wchar_t *rows[4][2] = {
        { L"Key",    L"Description" },
        { L"Escape", L"Close the current window." },
        { L"Enter",  L"Confirm the selected action." },
        { L"Space",  L"Pause or resume playback." }
    };
    for (int r = 0; r < 4; r++) {
        TextOutW(dc, r == 0 ? 60 : 16, r * 40 + 10, rows[r][0], (int)wcslen(rows[r][0]));
        TextOutW(dc, r == 0 ? 310 : 176, r * 40 + 10, rows[r][1], (int)wcslen(rows[r][1]));
    }
    SelectObject(dc, of);
    DeleteObject(font);
}

static void paint_selftest_multilang(HDC dc, int w, int h)
{
    (void)w; (void)h;
    HFONT font = CreateFontW(-22, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ of = SelectObject(dc, font);
    SetTextColor(dc, RGB(240, 240, 240));
    const wchar_t *l1 = L"Hello World 2026";
    const wchar_t *l2 = L"\u8a2d\u5b9a\u3092\u958b\u304f"; /* 設定を開く */
    const wchar_t *l3 = L"\uc124\uc815 \uc5f4\uae30";       /* 설정 열기 */
    TextOutW(dc, 24, 24,  l1, (int)wcslen(l1));
    TextOutW(dc, 24, 72,  l2, (int)wcslen(l2));
    TextOutW(dc, 24, 120, l3, (int)wcslen(l3));
    SelectObject(dc, of);
    DeleteObject(font);
}

BOOL ocr_selftest(const wchar_t *exe_dir)
{
    ensure_lock();
    if (!exe_dir || swprintf_s(g_eng.dir, MAX_PATH, L"%ls\\ocr", exe_dir) < 0) return FALSE;

    BOOL ok = TRUE;
    ImageBuffer img1 = {}, img2 = {};
    if (!render_test_dib(560, 164, RGB(35, 35, 35), paint_selftest_table, &img1)) return FALSE;
    OcrResult r1 = {};
    if (!ocr_recognize(&img1, &r1)) {
        LOG_ERR("ocr-test", L"表格图识别失败：%ls", r1.error ? r1.error : L"未知错误");
        ok = FALSE;
    } else {
        LOG_INFO("ocr-test", L"表格图文本：\n%ls", r1.text);
        if (!wcsstr(r1.text, L"Escape") || !wcsstr(r1.text, L"Confirm")) {
            LOG_ERR("ocr-test", L"表格图缺少预期英文关键字");
            ok = FALSE;
        }
        const cJSON *widths = r1.table ? cJSON_GetObjectItemCaseSensitive(r1.table, "widths") : NULL;
        const cJSON *rows   = r1.table ? cJSON_GetObjectItemCaseSensitive(r1.table, "rows")   : NULL;
        if (!cJSON_IsArray(widths) || cJSON_GetArraySize(widths) != 2 ||
            !cJSON_IsArray(rows)   || cJSON_GetArraySize(rows)   != 4) {
            LOG_ERR("ocr-test", L"表格结构未通过：cols=%d rows=%d",
                    widths ? cJSON_GetArraySize(widths) : -1,
                    rows   ? cJSON_GetArraySize(rows)   : -1);
            ok = FALSE;
        }
    }
    ocr_result_free(&r1);
    image_free(&img1);

    if (ok && render_test_dib(420, 180, RGB(30, 30, 30), paint_selftest_multilang, &img2)) {
        OcrResult r2 = {};
        if (!ocr_recognize(&img2, &r2)) {
            LOG_ERR("ocr-test", L"多语言图识别失败：%ls", r2.error ? r2.error : L"未知错误");
            ok = FALSE;
        } else {
            LOG_INFO("ocr-test", L"多语言图文本：\n%ls", r2.text);
            if (!wcsstr(r2.text, L"Hello") || !wcsstr(r2.text, L"\u8a2d\u5b9a") ||
                !wcsstr(r2.text, L"\uc124\uc815")) {
                LOG_ERR("ocr-test", L"多语言图缺少预期英/日/韩文本");
                ok = FALSE;
            }
        }
        ocr_result_free(&r2);
        image_free(&img2);
    }

    ocr_stop();
    LOG_INFO("ocr-test", L"原生 OCR 自测%ls", ok ? L"通过" : L"失败");
    return ok;
}

} /* extern "C" */
