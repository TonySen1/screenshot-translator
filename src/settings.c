/* settings.c —— 设置窗口
 *
 * 全部使用系统原生控件（EDIT / BUTTON / STATIC / msctls_trackbar32），
 * 不自绘：输入法、选区、光标、无障碍都由系统提供。
 *
 * 模态靠"禁用 owner + 内层消息循环"实现，Tab / Enter / ESC 交给
 * IsDialogMessage，行为与标准对话框一致。
 *
 * 网络操作（测试服务、拉取模型列表）放在工作线程里，界面不卡。
 */
#include "settings.h"
#include "app.h"
#include "deepl.h"
#include "providers.h"
#include "youdao.h"
#include "hotkey.h"
#include "overlay_gdiplus.h"
#include "translator.h"
#include "util.h"

#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define SETTINGS_CLASS L"ScreenshotTranslatorSettings"

/* 控件 ID。每个字段只有一份：切提供商时按 providers.c 里的注册表重填，
   不再为 DeepL / OpenAI 各留一行专用控件。 */
enum {
    IDC_SEC_SERVICE = 100,
    IDC_LBL_PROVIDER,
    IDC_COMBO_PROVIDER,
    IDC_LBL_BASE,
    IDC_EDIT_BASE,
    IDC_BTN_TEST,
    IDC_LBL_KEY,
    IDC_EDIT_KEY,
    IDC_BTN_KEY_PAGE,
    IDC_LBL_MODEL,
    IDC_EDIT_MODEL,
    IDC_BTN_MODELS,
    IDC_LBL_PROVIDER_HINT,
    IDC_LBL_LANG,
    IDC_EDIT_LANG,

    IDC_SEC_HOTKEY,
    IDC_LBL_HOTKEY,
    IDC_EDIT_HOTKEY,
    IDC_LBL_EXITKEY,
    IDC_EDIT_EXITKEY,
    IDC_LBL_HINT,

    IDC_LBL_STATUS,
    IDC_BTN_SAVE,
    IDC_BTN_CANCEL
};

#define STATUS_INFO  0
#define STATUS_OK    1
#define STATUS_ERR   2

#define FIELD_BOX_MAX 6

typedef struct FieldBox {
    int  edit_id;
    RECT rect;
    BOOL visible;
} FieldBox;

/* 工作线程 -> 窗口的私有消息 */
#define WM_SETTINGS_NET_DONE (WM_APP + 20)

#define NET_NONE     0
#define NET_TEST     1
#define NET_MODELS   2

typedef struct NetJob {
    int        kind;
    HWND       hwnd;        /* 结果投递目标 */
    wchar_t   *provider;    /* 按下按钮时选中的提供商 */
    wchar_t   *base_url;
    wchar_t   *api_key;
    wchar_t   *model;
    wchar_t   *target_language;
    int        timeout_sec;
} NetJob;

typedef struct NetResult {
    int      kind;
    wchar_t *provider;      /* 回显用：哪个提供商的结果 */
    wchar_t *text;          /* 成功：模型列表（换行分隔） */
    wchar_t *error;         /* 失败：中文原因 */
} NetResult;

typedef struct SettingsState {
    HWND    hwnd;
    HWND    owner;
    HWND    picker;          /* 模型选择窗；非空表示它正开着 */
    UINT    dpi;
    HFONT   font;
    HFONT   section_font;
    HFONT   small_font;

    Config  edited;
    BOOL    saved;
    BOOL    done;

    int     client_w;
    int     client_h;

    /* 正在录制快捷键：0 = 没在录，否则是对应的编辑框 ID */
    int     recording_id;

    /* 网络请求进行中，防止重复点击 */
    BOOL    net_busy;
    HANDLE  net_thread;

    /* 当前编辑框里这组值属于哪个提供商，以及各提供商自己的草稿。
       来回切提供商时把输入搬进搬出，已填的密钥不会互相覆盖。 */
    wchar_t shown_provider[32];
    wchar_t draft_deepl_key[512];
    wchar_t draft_openai_key[512];
    wchar_t draft_youdao_key[512];
    wchar_t draft_openai_base[512];
    wchar_t draft_openai_model[128];

    /* 主题画刷，窗口销毁时释放 */
    HBRUSH  bg_brush;
    HBRUSH  field_brush;
    HBRUSH  readonly_brush;

    /* 自定义绘制状态：圆角输入框外框、分隔线、悬停按钮、状态语义色 */
    FieldBox field_boxes[FIELD_BOX_MAX];
    int      field_box_count;
    int      focused_edit_id;
    int      hover_btn_id;
    int      divider1_y;
    int      divider2_y;
    int      footer_btn_y;
    int      footer_btn_h;
    int      status_kind;

    /* 底部 GitHub 图标尺寸与热区（客户区坐标） */
    int     footer_icon;
    RECT    footer_icon_rect;
    RECT    footer_text_rect;
    BOOL    footer_hover;
    BOOL    tracking_mouse;
} SettingsState;

static SettingsState g_st;
static BOOL g_class_ready = FALSE;

/* ---------- 工具 ---------- */

static int scale(int value)
{
    UINT dpi = g_st.dpi ? g_st.dpi : 96;
    return MulDiv(value, (int)dpi, 96);
}

static HFONT make_font_styled(UINT dpi, int pt_x10, int weight)
{
    NONCLIENTMETRICSW ncm;
    memset(&ncm, 0, sizeof(ncm));
    ncm.cbSize = sizeof(ncm);

    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ncm.lfMessageFont.lfHeight = -MulDiv(pt_x10, (int)dpi, 720);
        if (weight > 0) ncm.lfMessageFont.lfWeight = weight;
        return CreateFontIndirectW(&ncm.lfMessageFont);
    }
    return (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}

static HFONT make_ui_font(UINT dpi)
{
    return make_font_styled(dpi, 90, 0);
}

static LRESULT CALLBACK hover_btn_proc(HWND hwnd, UINT msg,
                                       WPARAM wparam, LPARAM lparam,
                                       UINT_PTR id_subclass, DWORD_PTR ref)
{
    (void)id_subclass;
    (void)ref;

    switch (msg) {
    case WM_MOUSEMOVE: {
        int id = GetDlgCtrlID(hwnd);
        if (g_st.hover_btn_id != id) {
            g_st.hover_btn_id = id;
            InvalidateRect(hwnd, NULL, FALSE);
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            TrackMouseEvent(&tme);
        }
        break;
    }
    case WM_MOUSELEAVE:
        if (g_st.hover_btn_id == GetDlgCtrlID(hwnd)) {
            g_st.hover_btn_id = 0;
            InvalidateRect(hwnd, NULL, FALSE);
        }
        break;
    case WM_SETCURSOR:
        if (IsWindowEnabled(hwnd)) {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
        break;
    default:
        break;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

static HWND add_control(HWND parent, const wchar_t *cls, const wchar_t *text,
                        DWORD style, int x, int y, int w, int h, int id)
{
    HWND control = CreateWindowExW(
        0, cls, text,
        WS_CHILD | WS_VISIBLE | style,
        x, y, w, h,
        parent, (HMENU)(INT_PTR)id, g_app.instance, NULL);
    if (control != NULL) {
        if (g_st.font != NULL) {
            SendMessageW(control, WM_SETFONT, (WPARAM)g_st.font, TRUE);
        }
        dark_mode_apply_control(control);
        if (_wcsicmp(cls, L"BUTTON") == 0 && (style & BS_OWNERDRAW)) {
            SetWindowSubclass(control, hover_btn_proc, 2, 0);
        }
    }
    return control;
}

static void get_edit_text(int id, wchar_t *out, size_t count)
{
    if (out == NULL || count == 0) return;
    out[0] = 0;
    HWND edit = GetDlgItem(g_st.hwnd, id);
    if (edit != NULL) GetWindowTextW(edit, out, (int)count);
}

/* 去掉首尾空白，就地修改；返回新起点 */
static wchar_t *trim_in_place(wchar_t *text)
{
    if (text == NULL) return NULL;
    while (*text == L' ' || *text == L'\t') text++;
    wchar_t *end = text + wcslen(text);
    while (end > text && (end[-1] == L' ' || end[-1] == L'\t')) *--end = 0;
    return text;
}

static void set_status_kind(const wchar_t *text, int kind)
{
    g_st.status_kind = kind;
    SetDlgItemTextW(g_st.hwnd, IDC_LBL_STATUS, text ? text : L"");
    HWND st = GetDlgItem(g_st.hwnd, IDC_LBL_STATUS);
    if (st != NULL) InvalidateRect(st, NULL, TRUE);
}

static void set_status(const wchar_t *text)
{
    set_status_kind(text, STATUS_INFO);
}

static void set_status_ok(const wchar_t *text)
{
    set_status_kind(text, STATUS_OK);
}

static void set_status_err(const wchar_t *text)
{
    set_status_kind(text, STATUS_ERR);
}

static void invalidate_field_box(int edit_id)
{
    if (g_st.hwnd == NULL) return;
    for (int i = 0; i < g_st.field_box_count; i++) {
        if (g_st.field_boxes[i].edit_id == edit_id) {
            RECT r = g_st.field_boxes[i].rect;
            InflateRect(&r, 2, 2);
            InvalidateRect(g_st.hwnd, &r, TRUE);
            return;
        }
    }
}

static void draw_owner_button(const DRAWITEMSTRUCT *dis, BOOL primary, BOOL hovered)
{
    if (dis == NULL || dis->hDC == NULL) return;

    HDC dc = dis->hDC;
    RECT rc = dis->rcItem;
    BOOL dark     = dark_mode_is_enabled();
    BOOL disabled = (dis->itemState & ODS_DISABLED) != 0;
    BOOL pressed  = (dis->itemState & ODS_SELECTED) != 0;
    BOOL focused  = (dis->itemState & ODS_FOCUS) != 0;

    /* 先用窗口底色清角，避免圆角外露出残影 */
    HBRUSH bg = dark ? g_st.bg_brush : GetSysColorBrush(COLOR_BTNFACE);
    if (bg != NULL) FillRect(dc, &rc, bg);

    unsigned int fill_argb, border_argb;
    COLORREF text_col;

    if (primary) {
        if (disabled) {
            fill_argb   = dark ? 0xFF2B2B2Bu : 0xFFDCDCDCu;
            border_argb = dark ? 0xFF383838u : 0xFFC8C8C8u;
            text_col    = dark ? RGB(0x70, 0x70, 0x70) : RGB(0x88, 0x88, 0x88);
        } else if (pressed) {
            fill_argb   = dark ? 0xFF005FA8u : 0xFF005299u;
            border_argb = dark ? 0xFF006FC4u : 0xFF004A8Au;
            text_col    = RGB(0xFF, 0xFF, 0xFF);
        } else if (hovered) {
            fill_argb   = dark ? 0xFF1A86D9u : 0xFF1574C4u;
            border_argb = dark ? 0xFF3B9CE6u : 0xFF0F65ADu;
            text_col    = RGB(0xFF, 0xFF, 0xFF);
        } else {
            fill_argb   = dark ? 0xFF0078D4u : 0xFF0067C0u;
            border_argb = focused ? (dark ? 0xFF60CDFFu : 0xFF003F75u)
                                  : (dark ? 0xFF1A8CE5u : 0xFF005A9Eu);
            text_col    = RGB(0xFF, 0xFF, 0xFF);
        }
    } else {
        if (disabled) {
            fill_argb   = dark ? 0xFF242424u : 0xFFEFEFEFu;
            border_argb = dark ? 0xFF303030u : 0xFFD8D8D8u;
            text_col    = dark ? RGB(0x66, 0x66, 0x66) : RGB(0x9A, 0x9A, 0x9A);
        } else if (pressed) {
            fill_argb   = dark ? 0xFF252525u : 0xFFE5E5E5u;
            border_argb = dark ? 0xFF404040u : 0xFFB8B8B8u;
            text_col    = dark ? RGB(0xD8, 0xD8, 0xD8) : RGB(0x1E, 0x1E, 0x1E);
        } else if (hovered) {
            fill_argb   = dark ? 0xFF383838u : 0xFFF5F5F5u;
            border_argb = dark ? 0xFF525252u : 0xFFB4B4B4u;
            text_col    = dark ? RGB(0xF5, 0xF5, 0xF5) : RGB(0x11, 0x11, 0x11);
        } else {
            fill_argb   = dark ? 0xFF2D2D2Du : 0xFFFFFFFFu;
            border_argb = focused ? (dark ? 0xFF4CC2FFu : 0xFF0067C0u)
                                  : (dark ? 0xFF434343u : 0xFFC8C8C8u);
            text_col    = dark ? RGB(0xE8, 0xE8, 0xE8) : RGB(0x1E, 0x1E, 0x1E);
        }
    }

    int radius = scale(5);
    gdiplus_draw_round_box(dc, rc.left, rc.top, rc.right - rc.left,
                           rc.bottom - rc.top, radius, fill_argb, border_argb);

    wchar_t label[64] = L"";
    GetWindowTextW(dis->hwndItem, label, 64);

    HFONT old_font = NULL;
    HFONT btn_font = (HFONT)SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0);
    if (btn_font != NULL) old_font = (HFONT)SelectObject(dc, btn_font);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text_col);
    RECT tr = rc;
    if (pressed) OffsetRect(&tr, 0, 1);
    DrawTextW(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (old_font != NULL) SelectObject(dc, old_font);
}

/* 复制一份宽字符串（跨线程传参用，必须有自己的副本） */
static wchar_t *dup_wstr(const wchar_t *src)
{
    if (src == NULL) return NULL;
    size_t bytes = (wcslen(src) + 1) * sizeof(wchar_t);
    wchar_t *out = (wchar_t *)heap_alloc(bytes);
    if (out != NULL) memcpy(out, src, bytes);
    return out;
}

/* 把编辑框里的值读出来（去掉空白）。返回 FALSE 表示空。 */
static BOOL read_trimmed(int id, wchar_t *buffer, size_t count)
{
    get_edit_text(id, buffer, count);
    wchar_t *trimmed = trim_in_place(buffer);
    if (trimmed != buffer) {
        memmove(buffer, trimmed, (wcslen(trimmed) + 1) * sizeof(wchar_t));
    }
    return buffer[0] != 0;
}


/* ---------- 快捷键录制 ---------- */

static BOOL is_modifier_vk(UINT vk)
{
    return vk == VK_CONTROL || vk == VK_MENU || vk == VK_SHIFT ||
           vk == VK_LWIN || vk == VK_RWIN;
}

/* 编辑框子类化（始终安装）：
 *   - 拿到焦点 -> 通知父窗口进入录制
 *   - 录制期间吞掉字符，把按键转发给父窗口（否则 EDIT 自己吃掉 WM_KEYDOWN）
 * 不在 start_recording 里装子类，是为了让"获得焦点"这个事件本身能被看到。 */
static LRESULT CALLBACK hotkey_edit_proc(HWND hwnd, UINT msg,
                                         WPARAM wparam, LPARAM lparam,
                                         UINT_PTR id_subclass, DWORD_PTR ref)
{
    (void)id_subclass;
    (void)ref;

    switch (msg) {
    case WM_SETFOCUS:
        PostMessageW(g_st.hwnd, WM_APP + 21, (WPARAM)GetDlgCtrlID(hwnd), 0);
        break;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (g_st.recording_id != 0) {
            SendMessageW(g_st.hwnd, msg, wparam, lparam);
            return 0;
        }
        break;

    case WM_CHAR:
    case WM_SYSCHAR:
        if (g_st.recording_id != 0) return 0;   /* 录制期间不要塞字符 */
        break;

    case WM_LBUTTONDOWN:
        /* 用户点进输入框就进入录制；不依赖 WM_SETFOCUS
           （从别的线程 SetFocus 不会产生焦点通知） */
        PostMessageW(g_st.hwnd, WM_APP + 21, (WPARAM)GetDlgCtrlID(hwnd), 0);
        break;

    default:
        break;
    }

    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

static void start_recording(int edit_id)
{
    if (g_st.recording_id == edit_id) return;

    g_st.recording_id = edit_id;

    /* 录制期间把编辑框设成只读，避免用户同时打字 */
    HWND edit = GetDlgItem(g_st.hwnd, edit_id);
    if (edit != NULL) {
        SendMessageW(edit, EM_SETREADONLY, TRUE, 0);
    }

    SetDlgItemTextW(g_st.hwnd, IDC_LBL_HINT,
                    L"请按下想要的组合键（需包含 Ctrl / Alt / Shift / Win），Esc 取消");
    SetDlgItemTextW(g_st.hwnd, IDC_LBL_STATUS, L"");
}

static void stop_recording(void)
{
    if (g_st.recording_id == 0) return;

    HWND edit = GetDlgItem(g_st.hwnd, g_st.recording_id);
    if (edit != NULL) {
        SendMessageW(edit, EM_SETREADONLY, FALSE, 0);
    }

    g_st.recording_id = 0;
    SetDlgItemTextW(g_st.hwnd, IDC_LBL_HINT,
                    L"格式如 ctrl+alt+d。点击输入框后直接按组合键即可录制。");

    /* 录制过程中按下的组合也可能已入队，收尾时再清一次 */
    hotkey_drain_pending(g_app.hwnd);
}

/* 把当前按下的键转成 "ctrl+alt+d"；返回 FALSE 表示还不构成完整组合。
   用 GetAsyncKeyState 而不是 GetKeyState：后者只反映本线程队列里的按键，
   在输入框拿到焦点、按键消息被控件消费时读不到修饰键状态。 */
static BOOL capture_combination(UINT vk, wchar_t *out, size_t count)
{
    if (vk == VK_ESCAPE) return FALSE;

    UINT mods = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetAsyncKeyState(VK_MENU)    & 0x8000) mods |= MOD_ALT;
    if (GetAsyncKeyState(VK_SHIFT)   & 0x8000) mods |= MOD_SHIFT;
    if ((GetAsyncKeyState(VK_LWIN) & 0x8000) ||
        (GetAsyncKeyState(VK_RWIN) & 0x8000)) {
        mods |= MOD_WIN;
    }

    /* 只按下修饰键时先不写入 */
    if (mods == 0) return FALSE;

    hotkey_format(mods, vk, out, count);
    return out[0] != 0;
}

/* ---------- 提供商字段 ---------- */

static BOOL is_http_url(const wchar_t *text)
{
    return _wcsnicmp(text, L"http://", 7) == 0 ||
           _wcsnicmp(text, L"https://", 8) == 0;
}

/* DeepL 的真实端点随密钥套餐变化：免费版密钥（:fx 结尾）走 api-free。 */
static const wchar_t *deepl_endpoint(const wchar_t *key)
{
    static wchar_t buffer[96];
    _snwprintf_s(buffer, 96, _TRUNCATE, L"%ls/v2", deepl_api_base(key));
    return buffer;
}

/* 把当前这组输入存回它所属提供商的草稿 */
static void save_shown_fields(void)
{
    const ProviderInfo *info = provider_info(g_st.shown_provider);
    if (info == NULL || g_st.hwnd == NULL) return;

    if (wstr_ieq(info->id, TRANSLATION_PROVIDER_OPENAI)) {
        read_trimmed(IDC_EDIT_BASE, g_st.draft_openai_base, 512);
        read_trimmed(IDC_EDIT_KEY, g_st.draft_openai_key, 512);
        read_trimmed(IDC_EDIT_MODEL, g_st.draft_openai_model, 128);
    } else if (wstr_ieq(info->id, TRANSLATION_PROVIDER_DEEPL)) {
        read_trimmed(IDC_EDIT_KEY, g_st.draft_deepl_key, 512);
    } else if (wstr_ieq(info->id, TRANSLATION_PROVIDER_YOUDAO)) {
        read_trimmed(IDC_EDIT_KEY, g_st.draft_youdao_key, 512);
    }
}

static void relayout_controls(void);

/* 按"当前提供商 + 是否正在请求"决定哪些控件可用 */
static void refresh_enable_states(void)
{
    if (g_st.hwnd == NULL) return;

    const ProviderInfo *info = provider_info(g_st.shown_provider);
    BOOL ready = info != NULL;
    BOOL busy = g_st.net_busy;

    /* 地址对固定端点的提供商只读回显，但仍可选中复制 */
    SendDlgItemMessageW(g_st.hwnd, IDC_EDIT_BASE, EM_SETREADONLY,
                        (ready && info->editable_base && !busy) ? FALSE : TRUE, 0);
    EnableWindow(GetDlgItem(g_st.hwnd, IDC_EDIT_KEY),
                 ready && info->needs_key && !busy);
    EnableWindow(GetDlgItem(g_st.hwnd, IDC_EDIT_MODEL),
                 ready && info->needs_model && !busy);
    EnableWindow(GetDlgItem(g_st.hwnd, IDC_BTN_MODELS),
                 ready && info->needs_model && !busy);
    /* 未实现的提供商也允许点：点一下就能看到那条服务具体缺什么 */
    EnableWindow(GetDlgItem(g_st.hwnd, IDC_BTN_TEST), ready && !busy);
    EnableWindow(GetDlgItem(g_st.hwnd, IDC_BTN_KEY_PAGE),
                 ready && info->key_url != NULL && !busy);

    invalidate_field_box(IDC_EDIT_BASE);
    invalidate_field_box(IDC_EDIT_KEY);
    invalidate_field_box(IDC_EDIT_MODEL);
}

/* 切提供商：把旧输入收进草稿，再把新提供商的真实地址与草稿填回控件 */
static void apply_provider_controls(void)
{
    if (g_st.hwnd == NULL) return;

    int index = (int)SendDlgItemMessageW(g_st.hwnd, IDC_COMBO_PROVIDER,
                                         CB_GETCURSEL, 0, 0);
    const ProviderInfo *info = provider_visible_at(index);
    if (info == NULL) return;

    if (g_st.shown_provider[0] != 0 &&
        !wstr_ieq(g_st.shown_provider, info->id)) {
        save_shown_fields();
    }
    wstr_copy(g_st.shown_provider, 32, info->id);

    SetDlgItemTextW(g_st.hwnd, IDC_LBL_KEY, info->key_label);
    SetDlgItemTextW(g_st.hwnd, IDC_LBL_PROVIDER_HINT, info->hint ? info->hint : L"");
    SetDlgItemTextW(g_st.hwnd, IDC_BTN_KEY_PAGE, L"申请地址");

    if (wstr_ieq(info->id, TRANSLATION_PROVIDER_OPENAI)) {
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_BASE, g_st.draft_openai_base);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_KEY, g_st.draft_openai_key);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, g_st.draft_openai_model);
    } else if (wstr_ieq(info->id, TRANSLATION_PROVIDER_DEEPL)) {
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_BASE, deepl_endpoint(g_st.draft_deepl_key));
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_KEY, g_st.draft_deepl_key);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, L"");
    } else if (wstr_ieq(info->id, TRANSLATION_PROVIDER_YOUDAO)) {
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_BASE, info->base_url);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_KEY, g_st.draft_youdao_key);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, L"");
    } else {
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_BASE, info->base_url);
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_KEY, L"");
        /* 模型框只在 OpenAI 兼容下有意义；草稿里存着，切回去会自动还原 */
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, L"");
    }

    refresh_enable_states();
    relayout_controls();
}

/* DeepL 下改密钥就同步端点：:fx 结尾 -> api-free，其余 -> 付费端点 */
static void refresh_deepl_endpoint(void)
{
    if (g_st.hwnd == NULL) return;
    if (!wstr_ieq(g_st.shown_provider, TRANSLATION_PROVIDER_DEEPL)) return;

    wchar_t key[512] = L"";
    read_trimmed(IDC_EDIT_KEY, key, 512);
    SetDlgItemTextW(g_st.hwnd, IDC_EDIT_BASE, deepl_endpoint(key));
}

static void open_provider_key_page(void)
{
    const ProviderInfo *info = provider_info(g_st.shown_provider);
    if (info == NULL) return;
    if (info->key_url == NULL) {
        set_status(L"该翻译服务不需要申请密钥");
        return;
    }

    LOG_INFO("settings", L"打开 %ls 密钥申请页：%ls", info->name, info->key_url);
    if ((INT_PTR)ShellExecuteW(NULL, L"open", info->key_url, NULL, NULL,
                               SW_SHOWNORMAL) <= 32) {
        set_status(L"打不开浏览器；申请地址已写在下方提示里");
    }
}

/* ---------- 网络 ---------- */

static DWORD WINAPI net_thread(LPVOID param)
{
    NetJob *job = (NetJob *)param;

    NetResult *result = (NetResult *)heap_alloc(sizeof(*result));
    if (result != NULL) {
        result->kind = job->kind;
        result->provider = dup_wstr(job->provider);
        if (job->kind == NET_MODELS) {
            translator_fetch_models(job->base_url, job->api_key,
                                    job->timeout_sec,
                                    &result->text, &result->error);
        } else if (wstr_ieq(job->provider, TRANSLATION_PROVIDER_DEEPL)) {
            result->error = deepl_test_connection(job->api_key, job->timeout_sec);
        } else if (wstr_ieq(job->provider, TRANSLATION_PROVIDER_GOOGLE)) {
            result->error = google_test_connection(job->target_language,
                                                  job->timeout_sec);
        } else if (wstr_ieq(job->provider, TRANSLATION_PROVIDER_BING)) {
            result->error = bing_test_connection(job->target_language,
                                                job->timeout_sec);
        } else if (wstr_ieq(job->provider, TRANSLATION_PROVIDER_YOUDAO)) {
            result->error = youdao_test_connection(job->api_key, job->timeout_sec);
        } else if (wstr_ieq(job->provider, TRANSLATION_PROVIDER_OPENAI)) {
            result->error = translator_test_connection(job->base_url, job->api_key,
                                                       job->model,
                                                       job->timeout_sec);
        } else {
            result->error = provider_unavailable_error(job->provider);
        }
    }

    HWND target = job->hwnd;
    heap_free(job->provider);
    heap_free(job->base_url);
    heap_free(job->api_key);
    heap_free(job->model);
    heap_free(job->target_language);
    heap_free(job);

    PostMessageW(target, WM_SETTINGS_NET_DONE, 0, (LPARAM)result);
    return 0;
}

static NetJob *new_job(int kind)
{
    NetJob *job = (NetJob *)heap_alloc(sizeof(*job));
    if (job == NULL) {
        set_status(L"内存不足");
        return NULL;
    }
    memset(job, 0, sizeof(*job));
    job->kind = kind;
    job->hwnd = g_st.hwnd;
    job->timeout_sec = 20;
    return job;
}

static void free_job(NetJob *job)
{
    if (job == NULL) return;
    heap_free(job->provider);
    heap_free(job->base_url);
    heap_free(job->api_key);
    heap_free(job->model);
    heap_free(job->target_language);
    heap_free(job);
}

/* 所有权交给工作线程；失败时自己回收 */
static void begin_net_job(NetJob *job)
{
    g_st.net_busy = TRUE;
    g_st.net_thread = CreateThread(NULL, 0, net_thread, job, 0, NULL);
    if (g_st.net_thread == NULL) {
        g_st.net_busy = FALSE;
        free_job(job);
        set_status(L"无法启动网络线程");
        return;
    }
    refresh_enable_states();
    relayout_controls();
}

/* 按当前选中的提供商发一次连通性检查：DeepL 查用量、Google 发一条短文本、
   OpenAI 兼容发一次最小 chat 请求，未实现的提供商当场给出原因。 */
static void start_test_job(void)
{
    if (g_st.net_busy) {
        set_status(L"上一个请求还没结束，请稍候");
        return;
    }

    const ProviderInfo *info = provider_visible_at((int)SendDlgItemMessageW(
        g_st.hwnd, IDC_COMBO_PROVIDER, CB_GETCURSEL, 0, 0));
    if (info == NULL) {
        set_status(L"请选择翻译服务");
        return;
    }
    if (!info->implemented) {
        wchar_t *reason = provider_unavailable_error(info->id);
        set_status(reason ? reason : L"该翻译服务暂不可用");
        heap_free(reason);
        return;
    }

    wchar_t base[512] = L"", key[512] = L"", model[128] = L"", lang[64] = L"";
    if (info->editable_base) {
        if (!read_trimmed(IDC_EDIT_BASE, base, 512)) {
            set_status(L"请先填写接口地址");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
            return;
        }
        if (!is_http_url(base)) {
            set_status(L"接口地址必须以 http:// 或 https:// 开头");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
            return;
        }
    } else {
        wstr_copy(base, 512, info->base_url);
    }

    if (info->needs_key && !read_trimmed(IDC_EDIT_KEY, key, 512)) {
        wchar_t text[160];
        _snwprintf_s(text, 160, _TRUNCATE, L"请先填写%ls", info->key_label);
        set_status(text);
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_KEY));
        return;
    }
    if (info->needs_model && !read_trimmed(IDC_EDIT_MODEL, model, 128)) {
        set_status(L"请先填写模型名");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_MODEL));
        return;
    }
    if (!read_trimmed(IDC_EDIT_LANG, lang, 64)) {
        wstr_copy(lang, 64, L"中文");
    }

    NetJob *job = new_job(NET_TEST);
    if (job == NULL) return;
    job->provider = dup_wstr(info->id);
    job->base_url = dup_wstr(base);
    job->api_key = dup_wstr(key);
    job->model = dup_wstr(model);
    job->target_language = dup_wstr(lang);
    if (job->provider == NULL || job->base_url == NULL || job->api_key == NULL ||
        job->model == NULL || job->target_language == NULL) {
        free_job(job);
        set_status(L"内存不足");
        return;
    }

    wchar_t text[192];
    _snwprintf_s(text, 192, _TRUNCATE, L"正在测试 %ls 连接…", info->name);
    set_status(text);
    begin_net_job(job);
}

static void start_models_job(void)
{
    if (g_st.net_busy) {
        set_status(L"上一个请求还没结束，请稍候");
        return;
    }

    const ProviderInfo *info = provider_visible_at((int)SendDlgItemMessageW(
        g_st.hwnd, IDC_COMBO_PROVIDER, CB_GETCURSEL, 0, 0));
    if (info == NULL || !wstr_ieq(info->id, TRANSLATION_PROVIDER_OPENAI)) {
        set_status(L"只有 OpenAI 兼容服务能拉模型列表，请先切换提供商");
        return;
    }

    wchar_t base[512] = L"", key[512] = L"";
    if (!read_trimmed(IDC_EDIT_BASE, base, 512)) {
        set_status(L"请先填写接口地址");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
        return;
    }
    if (!is_http_url(base)) {
        set_status(L"接口地址必须以 http:// 或 https:// 开头");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
        return;
    }
    read_trimmed(IDC_EDIT_KEY, key, 512);

    NetJob *job = new_job(NET_MODELS);
    if (job == NULL) return;
    job->provider = dup_wstr(info->id);
    job->base_url = dup_wstr(base);
    job->api_key = dup_wstr(key);
    job->model = dup_wstr(L"");
    job->target_language = dup_wstr(L"");
    if (job->provider == NULL || job->base_url == NULL || job->api_key == NULL ||
        job->model == NULL || job->target_language == NULL) {
        free_job(job);
        set_status(L"内存不足");
        return;
    }

    set_status(L"正在拉取模型列表…");
    begin_net_job(job);
}

/* 工作线程把结果送回来 */
static void on_net_done(NetResult *result)
{
    g_st.net_busy = FALSE;
    if (g_st.net_thread != NULL) {
        CloseHandle(g_st.net_thread);
        g_st.net_thread = NULL;
    }

    refresh_enable_states();

    if (result == NULL) {
        set_status_err(L"请求失败：内部错误");
        return;
    }

    if (result->error != NULL) {
        set_status_err(result->error);
        LOG_WARN("settings", L"网络操作失败：%ls", result->error);
    } else if (result->kind == NET_TEST) {
        const ProviderInfo *info = provider_info(result->provider);
        wchar_t text[192];
        if (info != NULL && !info->needs_key) {
            _snwprintf_s(text, 192, _TRUNCATE, L"%ls 连接成功（免密钥可用）",
                         info->name);
        } else {
            _snwprintf_s(text, 192, _TRUNCATE, L"%ls 连接成功，密钥与配置可用",
                         info ? info->name : L"服务");
        }
        set_status_ok(text);
    } else {
        /* 模型列表：拿第一条填进模型框，其余弹窗让用户选 */
        wchar_t *first = result->text;
        wchar_t *nl = wcschr(result->text, L'\n');
        if (nl != NULL) *nl = 0;

        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, first);
        set_status_ok(L"已填入第一个模型，可在弹窗里切换");

        if (nl != NULL) {
            *nl = L'\n';
            /* 用简单列表让用户挑选 */
            wchar_t *choice = (wchar_t *)heap_alloc(
                (wcslen(result->text) + 1) * sizeof(wchar_t));
            if (choice != NULL) {
                wcscpy(choice, result->text);
                /* 把换行换成 \0，末尾再加一个 \0 结束列表 */
                int count = 0;
                for (wchar_t *p = choice; *p != 0; p++) {
                    if (*p == L'\n') { *p = 0; count++; }
                }
                int total = count + 1;      /* 换行数 + 1 = 条目数 */
                wchar_t **items = (wchar_t **)heap_alloc(
                    sizeof(wchar_t *) * (size_t)(total + 1));
                if (items != NULL) {
                    items[0] = choice;
                    for (int i = 1; i < total; i++) {
                        items[i] = items[i - 1] + wcslen(items[i - 1]) + 1;
                    }
                    items[total] = NULL;

                    int picked = settings_choose_model(g_st.hwnd,
                                                       (const wchar_t **)items);
                    if (picked >= 0 && picked < total) {
                        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_MODEL, items[picked]);
                    }
                    heap_free(items);
                }
                heap_free(choice);
            }
        }

        /* 记回草稿：之后切到别的提供商再切回来，模型框不会退回旧值 */
        read_trimmed(IDC_EDIT_MODEL, g_st.draft_openai_model, 128);
    }

    heap_free(result->provider);
    heap_free(result->text);
    heap_free(result->error);
    heap_free(result);
}

/* 录制到组合键后：先试注册，可用才写进输入框。
   不可用就保持录制状态并提示原因，用户可以直接重按。 */
static void commit_recorded_hotkey(const wchar_t *combo)
{
    int slot = (g_st.recording_id == IDC_EDIT_EXITKEY)
               ? HOTKEY_SLOT_EXIT : HOTKEY_SLOT_CAPTURE;

    const wchar_t *reason = NULL;
    if (!hotkey_probe(g_app.hwnd, combo, slot, &reason)) {
        set_status_err(reason ? reason : L"该组合不可用");
        /* 留在录制模式，让用户重新按 */
        return;
    }

    SetDlgItemTextW(g_st.hwnd, g_st.recording_id, combo);
    stop_recording();
}

/* ---------- 校验与保存 ---------- */

static BOOL validate_and_save(void)
{
    /* 保存前必须先退出录制，否则热键还处于暂停状态 */
    stop_recording();

    wchar_t hotkey[64], exitkey[64], lang[64];
    int provider_index = (int)SendDlgItemMessageW(g_st.hwnd, IDC_COMBO_PROVIDER, CB_GETCURSEL, 0, 0);
    const ProviderInfo *info = provider_visible_at(provider_index);
    if (info == NULL) {
        set_status(L"请选择翻译服务");
        return FALSE;
    }
    if (!info->implemented) {
        wchar_t *unavailable = provider_unavailable_error(info->id);
        set_status(unavailable ? unavailable : L"该翻译服务暂不可用");
        heap_free(unavailable);
        return FALSE;
    }

    /* 先把当前这组输入落到草稿，再统一写配置：
       来回切提供商时，已填过的密钥不会被另一家的空值覆盖。 */
    save_shown_fields();

    if (info->needs_key) {
        const wchar_t *field = wstr_ieq(info->id, TRANSLATION_PROVIDER_DEEPL)
                               ? g_st.draft_deepl_key
                               : wstr_ieq(info->id, TRANSLATION_PROVIDER_YOUDAO)
                                 ? g_st.draft_youdao_key : g_st.draft_openai_key;
        if (!field[0]) {
            wchar_t text[160];
            _snwprintf_s(text, 160, _TRUNCATE, L"请填写%ls", info->key_label);
            set_status(text);
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_KEY));
            return FALSE;
        }
    }
    if (wstr_ieq(info->id, TRANSLATION_PROVIDER_DEEPL) &&
        !deepl_key_is_valid(g_st.draft_deepl_key)) {
        set_status(L"DeepL 密钥包含无效字符（不能有空格），请重新粘贴");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_KEY));
        return FALSE;
    }
    if (wstr_ieq(info->id, TRANSLATION_PROVIDER_YOUDAO) &&
        !youdao_key_is_valid(g_st.draft_youdao_key)) {
        set_status(L"有道凭据要写成「应用ID:应用密钥」，中间一个英文冒号，不能有空格");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_KEY));
        return FALSE;
    }

    if (info->editable_base) {
        if (!g_st.draft_openai_base[0]) {
            set_status(L"接口地址不能为空");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
            return FALSE;
        }
        if (!is_http_url(g_st.draft_openai_base)) {
            set_status(L"接口地址必须以 http:// 或 https:// 开头");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_BASE));
            return FALSE;
        }
    }

    if (info->needs_model && !g_st.draft_openai_model[0]) {
        set_status(L"模型名不能为空");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_MODEL));
        return FALSE;
    }

    read_trimmed(IDC_EDIT_LANG, lang, 64);
    if (lang[0] == 0) {
        set_status(L"目标语言不能为空");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_LANG));
        return FALSE;
    }
    char deepl_lang[DEEPL_TARGET_CAPACITY];
    if (wstr_ieq(info->id, TRANSLATION_PROVIDER_DEEPL) &&
        !deepl_target_language(lang, deepl_lang)) {
        set_status(L"DeepL 目标语言请填中文或语言代码，如 ZH-HANS");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_LANG));
        return FALSE;
    }

    if (!read_trimmed(IDC_EDIT_HOTKEY, hotkey, 64)) {
        set_status(L"截图热键不能为空");
        SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_HOTKEY));
        return FALSE;
    }

    /* 退出热键不是必填项：用户只改截图热键时，这里空着就用配置里的原值 */
    if (!read_trimmed(IDC_EDIT_EXITKEY, exitkey, 64)) {
        wstr_copy(exitkey, 64,
                  g_st.edited.exit_hotkey[0] ? g_st.edited.exit_hotkey
                                             : L"ctrl+alt+shift+q");
        SetDlgItemTextW(g_st.hwnd, IDC_EDIT_EXITKEY, exitkey);
    }

    {
        UINT mods_a = 0, vk_a = 0;
        UINT mods_b = 0, vk_b = 0;
        if (!hotkey_parse(hotkey, &mods_a, &vk_a)) {
            set_status(L"截图热键格式无法识别，例如 ctrl+alt+d");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_HOTKEY));
            return FALSE;
        }
        if (!hotkey_parse(exitkey, &mods_b, &vk_b)) {
            set_status(L"退出热键格式无法识别，例如 ctrl+alt+shift+q");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_EXITKEY));
            return FALSE;
        }
        if (mods_a == mods_b && vk_a == vk_b) {
            set_status(L"两个热键不能相同");
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_EXITKEY));
            return FALSE;
        }
    }

    /* 真正试着注册一次，提前发现"被其他程序占用"。
       注意要在校验顺序上放在格式检查之后，否则会给出误导性的原因。 */
    {
        const wchar_t *reason = NULL;
        if (!hotkey_probe(g_app.hwnd, hotkey, HOTKEY_SLOT_CAPTURE, &reason)) {
            wchar_t text[256];
            _snwprintf_s(text, 256, _TRUNCATE, L"截图热键不可用：%ls",
                         reason ? reason : L"未知原因");
            set_status(text);
            LOG_INFO("settings", L"截图热键校验失败：%ls", text);
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_HOTKEY));
            return FALSE;
        }
        if (!hotkey_probe(g_app.hwnd, exitkey, HOTKEY_SLOT_EXIT, &reason)) {
            wchar_t text[256];
            _snwprintf_s(text, 256, _TRUNCATE, L"退出热键不可用：%ls",
                         reason ? reason : L"未知原因");
            set_status(text);
            SetFocus(GetDlgItem(g_st.hwnd, IDC_EDIT_EXITKEY));
            return FALSE;
        }
    }

    /* 写进编辑副本：两家密钥各占自己的槽位，互不覆盖 */
    wstr_copy(g_st.edited.api_base_url,  512, g_st.draft_openai_base);
    wstr_copy(g_st.edited.api_key,       512, g_st.draft_openai_key);
    wstr_copy(g_st.edited.deepl_api_key, 512, g_st.draft_deepl_key);
    wstr_copy(g_st.edited.youdao_api_key, 512, g_st.draft_youdao_key);
    wstr_copy(g_st.edited.model,         128, g_st.draft_openai_model);
    wstr_copy(g_st.edited.target_language, 64, lang);
    wstr_copy(g_st.edited.hotkey,        64, hotkey);
    wstr_copy(g_st.edited.exit_hotkey,   64, exitkey);
    wstr_copy(g_st.edited.translation_provider, 32, info->id);

    if (!config_save(&g_st.edited, g_app.config_path)) {
        set_status(L"保存失败，详情见日志文件");
        return FALSE;
    }

    g_st.saved = TRUE;
    return TRUE;
}

static int measure_wrapped_height(HWND hwnd, HFONT font, const wchar_t *text, int width)
{
    if (text == NULL || text[0] == 0 || width <= 0) return 0;

    HDC dc = GetDC(hwnd);
    if (dc == NULL) return scale(16) * 2;

    HFONT old = font ? (HFONT)SelectObject(dc, font) : NULL;
    RECT rc = { 0, 0, width, 0 };
    DrawTextW(dc, text, -1, &rc, DT_LEFT | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
    if (old != NULL) SelectObject(dc, old);
    ReleaseDC(hwnd, dc);

    int h = rc.bottom - rc.top;
    return h > 0 ? h : scale(15);
}

static int measure_font_height(HWND hwnd, HFONT font)
{
    HDC dc = GetDC(hwnd);
    if (dc == NULL) return scale(16);

    HFONT old = font ? (HFONT)SelectObject(dc, font) : NULL;
    TEXTMETRICW tm;
    memset(&tm, 0, sizeof(tm));
    int h = GetTextMetricsW(dc, &tm) ? (int)tm.tmHeight : scale(16);
    if (old != NULL) SelectObject(dc, old);
    ReleaseDC(hwnd, dc);
    return h;
}

static void show_ctrl(int id, BOOL visible)
{
    HWND c = GetDlgItem(g_st.hwnd, id);
    if (c != NULL) ShowWindow(c, visible ? SW_SHOW : SW_HIDE);
}

static void place_ctrl(int id, int x, int y, int w, int h)
{
    HWND c = GetDlgItem(g_st.hwnd, id);
    if (c != NULL) MoveWindow(c, x, y, w, h, TRUE);
}

static void place_edit_box(int edit_id, int x, int y, int w, int h,
                           int text_h, BOOL visible)
{
    show_ctrl(edit_id, visible);

    if (g_st.field_box_count < FIELD_BOX_MAX) {
        FieldBox *fb = &g_st.field_boxes[g_st.field_box_count++];
        fb->edit_id = edit_id;
        fb->rect.left   = x;
        fb->rect.top    = y;
        fb->rect.right  = x + w;
        fb->rect.bottom = y + h;
        fb->visible     = visible;
    }

    if (!visible) return;

    int pad_x = scale(8);
    int eh = text_h + 2;
    if (eh > h - 4) eh = h - 4;
    if (eh < 8) eh = 8;
    int ey = y + (h - eh) / 2;
    int ew = w - pad_x * 2;
    if (ew < 8) ew = 8;
    place_ctrl(edit_id, x + pad_x, ey, ew, eh);
}

static void relayout_controls(void)
{
    HWND hwnd = g_st.hwnd;
    if (hwnd == NULL) return;

    const ProviderInfo *info = provider_info(g_st.shown_provider);
    BOOL show_key   = (info != NULL && info->needs_key);
    BOOL show_key_btn = (show_key && info->key_url != NULL);
    BOOL show_model = (info != NULL && info->needs_model);

    const int pad_x     = scale(22);
    const int pad_top   = scale(18);
    const int pad_bot   = scale(16);
    const int sec_h     = scale(20);
    const int sec_gap   = scale(12);
    const int row_h     = scale(28);
    const int row_gap   = scale(10);
    const int label_w   = scale(76);
    const int label_gap = scale(12);
    const int field_w   = scale(372);
    const int btn_w     = scale(86);
    const int btn_gap   = scale(8);
    const int footer_bw = scale(88);
    const int footer_bh = scale(30);

    int text_h  = measure_font_height(hwnd, g_st.font);
    int small_h = measure_font_height(hwnd, g_st.small_font);
    int lbl_off = (row_h - text_h) / 2;

    int x_left  = pad_x;
    int x_field = pad_x + label_w + label_gap;
    int y       = pad_top;

    g_st.field_box_count = 0;

    /* ---- 翻译服务 ---- */
    place_ctrl(IDC_SEC_SERVICE, x_left, y, scale(200), sec_h);
    y += sec_h + sec_gap;

    place_ctrl(IDC_LBL_PROVIDER, x_left, y + lbl_off, label_w, text_h + 2);
    place_ctrl(IDC_COMBO_PROVIDER, x_field, y, field_w, scale(220));
    y += row_h + row_gap;

    /* 接口地址 + 测试连接 */
    place_ctrl(IDC_LBL_BASE, x_left, y + lbl_off, label_w, text_h + 2);
    place_edit_box(IDC_EDIT_BASE, x_field, y, field_w - btn_w - btn_gap, row_h,
                   text_h, TRUE);
    place_ctrl(IDC_BTN_TEST, x_field + field_w - btn_w, y, btn_w, row_h);
    y += row_h + row_gap;

    /* 密钥行：仅在需要密钥的提供商下显示 */
    show_ctrl(IDC_LBL_KEY, show_key);
    show_ctrl(IDC_BTN_KEY_PAGE, show_key_btn);
    if (show_key) {
        int key_w = show_key_btn ? (field_w - btn_w - btn_gap) : field_w;
        place_ctrl(IDC_LBL_KEY, x_left, y + lbl_off, label_w, text_h + 2);
        place_edit_box(IDC_EDIT_KEY, x_field, y, key_w, row_h, text_h, TRUE);
        if (show_key_btn) {
            place_ctrl(IDC_BTN_KEY_PAGE, x_field + field_w - btn_w, y, btn_w, row_h);
        }
        y += row_h + row_gap;
    } else {
        place_edit_box(IDC_EDIT_KEY, 0, 0, 0, 0, text_h, FALSE);
    }

    /* 模型行：仅在 OpenAI 兼容等需要模型的提供商下显示 */
    show_ctrl(IDC_LBL_MODEL, show_model);
    show_ctrl(IDC_BTN_MODELS, show_model);
    if (show_model) {
        place_ctrl(IDC_LBL_MODEL, x_left, y + lbl_off, label_w, text_h + 2);
        place_edit_box(IDC_EDIT_MODEL, x_field, y, field_w - btn_w - btn_gap, row_h,
                       text_h, TRUE);
        place_ctrl(IDC_BTN_MODELS, x_field + field_w - btn_w, y, btn_w, row_h);
        y += row_h + row_gap;
    } else {
        place_edit_box(IDC_EDIT_MODEL, 0, 0, 0, 0, text_h, FALSE);
    }

    /* 提供商说明：按实际换行高度排布，不留多余空白也不裁切 */
    {
        wchar_t hint[512] = L"";
        GetDlgItemTextW(hwnd, IDC_LBL_PROVIDER_HINT, hint, 512);
        int hh = measure_wrapped_height(hwnd, g_st.small_font, hint, field_w);
        if (hh > 0) {
            show_ctrl(IDC_LBL_PROVIDER_HINT, TRUE);
            place_ctrl(IDC_LBL_PROVIDER_HINT, x_field, y - scale(2), field_w, hh + scale(2));
            y += hh + row_gap;
        } else {
            show_ctrl(IDC_LBL_PROVIDER_HINT, FALSE);
        }
    }

    /* 目标语言 */
    place_ctrl(IDC_LBL_LANG, x_left, y + lbl_off, label_w, text_h + 2);
    place_edit_box(IDC_EDIT_LANG, x_field, y, field_w, row_h, text_h, TRUE);
    y += row_h + scale(16);

    /* 分隔线 1 */
    g_st.divider1_y = y;
    y += scale(16);

    /* ---- 快捷键 ---- */
    place_ctrl(IDC_SEC_HOTKEY, x_left, y, scale(200), sec_h);
    y += sec_h + sec_gap;

    place_ctrl(IDC_LBL_HOTKEY, x_left, y + lbl_off, label_w, text_h + 2);
    place_edit_box(IDC_EDIT_HOTKEY, x_field, y, field_w, row_h, text_h, TRUE);
    y += row_h + row_gap;

    place_ctrl(IDC_LBL_EXITKEY, x_left, y + lbl_off, label_w, text_h + 2);
    place_edit_box(IDC_EDIT_EXITKEY, x_field, y, field_w, row_h, text_h, TRUE);
    y += row_h + scale(6);

    place_ctrl(IDC_LBL_HINT, x_field, y, field_w, small_h + scale(4));
    y += small_h + scale(14);

    /* 状态行：固定两行高，测试或校验提示出现时窗口不跳动 */
    {
        int status_h = (text_h + scale(3)) * 2;
        place_ctrl(IDC_LBL_STATUS, x_left, y, label_w + label_gap + field_w, status_h);
        y += status_h + scale(10);
    }

    /* 分隔线 2 */
    g_st.divider2_y = y;
    y += scale(14);

    /* 底部操作栏：左下角 GitHub 标志 + 版本号，右下角 取消 / 保存 */
    g_st.footer_icon  = scale(16);
    g_st.footer_btn_y = y;
    g_st.footer_btn_h = footer_bh;

    {
        int btn_x = x_field + field_w - footer_bw * 2 - btn_gap;
        place_ctrl(IDC_BTN_CANCEL, btn_x, y, footer_bw, footer_bh);
        place_ctrl(IDC_BTN_SAVE, btn_x + footer_bw + btn_gap, y, footer_bw, footer_bh);
        y += footer_bh + pad_bot;
    }

    g_st.client_w = x_field + field_w + pad_x;
    g_st.client_h = y;

    /* 客户区固定成布局尺寸（算进标题栏与边框） */
    {
        RECT wr, cr;
        GetWindowRect(hwnd, &wr);
        GetClientRect(hwnd, &cr);
        int frame_w = (wr.right - wr.left) - (cr.right - cr.left);
        int frame_h = (wr.bottom - wr.top) - (cr.bottom - cr.top);
        SetWindowPos(hwnd, NULL, 0, 0,
                     g_st.client_w + frame_w,
                     g_st.client_h + frame_h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    InvalidateRect(hwnd, NULL, TRUE);
}

static void build_layout(HWND hwnd)
{
    const int row_h = scale(28);

    /* 翻译服务分组 */
    HWND sec1 = add_control(hwnd, L"STATIC", L"翻译服务", SS_LEFT,
                            0, 0, 10, 10, IDC_SEC_SERVICE);
    if (sec1 != NULL && g_st.section_font != NULL) {
        SendMessageW(sec1, WM_SETFONT, (WPARAM)g_st.section_font, TRUE);
    }

    add_control(hwnd, L"STATIC", L"提供商", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_PROVIDER);
    HWND provider_combo = add_control(hwnd, L"COMBOBOX", L"",
                WS_TABSTOP | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
                0, 0, 10, row_h, IDC_COMBO_PROVIDER);
    if (provider_combo != NULL) {
        SendMessageW(provider_combo, CB_SETITEMHEIGHT, (WPARAM)-1,
                     (LPARAM)(row_h - scale(6)));
        SendMessageW(provider_combo, CB_SETITEMHEIGHT, (WPARAM)0,
                     (LPARAM)scale(28));
        /* 下拉只列可见项；隐藏项不进列表，但仍留在注册表里 */
        int count = provider_visible_count();
        for (int i = 0; i < count; i++) {
            const ProviderInfo *item = provider_visible_at(i);
            if (item == NULL) continue;
            const wchar_t *suffix = !item->implemented ? L"（暂不可用）"
                                   : item->needs_key ? L"（需密钥）"
                                                     : L"（免密钥）";
            wchar_t label[128];
            _snwprintf_s(label, 128, _TRUNCATE, L"%ls%ls", item->name, suffix);
            SendMessageW(provider_combo, CB_ADDSTRING, 0, (LPARAM)label);
        }
    }

    /* 接口地址：固定端点的提供商只读回显真实地址，OpenAI 兼容可自行修改 */
    add_control(hwnd, L"STATIC", L"接口地址", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_BASE);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL,
                0, 0, 10, 10, IDC_EDIT_BASE);
    SendDlgItemMessageW(hwnd, IDC_EDIT_BASE, EM_SETLIMITTEXT, 511, 0);
    add_control(hwnd, L"BUTTON", L"测试连接",
                WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10, IDC_BTN_TEST);

    add_control(hwnd, L"STATIC", L"API 密钥", SS_LEFT | SS_ENDELLIPSIS,
                0, 0, 10, 10, IDC_LBL_KEY);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD,
                0, 0, 10, 10, IDC_EDIT_KEY);
    SendDlgItemMessageW(hwnd, IDC_EDIT_KEY, EM_SETLIMITTEXT, 511, 0);
    add_control(hwnd, L"BUTTON", L"申请地址",
                WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10, IDC_BTN_KEY_PAGE);

    add_control(hwnd, L"STATIC", L"模型", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_MODEL);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL,
                0, 0, 10, 10, IDC_EDIT_MODEL);
    SendDlgItemMessageW(hwnd, IDC_EDIT_MODEL, EM_SETLIMITTEXT, 127, 0);
    add_control(hwnd, L"BUTTON", L"拉取列表",
                WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10, IDC_BTN_MODELS);

    /* 提供商说明：真实接口地址与密钥申请地址都写在这里，方便手工复制 */
    HWND phint = add_control(hwnd, L"STATIC", L"", SS_LEFT | SS_NOPREFIX,
                             0, 0, 10, 10, IDC_LBL_PROVIDER_HINT);
    if (phint != NULL && g_st.small_font != NULL) {
        SendMessageW(phint, WM_SETFONT, (WPARAM)g_st.small_font, TRUE);
    }

    add_control(hwnd, L"STATIC", L"目标语言", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_LANG);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL,
                0, 0, 10, 10, IDC_EDIT_LANG);

    /* 快捷键分组 */
    HWND sec2 = add_control(hwnd, L"STATIC", L"快捷键", SS_LEFT,
                            0, 0, 10, 10, IDC_SEC_HOTKEY);
    if (sec2 != NULL && g_st.section_font != NULL) {
        SendMessageW(sec2, WM_SETFONT, (WPARAM)g_st.section_font, TRUE);
    }

    add_control(hwnd, L"STATIC", L"截图翻译", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_HOTKEY);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL,
                0, 0, 10, 10, IDC_EDIT_HOTKEY);

    add_control(hwnd, L"STATIC", L"退出程序", SS_LEFT,
                0, 0, 10, 10, IDC_LBL_EXITKEY);
    add_control(hwnd, L"EDIT", L"",
                WS_TABSTOP | ES_AUTOHSCROLL,
                0, 0, 10, 10, IDC_EDIT_EXITKEY);

    HWND khint = add_control(hwnd, L"STATIC", L"点击输入框后直接按组合键录制，Esc 取消。",
                             SS_LEFT | SS_NOPREFIX, 0, 0, 10, 10, IDC_LBL_HINT);
    if (khint != NULL && g_st.small_font != NULL) {
        SendMessageW(khint, WM_SETFONT, (WPARAM)g_st.small_font, TRUE);
    }

    /* 状态行：两行高，避免文字变化时窗口跳动 */
    add_control(hwnd, L"STATIC", L"",
                SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX,
                0, 0, 10, 10, IDC_LBL_STATUS);

    add_control(hwnd, L"BUTTON", L"取消",
                WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10, IDC_BTN_CANCEL);
    add_control(hwnd, L"BUTTON", L"保存",
                WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10, IDC_BTN_SAVE);
}

static void center_window(HWND hwnd, HWND owner)
{
    RECT area;
    if (owner != NULL && IsWindowVisible(owner)) {
        GetWindowRect(owner, &area);
    } else {
        POINT pt;
        GetCursorPos(&pt);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi)) {
            area = mi.rcWork;
        } else {
            area.left = 0;
            area.top = 0;
            area.right = GetSystemMetrics(SM_CXSCREEN);
            area.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
    }

    RECT wr;
    GetWindowRect(hwnd, &wr);
    int w = wr.right - wr.left;
    int h = wr.bottom - wr.top;
    int x = area.left + ((area.right - area.left) - w) / 2;
    int y = area.top + ((area.bottom - area.top) - h) / 2;

    SetWindowPos(hwnd, NULL, x, y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

/* 从当前配置填充控件。密钥按提供商分别放进草稿，再让 apply 只显示当前这家。 */
static void fill_controls(const Config *cfg)
{
    const ProviderInfo *openai = provider_info(TRANSLATION_PROVIDER_OPENAI);

    wstr_copy(g_st.draft_deepl_key, 512, cfg->deepl_api_key);
    wstr_copy(g_st.draft_youdao_key, 512, cfg->youdao_api_key);
    wstr_copy(g_st.draft_openai_key, 512, cfg->api_key);
    wstr_copy(g_st.draft_openai_base, 512,
              cfg->api_base_url[0] ? cfg->api_base_url
                                   : (openai ? openai->base_url
                                             : L"https://api.openai.com/v1"));
    wstr_copy(g_st.draft_openai_model, 128, cfg->model);

    SetDlgItemTextW(g_st.hwnd, IDC_EDIT_LANG,    cfg->target_language);
    SetDlgItemTextW(g_st.hwnd, IDC_EDIT_HOTKEY,  cfg->hotkey);
    SetDlgItemTextW(g_st.hwnd, IDC_EDIT_EXITKEY, cfg->exit_hotkey);

    int index = provider_visible_index_of(cfg->translation_provider);
    if (index < 0) {
        /* 配置里是已隐藏/未知的服务：回退到默认可用项，不静默留在隐藏通道上 */
        index = provider_visible_index_of(provider_default_for(cfg));
        if (index < 0) index = 0;
        if (cfg->translation_provider[0] != 0) {
            LOG_WARN("settings", L"配置里的提供商 %ls 已隐藏，本次按 %ls 显示",
                     cfg->translation_provider,
                     provider_visible_at(index) ? provider_visible_at(index)->id : L"默认");
        }
    }
    SendDlgItemMessageW(g_st.hwnd, IDC_COMBO_PROVIDER, CB_SETCURSEL, index, 0);

    /* 强制按配置里的提供商重填一次控件 */
    g_st.shown_provider[0] = 0;
    apply_provider_controls();
}

/* ---------- 窗口过程 ---------- */

/* 打开项目主页。失败时静默：这只是个附带入口。 */
static void open_repo_page(void)
{
    ShellExecuteW(NULL, L"open",
                  L"https://github.com/TonySen1/screenshot-translator",
                  NULL, NULL, SW_SHOWNORMAL);
}

/* 鼠标是否落在页脚的可点击区域（图标或版本号） */
static BOOL footer_hit_test(POINT client)
{
    if (g_st.footer_icon_rect.right > g_st.footer_icon_rect.left &&
        PtInRect(&g_st.footer_icon_rect, client)) {
        return TRUE;
    }
    if (g_st.footer_text_rect.right > g_st.footer_text_rect.left &&
        PtInRect(&g_st.footer_text_rect, client)) {
        return TRUE;
    }
    return FALSE;
}

static LRESULT CALLBACK settings_wnd_proc(HWND hwnd, UINT msg,
                                          WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        SettingsState *st = (SettingsState *)cs->lpCreateParams;
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);

        if (dark_mode_is_enabled()) {
            st->bg_brush       = CreateSolidBrush(dark_bg_color());
            st->field_brush    = CreateSolidBrush(RGB(0x2A, 0x2A, 0x2A));
            st->readonly_brush = CreateSolidBrush(RGB(0x23, 0x23, 0x23));
        } else {
            st->bg_brush       = CreateSolidBrush(GetSysColor(COLOR_BTNFACE));
            st->field_brush    = CreateSolidBrush(RGB(0xFF, 0xFF, 0xFF));
            st->readonly_brush = CreateSolidBrush(RGB(0xEB, 0xEB, 0xEB));
        }
        return 0;
    }

    case DM_GETDEFID:
        return MAKELRESULT(IDC_BTN_SAVE, DC_HASDEFID);

    case WM_ERASEBKGND: {
        if (g_st.bg_brush == NULL) break;

        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect((HDC)wparam, &rc, g_st.bg_brush);
        return 1;
    }

    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT *dis = (const DRAWITEMSTRUCT *)lparam;
        if (dis != NULL && dis->CtlType == ODT_BUTTON) {
            BOOL primary = (dis->CtlID == IDC_BTN_SAVE);
            BOOL hovered = (g_st.hover_btn_id == (int)dis->CtlID);
            draw_owner_button(dis, primary, hovered);
            return TRUE;
        }
        if (dis != NULL && dis->CtlType == ODT_COMBOBOX) {
            HDC dc = dis->hDC;
            RECT rc = dis->rcItem;
            BOOL dark = dark_mode_is_enabled();
            BOOL selected = (dis->itemState & ODS_SELECTED) != 0;
            BOOL edit_box = (dis->itemState & ODS_COMBOBOXEDIT) != 0;

            COLORREF bg_col, fg_col;
            if (dark) {
                if (edit_box) {
                    bg_col = RGB(0x2A, 0x2A, 0x2A);
                    fg_col = RGB(0xEE, 0xEE, 0xEE);
                } else if (selected) {
                    bg_col = RGB(0x00, 0x67, 0xC0);
                    fg_col = RGB(0xFF, 0xFF, 0xFF);
                } else {
                    bg_col = RGB(0x26, 0x26, 0x26);
                    fg_col = RGB(0xE8, 0xE8, 0xE8);
                }
            } else {
                if (selected && !edit_box) {
                    bg_col = RGB(0x00, 0x67, 0xC0);
                    fg_col = RGB(0xFF, 0xFF, 0xFF);
                } else {
                    bg_col = RGB(0xFF, 0xFF, 0xFF);
                    fg_col = RGB(0x1E, 0x1E, 0x1E);
                }
            }

            HBRUSH br = CreateSolidBrush(bg_col);
            if (br != NULL) {
                FillRect(dc, &rc, br);
                DeleteObject(br);
            }

            if (dis->itemID != (UINT)-1) {
                wchar_t text[128] = L"";
                SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, (LPARAM)text);

                HFONT old_font = g_st.font ? (HFONT)SelectObject(dc, g_st.font) : NULL;
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, fg_col);

                RECT tr = rc;
                tr.left  += scale(8);
                tr.right -= scale(6);
                DrawTextW(dc, text, -1, &tr,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                if (old_font != NULL) SelectObject(dc, old_font);
            }
            return TRUE;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (dc != NULL) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            BOOL dark = dark_mode_is_enabled();

            /* 1. 分组与页脚分隔线 */
            {
                COLORREF div_col = dark ? RGB(0x2F, 0x2F, 0x2F) : RGB(0xDC, 0xDC, 0xDC);
                HBRUSH div_br = CreateSolidBrush(div_col);
                if (div_br != NULL) {
                    int pad_x = scale(22);
                    if (g_st.divider1_y > 0) {
                        RECT d1 = { pad_x, g_st.divider1_y, rc.right - pad_x, g_st.divider1_y + 1 };
                        FillRect(dc, &d1, div_br);
                    }
                    if (g_st.divider2_y > 0) {
                        RECT d2 = { pad_x, g_st.divider2_y, rc.right - pad_x, g_st.divider2_y + 1 };
                        FillRect(dc, &d2, div_br);
                    }
                    DeleteObject(div_br);
                }
            }

            /* 2. 输入框圆角外框（聚焦蓝色描边，只读浅灰底色） */
            {
                int radius = scale(5);
                for (int i = 0; i < g_st.field_box_count; i++) {
                    const FieldBox *fb = &g_st.field_boxes[i];
                    if (!fb->visible) continue;

                    HWND edit = GetDlgItem(hwnd, fb->edit_id);
                    BOOL readonly = (edit != NULL) &&
                                    ((GetWindowLongW(edit, GWL_STYLE) & ES_READONLY) != 0);
                    BOOL focused = (g_st.focused_edit_id == fb->edit_id) ||
                                   (g_st.recording_id == fb->edit_id);

                    unsigned int fill_argb, border_argb;
                    if (dark) {
                        fill_argb = readonly ? 0xFF232323u : 0xFF2A2A2Au;
                        border_argb = focused  ? 0xFF4CC2FFu
                                    : readonly ? 0xFF333333u
                                               : 0xFF424242u;
                    } else {
                        fill_argb = readonly ? 0xFFEBEBEBu : 0xFFFFFFFFu;
                        border_argb = focused  ? 0xFF0067C0u
                                    : readonly ? 0xFFD4D4D4u
                                               : 0xFFC6C6C6u;
                    }

                    gdiplus_draw_round_box(dc,
                        fb->rect.left, fb->rect.top,
                        fb->rect.right - fb->rect.left,
                        fb->rect.bottom - fb->rect.top,
                        radius, fill_argb, border_argb);
                }
            }

            /* 3. 页脚左下角：GitHub 标志 + 版本号，与右侧按钮垂直居中对齐 */
            if (g_st.footer_icon > 0) {
                wchar_t version[64];
                _snwprintf_s(version, 64, _TRUNCATE, L"v%ls", APP_VERSION);

                HFONT use_font = g_st.small_font ? g_st.small_font : g_st.font;
                HFONT old_font = use_font ? (HFONT)SelectObject(dc, use_font) : NULL;

                SIZE text_size;
                GetTextExtentPoint32W(dc, version, (int)wcslen(version), &text_size);

                int icon = g_st.footer_icon;
                int gap_px = scale(6);
                int block_x = scale(22);
                int block_y = g_st.footer_btn_y + (g_st.footer_btn_h - icon) / 2;
                if (block_y < 0) block_y = 0;

                unsigned int icon_color;
                COLORREF ver_color;
                if (dark) {
                    icon_color = g_st.footer_hover ? 0xFFE8E8E8u : 0xFF8C8C8Cu;
                    ver_color  = g_st.footer_hover ? RGB(0xE8, 0xE8, 0xE8)
                                                   : RGB(0x8C, 0x8C, 0x8C);
                } else {
                    icon_color = g_st.footer_hover ? 0xFF1E1E1Eu : 0xFF707070u;
                    ver_color  = g_st.footer_hover ? RGB(0x1E, 0x1E, 0x1E)
                                                   : RGB(0x70, 0x70, 0x70);
                }

                gdiplus_draw_github_mark(dc, block_x, block_y, icon, icon_color);

                g_st.footer_icon_rect.left   = block_x;
                g_st.footer_icon_rect.top    = block_y;
                g_st.footer_icon_rect.right  = block_x + icon;
                g_st.footer_icon_rect.bottom = block_y + icon;

                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, ver_color);

                RECT tr;
                tr.left   = block_x + icon + gap_px;
                tr.top    = block_y + (icon - (int)text_size.cy) / 2;
                tr.right  = tr.left + (int)text_size.cx + scale(4);
                tr.bottom = tr.top + text_size.cy;
                DrawTextW(dc, version, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

                g_st.footer_text_rect.left   = tr.left;
                g_st.footer_text_rect.top    = tr.top;
                g_st.footer_text_rect.right  = tr.left + (int)text_size.cx;
                g_st.footer_text_rect.bottom = tr.bottom;

                if (old_font != NULL) SelectObject(dc, old_font);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT client = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
        BOOL over = footer_hit_test(client);
        if (!g_st.tracking_mouse) {
            TRACKMOUSEEVENT tme;
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = 0;
            if (TrackMouseEvent(&tme)) g_st.tracking_mouse = TRUE;
        }
        if (over != g_st.footer_hover) {
            g_st.footer_hover = over;
            RECT inv;
            UnionRect(&inv, &g_st.footer_icon_rect, &g_st.footer_text_rect);
            InflateRect(&inv, 2, 2);
            InvalidateRect(hwnd, &inv, TRUE);
        }
        break;
    }

    case WM_MOUSELEAVE:
        g_st.tracking_mouse = FALSE;
        if (g_st.footer_hover) {
            g_st.footer_hover = FALSE;
            RECT inv;
            UnionRect(&inv, &g_st.footer_icon_rect, &g_st.footer_text_rect);
            InflateRect(&inv, 2, 2);
            InvalidateRect(hwnd, &inv, TRUE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        POINT client = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
        if (footer_hit_test(client)) {
            LOG_INFO("settings", L"打开项目主页");
            open_repo_page();
            return 0;
        }
        /* 点进圆角输入框的内边距区域，同样把焦点交给对应 EDIT */
        for (int i = 0; i < g_st.field_box_count; i++) {
            const FieldBox *fb = &g_st.field_boxes[i];
            if (fb->visible && PtInRect(&fb->rect, client)) {
                HWND edit = GetDlgItem(hwnd, fb->edit_id);
                if (edit != NULL && IsWindowEnabled(edit)) {
                    SetFocus(edit);
                    return 0;
                }
            }
        }
        break;
    }

    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
            POINT cursor;
            GetCursorPos(&cursor);
            ScreenToClient(hwnd, &cursor);
            if (footer_hit_test(cursor)) {
                SetCursor(LoadCursorW(NULL, IDC_HAND));
                return TRUE;
            }
        }
        break;

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wparam;
        HWND ctrl = (HWND)lparam;
        int id = ctrl ? GetDlgCtrlID(ctrl) : 0;
        BOOL dark = dark_mode_is_enabled();

        /* 只读 EDIT 会发 WM_CTLCOLORSTATIC 而不是 WM_CTLCOLOREDIT */
        if (msg == WM_CTLCOLORSTATIC && ctrl != NULL) {
            wchar_t cls[32] = L"";
            GetClassNameW(ctrl, cls, 32);
            if (_wcsicmp(cls, L"Edit") == 0) {
                SetTextColor(dc, dark ? dark_fg_dim_color() : RGB(0x5A, 0x5A, 0x5A));
                SetBkColor(dc, dark ? RGB(0x23, 0x23, 0x23) : RGB(0xEB, 0xEB, 0xEB));
                return (LRESULT)g_st.readonly_brush;
            }
        }

        if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
            SetTextColor(dc, dark ? dark_fg_color() : GetSysColor(COLOR_WINDOWTEXT));
            SetBkColor(dc, dark ? RGB(0x2A, 0x2A, 0x2A) : RGB(0xFF, 0xFF, 0xFF));
            return (LRESULT)g_st.field_brush;
        }

        SetBkMode(dc, TRANSPARENT);
        if (id == IDC_LBL_PROVIDER_HINT || id == IDC_LBL_HINT) {
            SetTextColor(dc, dark ? dark_fg_dim_color() : RGB(0x66, 0x66, 0x66));
        } else if (id == IDC_LBL_STATUS) {
            if (g_st.status_kind == STATUS_OK) {
                SetTextColor(dc, dark ? RGB(0x6C, 0xCB, 0x5F) : RGB(0x10, 0x7C, 0x10));
            } else if (g_st.status_kind == STATUS_ERR) {
                SetTextColor(dc, dark ? RGB(0xFF, 0x7B, 0x72) : RGB(0xC4, 0x2B, 0x1C));
            } else {
                SetTextColor(dc, dark ? dark_fg_dim_color() : RGB(0x5C, 0x5C, 0x5C));
            }
        } else if (id == IDC_SEC_SERVICE || id == IDC_SEC_HOTKEY) {
            SetTextColor(dc, dark ? RGB(0xF3, 0xF3, 0xF3) : RGB(0x14, 0x14, 0x14));
        } else {
            SetTextColor(dc, dark ? RGB(0xD8, 0xD8, 0xD8) : RGB(0x26, 0x26, 0x26));
        }
        return (LRESULT)g_st.bg_brush;
    }


    case WM_SETTINGS_NET_DONE:
        on_net_done((NetResult *)lparam);
        return 0;

    case WM_APP + 21:
        /* 快捷键输入框拿到焦点，进入录制模式 */
        if ((int)wparam == IDC_EDIT_HOTKEY ||
            (int)wparam == IDC_EDIT_EXITKEY) {
            start_recording((int)wparam);
            invalidate_field_box((int)wparam);
        }
        return 0;

    case WM_KEYDOWN: {
        /* 录制模式：拦截按键，不让编辑框处理 */
        if (g_st.recording_id != 0) {
            if (wparam == VK_ESCAPE) {
                int rec = g_st.recording_id;
                stop_recording();
                invalidate_field_box(rec);
                return 0;
            }
            if (is_modifier_vk((UINT)wparam)) return 0;

            wchar_t combo[64];
            if (capture_combination((UINT)wparam, combo, 64)) {
                int rec = g_st.recording_id;
                commit_recorded_hotkey(combo);
                invalidate_field_box(rec);
            }
            return 0;
        }
        break;
    }

    case WM_SYSKEYDOWN: {
        /* Alt 组合会走 WM_SYSKEYDOWN */
        if (g_st.recording_id != 0) {
            if (is_modifier_vk((UINT)wparam)) return 0;

            wchar_t combo[64];
            if (capture_combination((UINT)wparam, combo, 64)) {
                int rec = g_st.recording_id;
                commit_recorded_hotkey(combo);
                invalidate_field_box(rec);
            }
            return 0;
        }
        break;
    }

    case WM_COMMAND: {
        int id   = LOWORD(wparam);
        int code = HIWORD(wparam);

        if (code == EN_SETFOCUS) {
            int prev = g_st.focused_edit_id;
            g_st.focused_edit_id = id;
            if (prev != 0 && prev != id) invalidate_field_box(prev);
            invalidate_field_box(id);
        } else if (code == EN_KILLFOCUS) {
            if (g_st.focused_edit_id == id) {
                g_st.focused_edit_id = 0;
                invalidate_field_box(id);
            }
        }

        switch (id) {
        case IDC_COMBO_PROVIDER:
            if (code == CBN_SELCHANGE) {
                apply_provider_controls();
                /* 上一条测试结果是上一个提供商的，切完就作废 */
                set_status(L"");
            }
            return 0;

        case IDOK:
        case IDC_BTN_SAVE:
            if (validate_and_save()) {
                LOG_INFO("settings", L"配置已保存");
                g_st.done = TRUE;
                DestroyWindow(hwnd);
            }
            return 0;

        case IDCANCEL:
        case IDC_BTN_CANCEL:
            stop_recording();
            g_st.done = TRUE;
            DestroyWindow(hwnd);
            return 0;

        case IDC_BTN_TEST:
            start_test_job();
            return 0;

        case IDC_BTN_KEY_PAGE:
            open_provider_key_page();
            return 0;

        case IDC_BTN_MODELS:
            start_models_job();
            return 0;

        /* EN_CHANGE：DeepL 密钥一改，地址栏跟着换成对应端点 */
        case IDC_EDIT_KEY:
            if (code == EN_CHANGE) refresh_deepl_endpoint();
            return 0;

        case IDC_EDIT_HOTKEY:
            if (code == EN_SETFOCUS) start_recording(IDC_EDIT_HOTKEY);
            else if (code == EN_KILLFOCUS) {
                stop_recording();
                invalidate_field_box(IDC_EDIT_HOTKEY);
            }
            return 0;

        case IDC_EDIT_EXITKEY:
            if (code == EN_SETFOCUS) start_recording(IDC_EDIT_EXITKEY);
            else if (code == EN_KILLFOCUS) {
                stop_recording();
                invalidate_field_box(IDC_EDIT_EXITKEY);
            }
            return 0;

        default:
            break;
        }
        return 0;
    }

    case WM_CLOSE:
        stop_recording();
        g_st.done = TRUE;
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        /* 这里不恢复热键：恢复要等调用方拿到"是否保存"之后再做，
           否则会先按旧值注册、再被新值覆盖，两个组合撞在一起。 */
        g_st.recording_id = 0;

        if (g_st.bg_brush != NULL) {
            DeleteObject(g_st.bg_brush);
            g_st.bg_brush = NULL;
        }
        if (g_st.field_brush != NULL) {
            DeleteObject(g_st.field_brush);
            g_st.field_brush = NULL;
        }
        if (g_st.readonly_brush != NULL) {
            DeleteObject(g_st.readonly_brush);
            g_st.readonly_brush = NULL;
        }
        g_st.hwnd = NULL;
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

static BOOL ensure_class(HINSTANCE instance)
{
    if (g_class_ready) return TRUE;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = settings_wnd_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    /* 深色模式下不设类背景刷，改由 WM_ERASEBKGND 自己填，
       否则会先被系统刷成浅灰再被覆盖，出现闪烁 */
    wc.hbrBackground = dark_mode_is_enabled() ? NULL
                                              : (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = SETTINGS_CLASS;

    if (!RegisterClassExW(&wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            LOG_ERR("settings", L"注册设置窗口类失败（错误 %lu）", err);
            return FALSE;
        }
    }
    g_class_ready = TRUE;
    return TRUE;
}

/* ---------- 对外 ---------- */

void settings_init(void)
{
    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES;    /* msctls_trackbar32 */
    InitCommonControlsEx(&icc);
}

BOOL settings_show(HWND owner, Config *cfg)
{
    if (cfg == NULL) return FALSE;

    if (g_st.hwnd != NULL && IsWindow(g_st.hwnd)) {
        SetForegroundWindow(g_st.hwnd);
        return FALSE;
    }

    HINSTANCE instance = g_app.instance ? g_app.instance : GetModuleHandleW(NULL);
    if (!ensure_class(instance)) return FALSE;

    memset(&g_st, 0, sizeof(g_st));
    g_st.owner = owner;
    g_st.edited = *cfg;
    g_st.dpi = get_dpi(owner);
    if (g_st.dpi == 0) g_st.dpi = 96;
    g_st.font         = make_ui_font(g_st.dpi);
    g_st.section_font = make_font_styled(g_st.dpi, 100, FW_SEMIBOLD);
    g_st.small_font   = make_font_styled(g_st.dpi, 85, 0);

    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        SETTINGS_CLASS, L"设置",
        WS_CAPTION | WS_SYSMENU | WS_POPUP,
        CW_USEDEFAULT, CW_USEDEFAULT, scale(520), scale(560),
        owner, NULL, instance, &g_st);

    g_st.hwnd = hwnd;

    if (hwnd == NULL) {
        LOG_ERR("settings", L"创建设置窗口失败（错误 %lu）", GetLastError());
        if (g_st.font != NULL) DeleteObject(g_st.font);
        if (g_st.section_font != NULL) DeleteObject(g_st.section_font);
        if (g_st.small_font != NULL) DeleteObject(g_st.small_font);
        memset(&g_st, 0, sizeof(g_st));
        return FALSE;
    }

    dark_mode_apply(hwnd);
    /* 设置窗口整个生命周期内暂停全局热键：
       否则用户在随便哪个框里按 Ctrl+Alt+D 都会触发截图，
       甚至叠出多层遮罩。关闭窗口时统一恢复。 */
    hotkey_suspend(g_app.hwnd);

    build_layout(hwnd);

    /* 两个快捷键输入框装上子类：负责焦点通知和录制期间的按键转发 */
    SetWindowSubclass(GetDlgItem(hwnd, IDC_EDIT_HOTKEY),
                      hotkey_edit_proc, 1, 0);
    SetWindowSubclass(GetDlgItem(hwnd, IDC_EDIT_EXITKEY),
                      hotkey_edit_proc, 1, 0);

    fill_controls(cfg);
    center_window(hwnd, owner);

    if (owner != NULL) EnableWindow(owner, FALSE);

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    {
        /* 初始焦点放到最有用的交互控件：需要填密钥且为空时直接进密钥框，否则放提供商下拉 */
        const ProviderInfo *info = provider_info(g_st.shown_provider);
        HWND focus_target = GetDlgItem(hwnd, IDC_COMBO_PROVIDER);
        if (info != NULL && info->needs_key) {
            wchar_t key[8] = L"";
            get_edit_text(IDC_EDIT_KEY, key, 8);
            if (key[0] == 0) {
                HWND key_edit = GetDlgItem(hwnd, IDC_EDIT_KEY);
                if (key_edit != NULL && IsWindowVisible(key_edit)) {
                    focus_target = key_edit;
                }
            }
        }
        if (focus_target != NULL) SetFocus(focus_target);
    }

    LOG_INFO("settings", L"设置窗口已打开");

    MSG msg;
    while (!g_st.done && g_st.hwnd != NULL && GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    /* 选择窗还开着（比如用户在它上面按了 Esc 之外的方式退出），先关掉它，
       否则它会把 owner 重新启用/禁用弄乱，也可能往已销毁的父窗口投递 */
    if (g_st.picker != NULL && IsWindow(g_st.picker)) {
        DestroyWindow(g_st.picker);
        g_st.picker = NULL;
    }

    /* 等网络线程收尾，避免它往已销毁的窗口投递 */
    if (g_st.net_thread != NULL) {
        WaitForSingleObject(g_st.net_thread, 5000);
        CloseHandle(g_st.net_thread);
        g_st.net_thread = NULL;
        g_st.net_busy = FALSE;
    }

    if (owner != NULL) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }

    BOOL saved = g_st.saved;
    if (saved) *cfg = g_st.edited;

    /* 恢复注册。保存时直接按新配置注册（hotkey_register_all 内部会
       先注销旧的），取消时按暂停前记住的组合恢复。
       两条路径都只注册一次，不会有旧组合残留。 */
    if (saved) {
        hotkey_abandon_suspend();
        hotkey_register_all(g_app.hwnd, cfg);
    } else {
        hotkey_resume(g_app.hwnd);
    }

    if (g_st.font != NULL) DeleteObject(g_st.font);
    if (g_st.section_font != NULL) DeleteObject(g_st.section_font);
    if (g_st.small_font != NULL) DeleteObject(g_st.small_font);
    memset(&g_st, 0, sizeof(g_st));

    LOG_INFO("settings", L"设置窗口已关闭（%ls）", saved ? L"已保存" : L"未修改");
    return saved;
}

/* 模型选择窗的状态。按钮点击产生的是同步 WM_COMMAND，
   不会进消息队列，所以必须由窗口过程处理，不能靠读队列。 */
typedef struct PickerState {
    HWND    hwnd;
    HWND    list;
    int     picked;
    BOOL    done;
    HBRUSH  bg_brush;
    HBRUSH  field_brush;
} PickerState;

static LRESULT CALLBACK picker_wnd_proc(HWND hwnd, UINT msg,
                                        WPARAM wparam, LPARAM lparam)
{
    PickerState *st = (PickerState *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);

    switch (msg) {
    case WM_CREATE: {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        st = (PickerState *)cs->lpCreateParams;
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);

        if (dark_mode_is_enabled()) {
            st->bg_brush = CreateSolidBrush(dark_bg_color());
            st->field_brush = CreateSolidBrush(dark_field_color());
        }
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN: {
        if (!dark_mode_is_enabled() || st == NULL) break;

        HDC dc = (HDC)wparam;
        if (msg == WM_CTLCOLORLISTBOX) {
            SetTextColor(dc, dark_fg_color());
            SetBkColor(dc, dark_field_color());
            return (LRESULT)st->field_brush;
        }

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, dark_fg_color());
        return (LRESULT)st->bg_brush;
    }

    case WM_ERASEBKGND:
        if (dark_mode_is_enabled() && st != NULL && st->bg_brush != NULL) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect((HDC)wparam, &rc, st->bg_brush);
            return 1;
        }
        break;

    case WM_COMMAND:
        if (st == NULL) break;
        switch (LOWORD(wparam)) {
        case IDOK:
            if (st->list != NULL) {
                st->picked = (int)SendMessageW(st->list, LB_GETCURSEL, 0, 0);
            }
            st->done = TRUE;
            DestroyWindow(hwnd);
            return 0;

        case IDCANCEL:
            st->picked = -1;
            st->done = TRUE;
            DestroyWindow(hwnd);
            return 0;

        default:
            break;
        }
        break;

    case WM_CLOSE:
        if (st != NULL) {
            st->picked = -1;
            st->done = TRUE;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (st != NULL) {
            if (st->bg_brush != NULL) {
                DeleteObject(st->bg_brush);
                st->bg_brush = NULL;
            }
            if (st->field_brush != NULL) {
                DeleteObject(st->field_brush);
                st->field_brush = NULL;
            }
            st->hwnd = NULL;
            st->list = NULL;
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

/* 模型列表选择框。返回选中下标，取消返回 -1。 */
int settings_choose_model(HWND owner, const wchar_t **items)
{
    if (items == NULL) return -1;

    /* 自建一个最小对话框：一个列表框 + 确定/取消 */
    enum { ID_LIST = 200 };

    int count = 0;
    while (items[count] != NULL) count++;
    if (count == 0) return -1;

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = picker_wnd_proc;
    wc.hInstance = g_app.instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = dark_mode_is_enabled() ? NULL
                                              : (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ScreenshotTranslatorModelPicker";
    RegisterClassExW(&wc);

    int dpi = (int)get_dpi(owner);
    int w = MulDiv(360, dpi, 96);
    int h = MulDiv(420, dpi, 96);

    PickerState st;
    memset(&st, 0, sizeof(st));
    st.picked = -1;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        L"ScreenshotTranslatorModelPicker", L"选择模型",
        WS_CAPTION | WS_SYSMENU | WS_POPUP,
        CW_USEDEFAULT, CW_USEDEFAULT, w, h,
        owner, NULL, g_app.instance, &st);
    if (dlg == NULL) return -1;

    HFONT font = make_ui_font((UINT)dpi);
    int pad = MulDiv(12, dpi, 96);
    int btn_h = MulDiv(28, dpi, 96);

    HWND list = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"LISTBOX", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY,
        pad, pad, w - MulDiv(24, dpi, 96) - MulDiv(16, dpi, 96),
        h - pad * 2 - btn_h - pad - MulDiv(32, dpi, 96),
        dlg, (HMENU)(INT_PTR)ID_LIST, g_app.instance, NULL);
    st.list = list;

    for (int i = 0; i < count; i++) {
        SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)items[i]);
    }
    SendMessageW(list, LB_SETCURSEL, 0, 0);

    int by = h - pad - btn_h - MulDiv(32, dpi, 96);
    int bw = MulDiv(84, dpi, 96);
    HWND ok = CreateWindowExW(0, L"BUTTON", L"确定",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
        w - pad - bw * 2 - MulDiv(8, dpi, 96), by, bw, btn_h,
        dlg, (HMENU)(INT_PTR)IDOK, g_app.instance, NULL);
    HWND cancel = CreateWindowExW(0, L"BUTTON", L"取消",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
        w - pad - bw, by, bw, btn_h,
        dlg, (HMENU)(INT_PTR)IDCANCEL, g_app.instance, NULL);

    if (font != NULL) {
        SendMessageW(list, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(ok, WM_SETFONT, (WPARAM)font, TRUE);
        SendMessageW(cancel, WM_SETFONT, (WPARAM)font, TRUE);
    }

    dark_mode_apply(dlg);
    center_window(dlg, owner);

    if (owner != NULL) EnableWindow(owner, FALSE);

    /* 记在设置窗口的状态里，方便设置窗关闭时兜底 */
    if (owner != NULL) {
        SettingsState *owner_st =
            (SettingsState *)GetWindowLongPtrW(owner, GWLP_USERDATA);
        if (owner_st != NULL) owner_st->picker = dlg;
    }

    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    SetFocus(list);

    /* 内层循环：退出条件由窗口过程设置 */
    MSG msg;
    while (!st.done && IsWindow(dlg) && GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    /* 循环被外部打断（比如消息循环结束）时窗口可能还在 */
    if (IsWindow(dlg)) DestroyWindow(dlg);

    if (font != NULL) DeleteObject(font);

    if (owner != NULL) {
        SettingsState *owner_st =
            (SettingsState *)GetWindowLongPtrW(owner, GWLP_USERDATA);
        if (owner_st != NULL) owner_st->picker = NULL;

        /* 无论怎么退出，都必须把 owner 恢复回来，否则整页点了会响 */
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }

    return st.picked;
}
