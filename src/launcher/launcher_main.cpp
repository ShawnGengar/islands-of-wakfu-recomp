#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <gdiplus.h>

#include "config/wakfu_config.h"
#include "input/control_bindings.h"
#include "loader/game_data_prep.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kLauncherClass[] = L"WakfuRecompLauncherClass";

// Wakfu / Eliatrope Sanctuary Color Palette
constexpr COLORREF kColBgDeep = RGB(11, 22, 30);         // #0B161E
constexpr COLORREF kColCard = RGB(20, 41, 56);           // #142938
constexpr COLORREF kColCardInner = RGB(16, 33, 46);      // #10212E
constexpr COLORREF kColRowAlt = RGB(24, 49, 66);         // #183142
constexpr COLORREF kColBorderTeal = RGB(41, 96, 118);    // #296076
constexpr COLORREF kColCyan = RGB(56, 226, 240);         // #38E2F0
constexpr COLORREF kColCyanMid = RGB(30, 152, 174);      // #1E98AE
constexpr COLORREF kColGold = RGB(223, 180, 90);         // #DFB45A
constexpr COLORREF kColGoldDark = RGB(138, 104, 43);     // #8A682B
constexpr COLORREF kColIvory = RGB(242, 239, 228);       // #F2EFE4
constexpr COLORREF kColMuted = RGB(146, 180, 194);       // #92B4C2
constexpr COLORREF kColWarnAmber = RGB(236, 178, 84);    // #ECB254
constexpr COLORREF kColOkEmerald = RGB(74, 219, 168);    // #4ADBA8

enum ControlId : int {
    ID_NAV_VIDEO = 100,
    ID_NAV_AUDIO = 101,
    ID_NAV_CONTROLS = 102,

    ID_CB_DISPLAY_MODE = 110,
    ID_CB_RESOLUTION = 111,
    ID_CB_INTERNAL_SCALE = 112,
    ID_CB_ANTIALIASING = 113,
    ID_CB_ANISOTROPY = 114,
    ID_CB_FPS_CAP = 115,
    ID_CHK_VSYNC = 116,
    ID_CHK_SHOW_FPS = 117,

    ID_CHK_MUTE_BG = 120,
    ID_CHK_SKIP_INTRO = 121,
    ID_BTN_OPEN_SAVES = 122,
    ID_BTN_OPEN_GAME = 123,
    ID_LV_CONTROLS = 124,

    ID_BTN_DEFAULTS = 130,
    ID_BTN_SAVE = 131,
    ID_BTN_PLAY = 132,
    ID_LBL_STATUS = 133,
};

struct ResolutionPreset {
    uint32_t w;
    uint32_t h;
    const wchar_t* label;
};

constexpr ResolutionPreset kResPresets[] = {
    {1280U, 720U, L"1280 x 720  (HD 720p)"},
    {1600U, 900U, L"1600 x 900  (HD+)"},
    {1920U, 1080U, L"1920 x 1080  (Full HD 1080p)"},
    {2560U, 1440U, L"2560 x 1440  (QHD 1440p)"},
    {3840U, 2160U, L"3840 x 2160  (4K UHD)"},
};

struct ScalePreset {
    float scale;
    const wchar_t* label;
};

constexpr ScalePreset kScalePresets[] = {
    {1.0f, L"1x  \x2014  720p Nativo (1280 x 720)"},
    {1.5f, L"1.5x  \x2014  1080p (1920 x 1080)"},
    {2.0f, L"2x  \x2014  1440p (2560 x 1440)"},
    {3.0f, L"3x  \x2014  4K UHD (3840 x 2160)"},
};

constexpr uint32_t kAfPresets[] = {0U, 4U, 8U, 16U};
constexpr uint32_t kFpsPresets[] = {60U, 120U, 144U, 165U, 240U, 0U};

struct LauncherApp {
    HINSTANCE hinst = nullptr;
    HWND hwnd = nullptr;
    UINT dpi = 96;
    bool self_test = false;
    bool capture_ui = false;
    int capture_tab = 0;
    std::filesystem::path capture_png_path;

    std::filesystem::path project_root;
    std::filesystem::path config_path;
    std::filesystem::path game_dir;
    std::filesystem::path saves_dir;
    std::filesystem::path exe_dir;

    HFONT font_ui = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_title = nullptr;
    HFONT font_section = nullptr;
    HFONT font_subtitle = nullptr;
    HFONT font_small = nullptr;
    HFONT font_play = nullptr;

    HBRUSH brush_bg = nullptr;
    HBRUSH brush_card = nullptr;
    HBRUSH brush_dropdown = nullptr;
    HICON custom_icon = nullptr;

    std::unique_ptr<Gdiplus::Image> hero_art;
    bool game_ready = false;

    int current_tab = 0;
    int hovered_id = 0;

    std::vector<HWND> tab0_ctrls;
    std::vector<HWND> tab1_ctrls;
    std::vector<HWND> tab2_ctrls;

    // Sidebar navigation + actions
    HWND nav_video = nullptr;
    HWND nav_audio = nullptr;
    HWND nav_controls = nullptr;
    HWND btn_play = nullptr;
    HWND btn_save = nullptr;
    HWND btn_defaults = nullptr;
    HWND lbl_status = nullptr;

    // Video & Graphics controls
    HWND cb_display_mode = nullptr;
    HWND cb_resolution = nullptr;
    std::vector<std::pair<uint32_t, uint32_t>> res_items;
    HWND cb_internal_scale = nullptr;
    HWND cb_antialiasing = nullptr;
    HWND cb_anisotropy = nullptr;
    HWND cb_fps_cap = nullptr;
    HWND chk_vsync = nullptr;
    HWND chk_show_fps = nullptr;
    bool vsync_checked = true;
    bool show_fps_checked = false;

    // Audio & QoL controls
    uint32_t volume_val = 100U;
    RECT volume_bar_rc{};
    bool dragging_volume = false;
    HWND chk_mute_bg = nullptr;
    HWND chk_skip_intro = nullptr;
    bool mute_bg_checked = false;
    bool skip_intro_checked = false;
    HWND btn_open_saves = nullptr;
    HWND btn_open_game = nullptr;

    // Controls ListView
    HWND lv_controls = nullptr;
    HWND lv_header = nullptr;

    int sx(int px) const noexcept { return MulDiv(px, static_cast<int>(dpi), 96); }
};

Gdiplus::Color gp_col(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

void add_round_rect_path(Gdiplus::GraphicsPath& path,
                         Gdiplus::REAL x,
                         Gdiplus::REAL y,
                         Gdiplus::REAL w,
                         Gdiplus::REAL h,
                         Gdiplus::REAL r) {
    const Gdiplus::REAL d = std::min(r * 2.0f, std::min(w, h));
    if (d <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

std::filesystem::path current_exe_dir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

std::filesystem::path find_game_executable(const LauncherApp& app) {
    std::error_code ec;
    const std::filesystem::path candidates[] = {
        app.exe_dir / "wakfu_recomp.exe",
        app.exe_dir / "runtime" / "wakfu_recomp.exe",
        app.project_root / "runtime" / "wakfu_recomp.exe",
        app.project_root / "wakfu_recomp.exe",
        app.project_root / "build" / "wakfu_recomp.exe",
    };
    for (const auto& c : candidates) {
        if (std::filesystem::is_regular_file(c, ec)) {
            return std::filesystem::weakly_canonical(c, ec);
        }
    }
    return {};
}

void load_optional_game_artwork(LauncherApp& app) {
    std::error_code ec;
    const std::filesystem::path roots[] = {
        app.game_dir,
        app.project_root / "extracted",
    };
    for (const auto& r : roots) {
        for (const wchar_t* name : {L"Background.png", L"KeyArt.png", L"MarketPlaceBanner.png"}) {
            const auto p = r / name;
            if (std::filesystem::is_regular_file(p, ec)) {
                auto img = std::make_unique<Gdiplus::Image>(p.c_str());
                if (img && img->GetLastStatus() == Gdiplus::Ok && img->GetWidth() > 0) {
                    app.hero_art = std::move(img);
                    break;
                }
            }
        }
        if (app.hero_art) break;
    }

    for (const auto& r : roots) {
        const auto ico_path = r / L"TitleIcon.png";
        if (std::filesystem::is_regular_file(ico_path, ec)) {
            Gdiplus::Bitmap bmp(ico_path.c_str());
            if (bmp.GetLastStatus() == Gdiplus::Ok) {
                HICON hico = nullptr;
                if (bmp.GetHICON(&hico) == Gdiplus::Ok && hico) {
                    app.custom_icon = hico;
                    break;
                }
            }
        }
    }
}

HFONT make_ui_font(int pt_height, UINT dpi, int weight = FW_NORMAL, const wchar_t* face = L"Segoe UI") {
    const int px = -MulDiv(pt_height, static_cast<int>(dpi), 72);
    return CreateFontW(px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
}

void set_ctrl_font(HWND h, HFONT f) {
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
}

void set_status_text(LauncherApp& app, const std::wstring& msg) {
    if (app.lbl_status) {
        SetWindowTextW(app.lbl_status, msg.c_str());
    }
}

void refresh_game_status(LauncherApp& app) {
    app.game_ready = wakfu::has_usable_game_input(app.game_dir);
}

void select_tab(LauncherApp& app, int idx) {
    idx = std::clamp(idx, 0, 2);
    app.current_tab = idx;
    for (HWND h : app.tab0_ctrls) ShowWindow(h, idx == 0 ? SW_SHOW : SW_HIDE);
    for (HWND h : app.tab1_ctrls) ShowWindow(h, idx == 1 ? SW_SHOW : SW_HIDE);
    for (HWND h : app.tab2_ctrls) ShowWindow(h, idx == 2 ? SW_SHOW : SW_HIDE);
    for (HWND nav : {app.nav_video, app.nav_audio, app.nav_controls}) {
        if (nav) InvalidateRect(nav, nullptr, TRUE);
    }
    if (app.hwnd) {
        InvalidateRect(app.hwnd, nullptr, TRUE);
    }
}

void invalidate_volume_region(const LauncherApp& app) {
    if (!app.hwnd) return;
    RECT rc = app.volume_bar_rc;
    InflateRect(&rc, app.sx(80), app.sx(18));
    InvalidateRect(app.hwnd, &rc, TRUE);
}

void apply_config_to_ui(LauncherApp& app, const wakfu::WakfuConfig& raw_cfg) {
    wakfu::WakfuConfig cfg = raw_cfg;
    wakfu::sanitize_config(cfg);

    SendMessageW(app.cb_display_mode, CB_SETCURSEL, static_cast<WPARAM>(cfg.display_mode), 0);

    SendMessageW(app.cb_resolution, CB_RESETCONTENT, 0, 0);
    app.res_items.clear();
    int sel_res = -1;
    for (size_t i = 0; i < std::size(kResPresets); ++i) {
        SendMessageW(app.cb_resolution, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kResPresets[i].label));
        app.res_items.emplace_back(kResPresets[i].w, kResPresets[i].h);
        if (kResPresets[i].w == cfg.window_width && kResPresets[i].h == cfg.window_height) {
            sel_res = static_cast<int>(i);
        }
    }
    if (sel_res < 0) {
        wchar_t custom_buf[64]{};
        std::swprintf(custom_buf, std::size(custom_buf), L"%u x %u  (Personalizzata)",
                      cfg.window_width, cfg.window_height);
        sel_res = static_cast<int>(
            SendMessageW(app.cb_resolution, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(custom_buf)));
        app.res_items.emplace_back(cfg.window_width, cfg.window_height);
    }
    SendMessageW(app.cb_resolution, CB_SETCURSEL, static_cast<WPARAM>(sel_res), 0);

    int sel_scale = 0;
    for (size_t i = 0; i < std::size(kScalePresets); ++i) {
        if (std::fabs(kScalePresets[i].scale - cfg.internal_scale) < 0.05f) {
            sel_scale = static_cast<int>(i);
            break;
        }
    }
    SendMessageW(app.cb_internal_scale, CB_SETCURSEL, static_cast<WPARAM>(sel_scale), 0);

    SendMessageW(app.cb_antialiasing, CB_SETCURSEL, static_cast<WPARAM>(cfg.antialiasing), 0);

    int sel_af = 0;
    for (size_t i = 0; i < std::size(kAfPresets); ++i) {
        if (kAfPresets[i] == cfg.anisotropic_filtering) {
            sel_af = static_cast<int>(i);
            break;
        }
    }
    SendMessageW(app.cb_anisotropy, CB_SETCURSEL, static_cast<WPARAM>(sel_af), 0);

    int sel_fps = 0;
    for (size_t i = 0; i < std::size(kFpsPresets); ++i) {
        if (kFpsPresets[i] == cfg.fps_cap) {
            sel_fps = static_cast<int>(i);
            break;
        }
    }
    SendMessageW(app.cb_fps_cap, CB_SETCURSEL, static_cast<WPARAM>(sel_fps), 0);

    app.vsync_checked = cfg.vsync;
    app.show_fps_checked = cfg.show_fps;
    app.volume_val = cfg.master_volume;
    app.mute_bg_checked = cfg.mute_in_background;
    app.skip_intro_checked = cfg.skip_intro_logos;

    for (HWND h : {app.chk_vsync, app.chk_show_fps, app.chk_mute_bg, app.chk_skip_intro}) {
        if (h) InvalidateRect(h, nullptr, TRUE);
    }
    invalidate_volume_region(app);
}

wakfu::WakfuConfig read_config_from_ui(const LauncherApp& app) {
    wakfu::WakfuConfig cfg{};

    const int dm = static_cast<int>(SendMessageW(app.cb_display_mode, CB_GETCURSEL, 0, 0));
    if (dm >= 0 && dm <= 2) {
        cfg.display_mode = static_cast<wakfu::WindowDisplayMode>(dm);
    }

    const int r_idx = static_cast<int>(SendMessageW(app.cb_resolution, CB_GETCURSEL, 0, 0));
    if (r_idx >= 0 && static_cast<size_t>(r_idx) < app.res_items.size()) {
        cfg.window_width = app.res_items[static_cast<size_t>(r_idx)].first;
        cfg.window_height = app.res_items[static_cast<size_t>(r_idx)].second;
    }

    const int s_idx = static_cast<int>(SendMessageW(app.cb_internal_scale, CB_GETCURSEL, 0, 0));
    if (s_idx >= 0 && static_cast<size_t>(s_idx) < std::size(kScalePresets)) {
        cfg.internal_scale = kScalePresets[static_cast<size_t>(s_idx)].scale;
    }

    const int aa = static_cast<int>(SendMessageW(app.cb_antialiasing, CB_GETCURSEL, 0, 0));
    cfg.antialiasing = (aa == 1) ? wakfu::AntialiasingMode::Fxaa : wakfu::AntialiasingMode::Off;

    const int af = static_cast<int>(SendMessageW(app.cb_anisotropy, CB_GETCURSEL, 0, 0));
    if (af >= 0 && static_cast<size_t>(af) < std::size(kAfPresets)) {
        cfg.anisotropic_filtering = kAfPresets[static_cast<size_t>(af)];
    }

    const int fps = static_cast<int>(SendMessageW(app.cb_fps_cap, CB_GETCURSEL, 0, 0));
    if (fps >= 0 && static_cast<size_t>(fps) < std::size(kFpsPresets)) {
        cfg.fps_cap = kFpsPresets[static_cast<size_t>(fps)];
    }

    cfg.vsync = app.vsync_checked;
    cfg.show_fps = app.show_fps_checked;
    cfg.master_volume = std::min(app.volume_val, 100U);
    cfg.mute_in_background = app.mute_bg_checked;
    cfg.skip_intro_logos = app.skip_intro_checked;

    wakfu::sanitize_config(cfg);
    return cfg;
}

bool save_ui_config(LauncherApp& app) {
    const wakfu::WakfuConfig cfg = read_config_from_ui(app);
    std::string err;
    if (!wakfu::save_config_file(app.config_path, cfg, &err)) {
        const std::wstring werr = L"Impossibile salvare la configurazione:\n" + utf8_to_wide(err);
        set_status_text(app, L"Errore salvataggio configurazione.");
        if (!app.self_test) {
            MessageBoxW(app.hwnd, werr.c_str(), L"Islands of Wakfu - Errore", MB_ICONERROR | MB_OK);
        }
        return false;
    }
    set_status_text(app, L"Salvato in wakfu_config.json");
    return true;
}

void draw_wakfu_portal_and_eliacube(Gdiplus::Graphics& g,
                                    Gdiplus::REAL cx,
                                    Gdiplus::REAL cy,
                                    Gdiplus::REAL radius) {
    Gdiplus::GraphicsPath aura;
    aura.AddEllipse(cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
    Gdiplus::PathGradientBrush pgb(&aura);
    pgb.SetCenterColor(Gdiplus::Color(150, 56, 226, 240));
    Gdiplus::Color surround(0, 12, 34, 48);
    int cnt = 1;
    pgb.SetSurroundColors(&surround, &cnt);
    g.FillPath(&pgb, &aura);

    Gdiplus::Pen pen_cyan(Gdiplus::Color(200, 56, 226, 240), 2.0f);
    Gdiplus::Pen pen_gold(Gdiplus::Color(190, 223, 180, 90), 1.4f);
    g.DrawEllipse(&pen_cyan, cx - radius * 0.72f, cy - radius * 0.72f, radius * 1.44f, radius * 1.44f);
    g.DrawEllipse(&pen_gold, cx - radius * 0.56f, cy - radius * 0.56f, radius * 1.12f, radius * 1.12f);

    for (int i = 0; i < 6; ++i) {
        const float ang = static_cast<float>(i) * 3.14159265f / 3.0f - 0.523598f;
        const float r0 = radius * 0.52f;
        const float r1 = radius * 0.80f;
        g.DrawLine(&pen_gold,
                   cx + std::cos(ang) * r0, cy + std::sin(ang) * r0,
                   cx + std::cos(ang) * r1, cy + std::sin(ang) * r1);
    }

    const float s = radius * 0.36f;
    const float dx = s * 0.866f;
    const float dy = s * 0.50f;
    Gdiplus::PointF top_face[4] = {
        {cx, cy - s},
        {cx + dx, cy - dy},
        {cx, cy},
        {cx - dx, cy - dy},
    };
    Gdiplus::PointF left_face[4] = {
        {cx - dx, cy - dy},
        {cx, cy},
        {cx, cy + s},
        {cx - dx, cy + dy},
    };
    Gdiplus::PointF right_face[4] = {
        {cx, cy},
        {cx + dx, cy - dy},
        {cx + dx, cy + dy},
        {cx, cy + s},
    };
    Gdiplus::SolidBrush b_top(Gdiplus::Color(235, 130, 246, 255));
    Gdiplus::SolidBrush b_left(Gdiplus::Color(235, 38, 176, 198));
    Gdiplus::SolidBrush b_right(Gdiplus::Color(235, 22, 114, 136));
    g.FillPolygon(&b_top, top_face, 4);
    g.FillPolygon(&b_left, left_face, 4);
    g.FillPolygon(&b_right, right_face, 4);

    Gdiplus::Pen frame_gold(Gdiplus::Color(245, 235, 196, 108), 1.8f);
    g.DrawPolygon(&frame_gold, top_face, 4);
    g.DrawPolygon(&frame_gold, left_face, 4);
    g.DrawPolygon(&frame_gold, right_face, 4);
}

void draw_wakfu_card(Gdiplus::Graphics& g, int x, int y, int w, int h, int radius, bool highlight = false) {
    Gdiplus::GraphicsPath outer;
    add_round_rect_path(outer, static_cast<Gdiplus::REAL>(x), static_cast<Gdiplus::REAL>(y),
                        static_cast<Gdiplus::REAL>(w), static_cast<Gdiplus::REAL>(h),
                        static_cast<Gdiplus::REAL>(radius));
    Gdiplus::SolidBrush bg(gp_col(kColCard));
    g.FillPath(&bg, &outer);

    // Subtle top sheen bar inside card without shifting row fill colors
    Gdiplus::SolidBrush sheen(Gdiplus::Color(22, 56, 226, 240));
    g.FillRectangle(&sheen, x + radius, y + 3, std::max(0, w - radius * 2), 2);

    Gdiplus::Pen outer_pen(gp_col(highlight ? kColCyan : kColBorderTeal, 210), 1.2f);
    g.DrawPath(&outer_pen, &outer);

    Gdiplus::GraphicsPath inner;
    add_round_rect_path(inner, static_cast<Gdiplus::REAL>(x + 2), static_cast<Gdiplus::REAL>(y + 2),
                        static_cast<Gdiplus::REAL>(w - 4), static_cast<Gdiplus::REAL>(h - 4),
                        static_cast<Gdiplus::REAL>(std::max(2, radius - 2)));
    Gdiplus::Pen inner_pen(gp_col(kColGoldDark, 150), 1.0f);
    g.DrawPath(&inner_pen, &inner);
}

void paint_launcher_background(HWND hwnd, HDC hdc, LauncherApp& app) {
    RECT crc{};
    GetClientRect(hwnd, &crc);
    const int cw = crc.right - crc.left;
    const int ch = crc.bottom - crc.top;
    if (cw <= 0 || ch <= 0) return;

    HDC mem_dc = CreateCompatibleDC(hdc);
    HBITMAP mem_bmp = CreateCompatibleBitmap(hdc, cw, ch);
    HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);

    {
        Gdiplus::Graphics g(mem_dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::LinearGradientBrush bg_brush(
            Gdiplus::Point(0, 0), Gdiplus::Point(cw, ch),
            gp_col(RGB(10, 22, 30)), gp_col(RGB(17, 36, 48)));
        g.FillRectangle(&bg_brush, 0, 0, cw, ch);

        const int side_w = app.sx(274);
        Gdiplus::LinearGradientBrush side_brush(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, ch),
            gp_col(RGB(12, 26, 36)), gp_col(RGB(8, 17, 24)));
        g.FillRectangle(&side_brush, 0, 0, side_w, ch);

        Gdiplus::Pen p_gold(gp_col(kColGoldDark, 180), 1.5f);
        Gdiplus::Pen p_cyan(gp_col(kColCyan, 95), 1.0f);
        g.DrawLine(&p_gold, side_w - 2, app.sx(12), side_w - 2, ch - app.sx(12));
        g.DrawLine(&p_cyan, side_w, app.sx(12), side_w, ch - app.sx(12));

        // Hero Artwork Panel inside Sidebar
        const int hx = app.sx(16);
        const int hy = app.sx(16);
        const int hw = side_w - app.sx(32);
        const int hh = app.sx(196);
        {
            Gdiplus::GraphicsPath clip_path;
            add_round_rect_path(clip_path, static_cast<Gdiplus::REAL>(hx), static_cast<Gdiplus::REAL>(hy),
                                static_cast<Gdiplus::REAL>(hw), static_cast<Gdiplus::REAL>(hh),
                                static_cast<Gdiplus::REAL>(app.sx(10)));
            Gdiplus::GraphicsState st = g.Save();
            g.SetClip(&clip_path);

            Gdiplus::LinearGradientBrush hero_sky(
                Gdiplus::Point(hx, hy), Gdiplus::Point(hx, hy + hh),
                gp_col(RGB(15, 44, 58)), gp_col(RGB(9, 23, 33)));
            g.FillRectangle(&hero_sky, hx, hy, hw, hh);

            if (app.hero_art && app.hero_art->GetWidth() > 0 && app.hero_art->GetHeight() > 0) {
                const float iw = static_cast<float>(app.hero_art->GetWidth());
                const float ih = static_cast<float>(app.hero_art->GetHeight());
                const float scale = std::max(static_cast<float>(hw) / iw, static_cast<float>(hh) / ih);
                const float dw = iw * scale;
                const float dh = ih * scale;
                const float dx = static_cast<float>(hx) + (static_cast<float>(hw) - dw) * 0.25f;
                const float dy = static_cast<float>(hy) + (static_cast<float>(hh) - dh) * 0.35f;
                g.DrawImage(app.hero_art.get(), dx, dy, dw, dh);

                Gdiplus::LinearGradientBrush vig(
                    Gdiplus::Point(hx, hy + hh / 3), Gdiplus::Point(hx, hy + hh),
                    Gdiplus::Color(25, 10, 22, 30), Gdiplus::Color(235, 9, 20, 28));
                g.FillRectangle(&vig, hx, hy + hh / 3, hw, hh - hh / 3 + 2);
            } else {
                draw_wakfu_portal_and_eliacube(
                    g, static_cast<Gdiplus::REAL>(hx + hw / 2),
                    static_cast<Gdiplus::REAL>(hy + app.sx(76)),
                    static_cast<Gdiplus::REAL>(app.sx(64)));
            }

            Gdiplus::SolidBrush b_title_glow(Gdiplus::Color(220, 56, 226, 240));
            g.FillRectangle(&b_title_glow, hx + app.sx(14), hy + hh - app.sx(56), app.sx(44), app.sx(2));

            g.Restore(st);

            Gdiplus::Pen hero_gold(gp_col(kColGold, 220), 1.6f);
            g.DrawPath(&hero_gold, &clip_path);
        }

        // Game data status card below Hero Artwork
        const int sy = hy + hh + app.sx(10);
        const int sh = app.sx(38);
        draw_wakfu_card(g, hx, sy, hw, sh, app.sx(7), false);
        const COLORREF dot_col = app.game_ready ? kColOkEmerald : kColWarnAmber;
        Gdiplus::SolidBrush dot_br(gp_col(dot_col));
        const int dot_sz = app.sx(8);
        g.FillEllipse(&dot_br, hx + app.sx(12), sy + (sh - dot_sz) / 2, dot_sz, dot_sz);

        // Right Content Area Header + Wakfu Stone Cards
        const int cx = side_w + app.sx(20);
        const int cw_right = cw - side_w - app.sx(36);

        Gdiplus::LinearGradientBrush hdr_line(
            Gdiplus::Point(cx, 0), Gdiplus::Point(cx + cw_right, 0),
            gp_col(kColCyan, 220), gp_col(kColGold, 90));
        Gdiplus::Pen hdr_pen(&hdr_line, 2.0f);
        g.DrawLine(&hdr_pen, cx, app.sx(58), cx + cw_right, app.sx(58));

        if (app.current_tab == 0) {
            draw_wakfu_card(g, cx, app.sx(72), cw_right, app.sx(196), app.sx(10));
            draw_wakfu_card(g, cx, app.sx(282), cw_right, app.sx(336), app.sx(10));
        } else if (app.current_tab == 1) {
            draw_wakfu_card(g, cx, app.sx(72), cw_right, app.sx(246), app.sx(10));
            draw_wakfu_card(g, cx, app.sx(332), cw_right, app.sx(286), app.sx(10));

            const RECT& vr = app.volume_bar_rc;
            const int vw = vr.right - vr.left;
            const int vh = vr.bottom - vr.top;
            if (vw > 0 && vh > 0) {
                Gdiplus::GraphicsPath track_p;
                const int bar_h = app.sx(10);
                const int bar_y = vr.top + (vh - bar_h) / 2;
                add_round_rect_path(track_p, static_cast<Gdiplus::REAL>(vr.left), static_cast<Gdiplus::REAL>(bar_y),
                                    static_cast<Gdiplus::REAL>(vw), static_cast<Gdiplus::REAL>(bar_h),
                                    static_cast<Gdiplus::REAL>(bar_h / 2));
                Gdiplus::SolidBrush track_bg(gp_col(RGB(10, 20, 28)));
                g.FillPath(&track_bg, &track_p);

                const float ratio = static_cast<float>(std::min(app.volume_val, 100U)) / 100.0f;
                const int fill_w = std::max(bar_h, static_cast<int>(std::lround(vw * ratio)));
                if (app.volume_val > 0U) {
                    Gdiplus::GraphicsPath fill_p;
                    add_round_rect_path(fill_p, static_cast<Gdiplus::REAL>(vr.left), static_cast<Gdiplus::REAL>(bar_y),
                                        static_cast<Gdiplus::REAL>(fill_w), static_cast<Gdiplus::REAL>(bar_h),
                                        static_cast<Gdiplus::REAL>(bar_h / 2));
                    Gdiplus::LinearGradientBrush energy(
                        Gdiplus::Point(vr.left, bar_y), Gdiplus::Point(vr.right, bar_y),
                        gp_col(kColCyanMid), gp_col(kColCyan));
                    g.FillPath(&energy, &fill_p);
                }
                Gdiplus::Pen track_pen(gp_col(kColBorderTeal), 1.0f);
                g.DrawPath(&track_pen, &track_p);

                const int kx = vr.left + static_cast<int>(std::lround((vw - app.sx(12)) * ratio)) + app.sx(6);
                const int ky = vr.top + vh / 2;
                const int kr = app.sx(8);
                Gdiplus::PointF diamond[4] = {
                    {static_cast<Gdiplus::REAL>(kx), static_cast<Gdiplus::REAL>(ky - kr)},
                    {static_cast<Gdiplus::REAL>(kx + kr), static_cast<Gdiplus::REAL>(ky)},
                    {static_cast<Gdiplus::REAL>(kx), static_cast<Gdiplus::REAL>(ky + kr)},
                    {static_cast<Gdiplus::REAL>(kx - kr), static_cast<Gdiplus::REAL>(ky)},
                };
                Gdiplus::SolidBrush thumb_fill(gp_col(kColGold));
                Gdiplus::Pen thumb_rim(gp_col(kColIvory), 1.4f);
                g.FillPolygon(&thumb_fill, diamond, 4);
                g.DrawPolygon(&thumb_rim, diamond, 4);
            }
        } else {
            draw_wakfu_card(g, cx, app.sx(72), cw_right, app.sx(546), app.sx(10));
        }
    }

    SetBkMode(mem_dc, TRANSPARENT);
    const int hx = app.sx(16);
    const int side_w = app.sx(274);
    const int hw = side_w - app.sx(32);
    const int hy = app.sx(16);
    const int hh = app.sx(196);

    HGDIOBJ old_f = SelectObject(mem_dc, app.font_title);
    SetTextColor(mem_dc, kColIvory);
    RECT t_rc{hx + app.sx(14), hy + hh - app.sx(48), hx + hw - app.sx(10), hy + hh - app.sx(22)};
    DrawTextW(mem_dc, L"Islands of Wakfu", -1, &t_rc, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(mem_dc, app.font_small);
    SetTextColor(mem_dc, kColCyan);
    RECT sub_rc{hx + app.sx(14), hy + hh - app.sx(23), hx + hw - app.sx(10), hy + hh - app.sx(5)};
    DrawTextW(mem_dc, L"Edizione PC  \x2022  Vulkan 1.3", -1, &sub_rc, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    const int sy = hy + hh + app.sx(10);
    const int sh = app.sx(38);
    SelectObject(mem_dc, app.font_bold);
    SetTextColor(mem_dc, app.game_ready ? kColOkEmerald : kColWarnAmber);
    RECT st_rc{hx + app.sx(26), sy, hx + hw - app.sx(8), sy + sh};
    DrawTextW(mem_dc,
              app.game_ready ? L"File di gioco: Pronti" : L"Inserisci i file in game/",
              -1, &st_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    const int cx = side_w + app.sx(20);
    const int cw_right = cw - side_w - app.sx(36);
    SelectObject(mem_dc, app.font_title);
    SetTextColor(mem_dc, kColIvory);
    RECT rh_rc{cx, app.sx(20), cx + cw_right, app.sx(52)};
    const wchar_t* hdr_txt = (app.current_tab == 0) ? L"Impostazioni Video & Grafica"
                           : (app.current_tab == 1) ? L"Audio WASAPI & Utilit\x00E0"
                                                    : L"Comandi Tastiera & Gamepad Xbox";
    DrawTextW(mem_dc, hdr_txt, -1, &rh_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(mem_dc, app.font_section);
    SetTextColor(mem_dc, kColGold);
    if (app.current_tab == 0) {
        RECT s1{cx + app.sx(18), app.sx(84), cx + cw_right - app.sx(18), app.sx(108)};
        DrawTextW(mem_dc, L"FINESTRA, SCHERMO & CONTATORE FPS", -1, &s1, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        RECT s2{cx + app.sx(18), app.sx(294), cx + cw_right - app.sx(18), app.sx(318)};
        DrawTextW(mem_dc, L"QUALIT\x00C0 RENDERING & FRAME RATE (FINO A 240 FPS)", -1, &s2, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    } else if (app.current_tab == 1) {
        RECT s1{cx + app.sx(18), app.sx(84), cx + cw_right - app.sx(18), app.sx(108)};
        DrawTextW(mem_dc, L"AUDIO WASAPI & PREFERENZE AVVIO", -1, &s1, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        RECT s2{cx + app.sx(18), app.sx(344), cx + cw_right - app.sx(18), app.sx(368)};
        DrawTextW(mem_dc, L"CARTELLE LOCALI & FILE DI GIOCO", -1, &s2, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

        wchar_t vbuf[16]{};
        std::swprintf(vbuf, std::size(vbuf), L"%u%%", app.volume_val);
        SelectObject(mem_dc, app.font_bold);
        SetTextColor(mem_dc, kColCyan);
        RECT vtxt{app.volume_bar_rc.right + app.sx(12), app.volume_bar_rc.top,
                  app.volume_bar_rc.right + app.sx(64), app.volume_bar_rc.bottom};
        DrawTextW(mem_dc, vbuf, -1, &vtxt, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    } else {
        RECT s1{cx + app.sx(18), app.sx(84), cx + cw_right - app.sx(18), app.sx(108)};
        DrawTextW(mem_dc, L"MAPPATURA ATTIVA IN TEMPO REALE (GIOCATORE 1)", -1, &s1, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    }

    SelectObject(mem_dc, old_f);
    BitBlt(hdc, 0, 0, cw, ch, mem_dc, 0, 0, SRCCOPY);
    SelectObject(mem_dc, old_bmp);
    DeleteObject(mem_bmp);
    DeleteDC(mem_dc);
}

void draw_owner_button(const DRAWITEMSTRUCT* dis, const LauncherApp& app) {
    if (!dis) return;
    HDC hdc = dis->hDC;
    const RECT& rc = dis->rcItem;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    const int id = static_cast<int>(dis->CtlID);
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    const bool hovered = (app.hovered_id == id);

    const bool is_sidebar = (id >= ID_NAV_VIDEO && id <= ID_NAV_CONTROLS) ||
                            id == ID_BTN_PLAY || id == ID_BTN_SAVE || id == ID_BTN_DEFAULTS;
    FillRect(hdc, &rc, is_sidebar ? app.brush_bg : app.brush_card);

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    if (id == ID_BTN_PLAY) {
        Gdiplus::GraphicsPath p;
        add_round_rect_path(p, 1.0f, 1.0f, static_cast<Gdiplus::REAL>(w - 2),
                            static_cast<Gdiplus::REAL>(h - 2), static_cast<Gdiplus::REAL>(app.sx(9)));
        Gdiplus::LinearGradientBrush grad(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            gp_col(pressed ? RGB(24, 150, 168) : (hovered ? RGB(66, 232, 245) : RGB(44, 198, 214))),
            gp_col(pressed ? RGB(16, 102, 120) : RGB(22, 134, 152)));
        g.FillPath(&grad, &p);
        Gdiplus::Pen gold_rim(gp_col(kColGold, 245), 1.8f);
        g.DrawPath(&gold_rim, &p);

        SetBkMode(hdc, TRANSPARENT);
        HGDIOBJ old_f = SelectObject(hdc, app.font_play);
        SetTextColor(hdc, RGB(8, 20, 28));
        RECT tr{0, 0, w, h};
        DrawTextW(hdc, L"\x25B6   GIOCA", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old_f);
        return;
    }

    if (id == ID_NAV_VIDEO || id == ID_NAV_AUDIO || id == ID_NAV_CONTROLS) {
        const int tab_idx = id - ID_NAV_VIDEO;
        const bool active = (app.current_tab == tab_idx);
        Gdiplus::GraphicsPath p;
        add_round_rect_path(p, 1.0f, 1.0f, static_cast<Gdiplus::REAL>(w - 2),
                            static_cast<Gdiplus::REAL>(h - 2), static_cast<Gdiplus::REAL>(app.sx(7)));
        Gdiplus::LinearGradientBrush grad(
            Gdiplus::Point(0, 0), Gdiplus::Point(w, 0),
            gp_col(active ? RGB(24, 62, 82) : (hovered ? RGB(20, 44, 60) : RGB(15, 32, 44))),
            gp_col(active ? RGB(16, 42, 58) : RGB(13, 27, 38)));
        g.FillPath(&grad, &p);

        Gdiplus::Pen rim(gp_col(active ? kColCyan : (hovered ? kColGoldDark : RGB(30, 62, 80))), active ? 1.5f : 1.0f);
        g.DrawPath(&rim, &p);

        if (active) {
            Gdiplus::SolidBrush bar(gp_col(kColGold));
            g.FillRectangle(&bar, app.sx(3), app.sx(7), app.sx(4), h - app.sx(14));
        }

        const float rx = static_cast<float>(app.sx(20));
        const float ry = static_cast<float>(h) * 0.5f;
        const float rr = static_cast<float>(app.sx(5));
        Gdiplus::PointF dia[4] = {{rx, ry - rr}, {rx + rr, ry}, {rx, ry + rr}, {rx - rr, ry}};
        Gdiplus::SolidBrush dia_br(gp_col(active ? kColCyan : kColGoldDark));
        g.FillPolygon(&dia_br, dia, 4);

        const wchar_t* label = (tab_idx == 0) ? L"Video & Grafica"
                             : (tab_idx == 1) ? L"Audio & Gioco"
                                              : L"Comandi";
        SetBkMode(hdc, TRANSPARENT);
        HGDIOBJ old_f = SelectObject(hdc, active ? app.font_bold : app.font_ui);
        SetTextColor(hdc, active ? kColIvory : kColMuted);
        RECT tr{app.sx(34), 0, w - app.sx(10), h};
        DrawTextW(hdc, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old_f);
        return;
    }

    if (id == ID_CHK_VSYNC || id == ID_CHK_SHOW_FPS || id == ID_CHK_MUTE_BG || id == ID_CHK_SKIP_INTRO) {
        const bool checked = (id == ID_CHK_VSYNC) ? app.vsync_checked
                           : (id == ID_CHK_SHOW_FPS) ? app.show_fps_checked
                           : (id == ID_CHK_MUTE_BG) ? app.mute_bg_checked
                                                    : app.skip_intro_checked;
        const int pill_w = app.sx(42);
        const int pill_h = app.sx(22);
        const int pill_y = (h - pill_h) / 2;
        Gdiplus::GraphicsPath pill;
        add_round_rect_path(pill, 1.0f, static_cast<Gdiplus::REAL>(pill_y),
                            static_cast<Gdiplus::REAL>(pill_w), static_cast<Gdiplus::REAL>(pill_h),
                            static_cast<Gdiplus::REAL>(pill_h / 2));
        Gdiplus::SolidBrush pill_bg(gp_col(checked ? RGB(26, 126, 144) : RGB(14, 28, 38)));
        g.FillPath(&pill_bg, &pill);
        Gdiplus::Pen pill_rim(gp_col(checked ? kColCyan : kColBorderTeal), 1.3f);
        g.DrawPath(&pill_rim, &pill);

        const int knob_d = pill_h - app.sx(6);
        const int knob_x = checked ? (1 + pill_w - knob_d - app.sx(3)) : (1 + app.sx(3));
        const int knob_y = pill_y + app.sx(3);
        Gdiplus::SolidBrush knob_br(gp_col(checked ? kColIvory : kColMuted));
        g.FillEllipse(&knob_br, knob_x, knob_y, knob_d, knob_d);

        wchar_t text_buf[256]{};
        GetWindowTextW(dis->hwndItem, text_buf, static_cast<int>(std::size(text_buf)));
        SetBkMode(hdc, TRANSPARENT);
        HGDIOBJ old_f = SelectObject(hdc, checked ? app.font_bold : app.font_ui);
        SetTextColor(hdc, checked ? kColIvory : kColMuted);
        RECT tr{pill_w + app.sx(12), 0, w, h};
        DrawTextW(hdc, text_buf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, old_f);
        return;
    }

    Gdiplus::GraphicsPath p;
    add_round_rect_path(p, 1.0f, 1.0f, static_cast<Gdiplus::REAL>(w - 2),
                        static_cast<Gdiplus::REAL>(h - 2), static_cast<Gdiplus::REAL>(app.sx(6)));
    Gdiplus::LinearGradientBrush grad(
        Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
        gp_col(pressed ? RGB(18, 38, 52) : (hovered ? RGB(34, 70, 92) : RGB(24, 52, 70))),
        gp_col(RGB(16, 36, 50)));
    g.FillPath(&grad, &p);
    Gdiplus::Pen rim(gp_col(hovered ? kColCyan : kColGoldDark), 1.2f);
    g.DrawPath(&rim, &p);

    wchar_t text_buf[256]{};
    GetWindowTextW(dis->hwndItem, text_buf, static_cast<int>(std::size(text_buf)));
    SetBkMode(hdc, TRANSPARENT);
    HGDIOBJ old_f = SelectObject(hdc, app.font_bold);
    SetTextColor(hdc, kColIvory);
    RECT tr{0, 0, w, h};
    DrawTextW(hdc, text_buf, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, old_f);
}

void draw_owner_combo(const DRAWITEMSTRUCT* dis, const LauncherApp& app) {
    if (!dis) return;
    HDC hdc = dis->hDC;
    const RECT& rc = dis->rcItem;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    const bool is_edit = (dis->itemState & ODS_COMBOBOXEDIT) != 0;
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;

    COLORREF bg = kColCardInner;
    COLORREF fg = kColIvory;
        if (is_edit) {
        } else if (selected) {
            bg = RGB(28, 78, 98);
            fg = kColCyan;
        }

    HBRUSH br = CreateSolidBrush(bg);
    FillRect(hdc, &rc, br);
    DeleteObject(br);

    if (dis->itemID != static_cast<UINT>(-1)) {
        wchar_t text[256]{};
        const LRESULT len = SendMessageW(dis->hwndItem, CB_GETLBTEXTLEN, dis->itemID, 0);
        if (len >= 0 && len < static_cast<LRESULT>(std::size(text))) {
            SendMessageW(dis->hwndItem, CB_GETLBTEXT, dis->itemID, reinterpret_cast<LPARAM>(text));
            SetBkMode(hdc, TRANSPARENT);
            HGDIOBJ old_f = SelectObject(hdc, is_edit ? app.font_bold : app.font_ui);
            SetTextColor(hdc, fg);
            RECT tr = rc;
            tr.left += app.sx(8);
            tr.right -= is_edit ? app.sx(26) : app.sx(6);
            DrawTextW(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(hdc, old_f);
        }
    }
}

void draw_owner_listview(const DRAWITEMSTRUCT* dis, const LauncherApp& app) {
    if (!dis || dis->itemID == static_cast<UINT>(-1)) return;
    const size_t idx = static_cast<size_t>(dis->itemID);
    if (idx >= wakfu::kControlBindingCount) return;

    HDC hdc = dis->hDC;
    const RECT& rc = dis->rcItem;
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;
    const COLORREF row_bg = selected ? RGB(28, 72, 92) : ((idx % 2U == 0U) ? kColCardInner : kColRowAlt);

    HBRUSH br = CreateSolidBrush(row_bg);
    FillRect(hdc, &rc, br);
    DeleteObject(br);

    HPEN sep = CreatePen(PS_SOLID, 1, RGB(28, 58, 76));
    HGDIOBJ old_p = SelectObject(hdc, sep);
    MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr);
    LineTo(hdc, rc.right, rc.bottom - 1);
    SelectObject(hdc, old_p);
    DeleteObject(sep);

    const auto& entry = wakfu::kControlBindings[idx];
    const wchar_t* texts[3] = {entry.action_label, entry.keyboard_label, entry.gamepad_label};
    const COLORREF cols[3] = {kColIvory, kColCyan, kColGold};

    SetBkMode(hdc, TRANSPARENT);
    int x = rc.left;
    for (int col = 0; col < 3; ++col) {
        const int col_w = ListView_GetColumnWidth(app.lv_controls, col);
        RECT cell{x + app.sx(10), rc.top, x + col_w - app.sx(6), rc.bottom};
        HGDIOBJ old_f = SelectObject(hdc, col == 0 ? app.font_bold : app.font_ui);
        SetTextColor(hdc, cols[col]);
        DrawTextW(hdc, texts[col], -1, &cell, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, old_f);
        x += col_w;
    }
}

void launch_game(LauncherApp& app) {
    if (!save_ui_config(app)) {
        return;
    }
    const std::filesystem::path game_exe = find_game_executable(app);
    if (game_exe.empty()) {
        MessageBoxW(app.hwnd,
                    L"Impossibile trovare wakfu_recomp.exe in runtime/, nella cartella corrente o in build/.",
                    L"Islands of Wakfu - Eseguibile non trovato", MB_ICONERROR | MB_OK);
        return;
    }

    const std::filesystem::path game_dir = wakfu::resolve_game_data_dir(app.project_root);
    if (!wakfu::has_usable_game_input(game_dir)) {
        std::error_code ec;
        std::filesystem::create_directories(game_dir, ec);
        const std::wstring prompt =
            L"La cartella dei file di gioco non contiene ancora i dati di Islands of Wakfu:\n\n" +
            game_dir.wstring() +
            L"\n\nCopia all'interno di questa cartella il pacchetto XBLA originale "
            L"(es. cartella 584109AA / file LIVE) oppure i file gi\x00E0 estratti (default.xex e Media).\n\n"
            L"Vuoi aprire ora la cartella dei file di gioco?";
        const int choice = MessageBoxW(
            app.hwnd,
            prompt.c_str(),
            L"Islands of Wakfu - File di gioco mancanti",
            MB_ICONWARNING | MB_YESNO);
        if (choice == IDYES) {
            ShellExecuteW(app.hwnd, L"open", game_dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        set_status_text(app, L"Inserisci i file di gioco in game/ prima di avviare.");
        return;
    }

    set_status_text(app, L"Verifica e preparazione file di gioco in corso...");
    UpdateWindow(app.hwnd);
    std::string prep_err;
    if (!wakfu::prepare_game_data_directory(game_dir, &prep_err)) {
        const std::wstring werr = L"Preparazione file di gioco non riuscita:\n\n" + utf8_to_wide(prep_err);
        set_status_text(app, L"Errore preparazione file di gioco.");
        MessageBoxW(app.hwnd, werr.c_str(), L"Islands of Wakfu - File di gioco non validi", MB_ICONERROR | MB_OK);
        return;
    }
    refresh_game_status(app);

    std::wstring cmdline = L"\"" + game_exe.wstring() + L"\" --gpu --config \"" +
                           app.config_path.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        game_exe.wstring().c_str(),
        cmdline.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        app.project_root.wstring().c_str(),
        &si,
        &pi);
    if (!ok) {
        const DWORD err = GetLastError();
        wchar_t buf[256]{};
        std::swprintf(buf, std::size(buf),
                      L"Avvio di wakfu_recomp.exe fallito (codice errore Win32 %lu).", err);
        MessageBoxW(app.hwnd, buf, L"Islands of Wakfu - Errore Avvio", MB_ICONERROR | MB_OK);
        return;
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    DestroyWindow(app.hwnd);
}

LRESULT CALLBACK wakfu_combo_subclass_proc(HWND hwnd,
                                           UINT msg,
                                           WPARAM wparam,
                                           LPARAM lparam,
                                           UINT_PTR,
                                           DWORD_PTR ref_data) {
    const auto* app = reinterpret_cast<const LauncherApp*>(ref_data);
    if (msg == WM_PAINT && app) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;

        HBRUSH bg = CreateSolidBrush(RGB(14, 30, 42));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        HPEN rim = CreatePen(PS_SOLID, 1, kColBorderTeal);
        HGDIOBJ op = SelectObject(hdc, rim);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, 0, 0, w, h);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(rim);

        const LRESULT sel = SendMessageW(hwnd, CB_GETCURSEL, 0, 0);
        if (sel != CB_ERR) {
            wchar_t text[256]{};
            const LRESULT len = SendMessageW(hwnd, CB_GETLBTEXTLEN, static_cast<WPARAM>(sel), 0);
            if (len >= 0 && len < static_cast<LRESULT>(std::size(text))) {
                SendMessageW(hwnd, CB_GETLBTEXT, static_cast<WPARAM>(sel), reinterpret_cast<LPARAM>(text));
                SetBkMode(hdc, TRANSPARENT);
                HGDIOBJ of = SelectObject(hdc, app->font_bold);
                SetTextColor(hdc, kColIvory);
                RECT tr{app->sx(10), 0, std::max(app->sx(20), w - app->sx(28)), h};
                DrawTextW(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(hdc, of);
            }
        }

        // Gold dropdown chevron
        const int cx = w - app->sx(14);
        const int cy = h / 2;
        const int sz = app->sx(4);
        POINT tri[3] = {{cx - sz, cy - sz / 2}, {cx + sz, cy - sz / 2}, {cx, cy + sz / 2 + 1}};
        HBRUSH chev_br = CreateSolidBrush(kColGold);
        HPEN chev_pen = CreatePen(PS_SOLID, 1, kColGold);
        op = SelectObject(hdc, chev_pen);
        ob = SelectObject(hdc, chev_br);
        Polygon(hdc, tri, 3);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(chev_pen);
        DeleteObject(chev_br);

        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK wakfu_listview_subclass_proc(HWND hwnd,
                                              UINT msg,
                                              WPARAM wparam,
                                              LPARAM lparam,
                                              UINT_PTR,
                                              DWORD_PTR ref_data) {
    const auto* app = reinterpret_cast<const LauncherApp*>(ref_data);
    if (msg == WM_NOTIFY && app) {
        const auto* nm = reinterpret_cast<const NMHDR*>(lparam);
        if (nm && nm->hwndFrom == app->lv_header && nm->code == NM_CUSTOMDRAW) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lparam);
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                HBRUSH hbr = CreateSolidBrush(RGB(14, 32, 46));
                FillRect(cd->hdc, &cd->rc, hbr);
                DeleteObject(hbr);
                return CDRF_NOTIFYITEMDRAW;
            }
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                HBRUSH hbr = CreateSolidBrush(RGB(14, 32, 46));
                FillRect(cd->hdc, &cd->rc, hbr);
                DeleteObject(hbr);

                HPEN rim = CreatePen(PS_SOLID, 1, kColGoldDark);
                HGDIOBJ op = SelectObject(cd->hdc, rim);
                MoveToEx(cd->hdc, cd->rc.left, cd->rc.bottom - 1, nullptr);
                LineTo(cd->hdc, cd->rc.right, cd->rc.bottom - 1);
                MoveToEx(cd->hdc, cd->rc.right - 1, cd->rc.top + app->sx(4), nullptr);
                LineTo(cd->hdc, cd->rc.right - 1, cd->rc.bottom - app->sx(4));
                SelectObject(cd->hdc, op);
                DeleteObject(rim);

                wchar_t txt[128]{};
                HDITEMW hdi{};
                hdi.mask = HDI_TEXT;
                hdi.pszText = txt;
                hdi.cchTextMax = static_cast<int>(std::size(txt));
                Header_GetItem(app->lv_header, static_cast<int>(cd->dwItemSpec), &hdi);

                SetBkMode(cd->hdc, TRANSPARENT);
                HGDIOBJ of = SelectObject(cd->hdc, app->font_bold);
                SetTextColor(cd->hdc, kColGold);
                RECT tr = cd->rc;
                tr.left += app->sx(10);
                DrawTextW(cd->hdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(cd->hdc, of);
                return CDRF_SKIPDEFAULT;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wparam, lparam);
}

void build_controls_ui(HWND hwnd, LauncherApp& app) {
    app.dpi = 96U;
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        if (auto fn = reinterpret_cast<GetDpiForWindowFn>(
                reinterpret_cast<void*>(GetProcAddress(u32, "GetDpiForWindow")))) {
            const UINT d = fn(hwnd);
            if (d >= 72U) app.dpi = d;
        }
    }
    if (app.dpi == 96U) {
        HDC dc = GetDC(hwnd);
        if (dc) {
            const int d = GetDeviceCaps(dc, LOGPIXELSX);
            if (d >= 72) app.dpi = static_cast<UINT>(d);
            ReleaseDC(hwnd, dc);
        }
    }

    app.font_ui = make_ui_font(9, app.dpi, FW_NORMAL);
    app.font_bold = make_ui_font(9, app.dpi, FW_SEMIBOLD);
    app.font_title = make_ui_font(15, app.dpi, FW_BOLD);
    app.font_section = make_ui_font(8, app.dpi, FW_BOLD);
    app.font_subtitle = make_ui_font(9, app.dpi, FW_NORMAL);
    app.font_small = make_ui_font(8, app.dpi, FW_NORMAL);
    app.font_play = make_ui_font(12, app.dpi, FW_BOLD);

    app.brush_bg = CreateSolidBrush(kColBgDeep);
    app.brush_card = CreateSolidBrush(kColCard);
    app.brush_dropdown = CreateSolidBrush(kColCardInner);

    RECT crc{};
    GetClientRect(hwnd, &crc);
    const int cw = crc.right - crc.left;
    const int ch = crc.bottom - crc.top;
    const int side_w = app.sx(274);

    // Sidebar Controls
    const int sx_pad = app.sx(16);
    const int sb_w = side_w - sx_pad * 2;
    const int nav_y0 = app.sx(272);
    const int nav_h = app.sx(42);
    const int nav_gap = app.sx(8);

    auto make_owner_btn = [&](int id, const wchar_t* text, int x, int y, int w, int h) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), app.hinst, nullptr);
        return b;
    };

    app.nav_video = make_owner_btn(ID_NAV_VIDEO, L"Video & Grafica", sx_pad, nav_y0, sb_w, nav_h);
    app.nav_audio = make_owner_btn(ID_NAV_AUDIO, L"Audio & Gioco", sx_pad, nav_y0 + (nav_h + nav_gap), sb_w, nav_h);
    app.nav_controls = make_owner_btn(ID_NAV_CONTROLS, L"Comandi", sx_pad, nav_y0 + 2 * (nav_h + nav_gap), sb_w, nav_h);

    const int play_y = ch - app.sx(150);
    app.btn_play = make_owner_btn(ID_BTN_PLAY, L"GIOCA", sx_pad, play_y, sb_w, app.sx(50));
    const int half_w = (sb_w - app.sx(8)) / 2;
    const int sec_y = play_y + app.sx(58);
    app.btn_save = make_owner_btn(ID_BTN_SAVE, L"Salva", sx_pad, sec_y, half_w, app.sx(34));
    app.btn_defaults = make_owner_btn(ID_BTN_DEFAULTS, L"Predefiniti", sx_pad + half_w + app.sx(8), sec_y,
                                      sb_w - half_w - app.sx(8), app.sx(34));

    app.lbl_status = CreateWindowExW(
        0, L"STATIC", L"Pronto.",
        WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS,
        sx_pad, ch - app.sx(32), sb_w, app.sx(20),
        hwnd, reinterpret_cast<HMENU>(ID_LBL_STATUS), app.hinst, nullptr);
    set_ctrl_font(app.lbl_status, app.font_small);

    // Right Panel Helpers
    const int cx = side_w + app.sx(20);
    const int cw_right = cw - side_w - app.sx(36);
    const int px = cx + app.sx(18);
    const int pw = cw_right - app.sx(36);
    const int lbl_w = app.sx(196);
    const int ctrl_x = px + lbl_w + app.sx(12);
    const int ctrl_w = pw - lbl_w - app.sx(12);

    auto make_label = [&](const wchar_t* text, int x, int y, int w, int h, HFONT f,
                          std::vector<HWND>& bucket) {
        HWND lbl = CreateWindowExW(
            0, L"STATIC", text,
            WS_CHILD | SS_LEFT | SS_NOPREFIX,
            x, y, w, h, hwnd, nullptr, app.hinst, nullptr);
        set_ctrl_font(lbl, f);
        bucket.push_back(lbl);
        return lbl;
    };
    auto make_combo = [&](int id, int x, int y, int w, std::vector<HWND>& bucket) {
        HWND cb = CreateWindowExW(
            0, L"COMBOBOX", L"",
            WS_CHILD | WS_TABSTOP | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
            x, y, w, app.sx(240), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            app.hinst, nullptr);
        set_ctrl_font(cb, app.font_bold);
        SendMessageW(cb, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), app.sx(26));
        SendMessageW(cb, CB_SETITEMHEIGHT, 0, app.sx(24));
        SetWindowSubclass(cb, &wakfu_combo_subclass_proc, 1, reinterpret_cast<DWORD_PTR>(&app));
        bucket.push_back(cb);
        return cb;
    };
    auto make_toggle = [&](int id, const wchar_t* text, int x, int y, int w,
                           std::vector<HWND>& bucket) {
        HWND b = CreateWindowExW(
            0, L"BUTTON", text,
            WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
            x, y, w, app.sx(28), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            app.hinst, nullptr);
        bucket.push_back(b);
        return b;
    };

    // Tab 0: Video & Grafica
    int y0 = app.sx(118);
    make_label(L"Modalit\x00E0 schermo:", px, y0 + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_display_mode = make_combo(ID_CB_DISPLAY_MODE, ctrl_x, y0, ctrl_w, app.tab0_ctrls);
    SendMessageW(app.cb_display_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Finestra"));
    SendMessageW(app.cb_display_mode, CB_ADDSTRING, 0,
                 reinterpret_cast<LPARAM>(L"Finestra senza bordi (Borderless)"));
    SendMessageW(app.cb_display_mode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Schermo intero"));
    y0 += app.sx(38);

    make_label(L"Risoluzione finestra:", px, y0 + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_resolution = make_combo(ID_CB_RESOLUTION, ctrl_x, y0, ctrl_w, app.tab0_ctrls);
    y0 += app.sx(38);

    make_label(L"Sincronia & HUD:", px, y0 + app.sx(4), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.chk_vsync = make_toggle(ID_CHK_VSYNC, L"V-Sync (Vulkan FIFO)", ctrl_x, y0, app.sx(182), app.tab0_ctrls);
    app.chk_show_fps = make_toggle(ID_CHK_SHOW_FPS, L"Contatore FPS (F3)", ctrl_x + app.sx(188), y0,
                                   ctrl_w - app.sx(188), app.tab0_ctrls);
    y0 += app.sx(32);
    make_label(L"Scorciatoie in-game: Alt + Invio (Schermo intero)  \x2022  F3 (Mostra/Nascondi FPS)",
               px, y0, pw, app.sx(18), app.font_small, app.tab0_ctrls);

    int y0b = app.sx(326);
    make_label(L"Scala risoluzione interna:", px, y0b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_internal_scale = make_combo(ID_CB_INTERNAL_SCALE, ctrl_x, y0b, ctrl_w, app.tab0_ctrls);
    for (const auto& sp : kScalePresets) {
        SendMessageW(app.cb_internal_scale, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(sp.label));
    }
    y0b += app.sx(34);
    make_label(L"Scala 3D, personaggi .apm e prop .apb mantenendo aspect 16:9.",
               ctrl_x, y0b, ctrl_w, app.sx(22), app.font_small, app.tab0_ctrls);
    y0b += app.sx(28);

    make_label(L"Antialiasing:", px, y0b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_antialiasing = make_combo(ID_CB_ANTIALIASING, ctrl_x, y0b, ctrl_w, app.tab0_ctrls);
    SendMessageW(app.cb_antialiasing, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off"));
    SendMessageW(app.cb_antialiasing, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"FXAA (Post-Process)"));
    y0b += app.sx(42);

    make_label(L"Filtro anisotropico (2D):", px, y0b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_anisotropy = make_combo(ID_CB_ANISOTROPY, ctrl_x, y0b, ctrl_w, app.tab0_ctrls);
    SendMessageW(app.cb_anisotropy, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Off (1x)"));
    SendMessageW(app.cb_anisotropy, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"4x"));
    SendMessageW(app.cb_anisotropy, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"8x"));
    SendMessageW(app.cb_anisotropy, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"16x"));
    y0b += app.sx(42);

    make_label(L"Limite Frame Rate (FPS):", px, y0b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab0_ctrls);
    app.cb_fps_cap = make_combo(ID_CB_FPS_CAP, ctrl_x, y0b, ctrl_w, app.tab0_ctrls);
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"60 FPS  (Nativo Xbox 360)"));
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"120 FPS"));
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"144 FPS"));
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"165 FPS"));
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"240 FPS"));
    SendMessageW(app.cb_fps_cap, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Sbloccato  (Illimitato)"));
    y0b += app.sx(34);
    make_label(L"Disattiva V-Sync se il monitor ha frequenza inferiore al limite FPS scelto.",
               ctrl_x, y0b, ctrl_w, app.sx(24), app.font_small, app.tab0_ctrls);

    // Tab 1: Audio & Gioco
    int y1 = app.sx(124);
    make_label(L"Volume Master (WASAPI):", px, y1 + app.sx(4), lbl_w, app.sx(22), app.font_bold, app.tab1_ctrls);
    app.volume_bar_rc = RECT{ctrl_x, y1, ctrl_x + ctrl_w - app.sx(68), y1 + app.sx(28)};
    y1 += app.sx(52);

    make_label(L"Audio in background:", px, y1 + app.sx(4), lbl_w, app.sx(22), app.font_bold, app.tab1_ctrls);
    app.chk_mute_bg = make_toggle(
        ID_CHK_MUTE_BG, L"Silenzia l'audio quando la finestra perde il focus",
        ctrl_x, y1, ctrl_w, app.tab1_ctrls);
    y1 += app.sx(50);

    make_label(L"Avvio rapido:", px, y1 + app.sx(4), lbl_w, app.sx(22), app.font_bold, app.tab1_ctrls);
    app.chk_skip_intro = make_toggle(
        ID_CHK_SKIP_INTRO, L"Salta loghi introduttivi (avanza fino al menu principale)",
        ctrl_x, y1, ctrl_w, app.tab1_ctrls);

    int y1b = app.sx(382);
    make_label(L"Cartella salvataggi:", px, y1b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab1_ctrls);
    app.btn_open_saves = CreateWindowExW(
        0, L"BUTTON", L"Apri saves/ in Esplora File",
        WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
        ctrl_x, y1b, app.sx(240), app.sx(34),
        hwnd, reinterpret_cast<HMENU>(ID_BTN_OPEN_SAVES), app.hinst, nullptr);
    app.tab1_ctrls.push_back(app.btn_open_saves);
    y1b += app.sx(40);
    make_label((L"Percorso: " + app.saves_dir.wstring()).c_str(),
               ctrl_x, y1b, ctrl_w, app.sx(20), app.font_small, app.tab1_ctrls);
    y1b += app.sx(38);

    make_label(L"File originali di gioco:", px, y1b + app.sx(6), lbl_w, app.sx(22), app.font_bold, app.tab1_ctrls);
    app.btn_open_game = CreateWindowExW(
        0, L"BUTTON", L"Apri game/ in Esplora File",
        WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
        ctrl_x, y1b, app.sx(240), app.sx(34),
        hwnd, reinterpret_cast<HMENU>(ID_BTN_OPEN_GAME), app.hinst, nullptr);
    app.tab1_ctrls.push_back(app.btn_open_game);
    y1b += app.sx(40);
    make_label((L"Percorso: " + app.game_dir.wstring()).c_str(),
               ctrl_x, y1b, ctrl_w, app.sx(20), app.font_small, app.tab1_ctrls);
    y1b += app.sx(24);
    make_label(L"Formati accettati: contenitore XBLA originale (584109AA / file LIVE) oppure default.xex + Media\\.",
               ctrl_x, y1b, ctrl_w, app.sx(34), app.font_small, app.tab1_ctrls);

    // Tab 2: Comandi (Tastiera & Gamepad)
    const int lv_y = app.sx(118);
    const int lv_h = app.sx(454);
    app.lv_controls = CreateWindowExW(
        0, WC_LISTVIEWW, L"",
        WS_CHILD | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_OWNERDRAWFIXED | LVS_NOSORTHEADER | LVS_SINGLESEL,
        px, lv_y, pw, lv_h,
        hwnd, reinterpret_cast<HMENU>(ID_LV_CONTROLS), app.hinst, nullptr);
    set_ctrl_font(app.lv_controls, app.font_ui);
    ListView_SetBkColor(app.lv_controls, kColCardInner);
    ListView_SetTextBkColor(app.lv_controls, kColCardInner);
    ListView_SetTextColor(app.lv_controls, kColIvory);
    ListView_SetExtendedListViewStyle(app.lv_controls, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    app.lv_header = ListView_GetHeader(app.lv_controls);
    if (app.lv_header) {
        SetWindowTheme(app.lv_header, L"", L"");
    }
    SetWindowSubclass(app.lv_controls, &wakfu_listview_subclass_proc, 1, reinterpret_cast<DWORD_PTR>(&app));
    app.tab2_ctrls.push_back(app.lv_controls);

    auto add_col = [&](int col_idx, const wchar_t* title, int col_w) {
        LVCOLUMNW lvc{};
        lvc.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        lvc.cx = col_w;
        lvc.pszText = const_cast<LPWSTR>(title);
        lvc.iSubItem = col_idx;
        ListView_InsertColumn(app.lv_controls, col_idx, &lvc);
    };
    const int usable_w = pw - app.sx(8);
    const int c0_w = (usable_w * 36) / 100;
    const int c1_w = (usable_w * 36) / 100;
    const int c2_w = usable_w - c0_w - c1_w;
    add_col(0, L"Azione", c0_w);
    add_col(1, L"Tastiera", c1_w);
    add_col(2, L"Gamepad Xbox (XInput)", c2_w);

    for (size_t i = 0; i < wakfu::kControlBindingCount; ++i) {
        const auto& b = wakfu::kControlBindings[i];
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = static_cast<int>(i);
        lvi.pszText = const_cast<LPWSTR>(b.action_label);
        ListView_InsertItem(app.lv_controls, &lvi);
        ListView_SetItemText(app.lv_controls, static_cast<int>(i), 1, const_cast<LPWSTR>(b.keyboard_label));
        ListView_SetItemText(app.lv_controls, static_cast<int>(i), 2, const_cast<LPWSTR>(b.gamepad_label));
    }

    make_label(L"Tastiera e Gamepad Xbox (A/B/X/Y, LB/RB, LT/RT, Stick, D-Pad, Start/Back) funzionano anche insieme.",
               px, lv_y + lv_h + app.sx(10), pw, app.sx(20), app.font_small, app.tab2_ctrls);

    select_tab(app, 0);
}

void update_volume_from_mouse(LauncherApp& app, int mouse_x) {
    const int vw = app.volume_bar_rc.right - app.volume_bar_rc.left;
    if (vw <= 0) return;
    const float t = std::clamp(static_cast<float>(mouse_x - app.volume_bar_rc.left) / static_cast<float>(vw),
                               0.0f, 1.0f);
    const uint32_t new_vol = static_cast<uint32_t>(std::lround(t * 100.0f));
    if (new_vol != app.volume_val) {
        app.volume_val = new_vol;
        invalidate_volume_region(app);
    }
}

LRESULT CALLBACK launcher_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    auto* app = reinterpret_cast<LauncherApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!app) {
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        paint_launcher_background(hwnd, hdc, *app);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wparam);
        HWND target = reinterpret_cast<HWND>(lparam);
        SetBkMode(hdc, TRANSPARENT);
        if (target == app->lbl_status) {
            SetTextColor(hdc, kColMuted);
            return reinterpret_cast<LRESULT>(app->brush_bg);
        }
        SetTextColor(hdc, kColIvory);
        return reinterpret_cast<LRESULT>(app->brush_card);
    }
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wparam);
        SetBkColor(hdc, kColCardInner);
        SetTextColor(hdc, kColIvory);
        return reinterpret_cast<LRESULT>(app->brush_dropdown);
    }
    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
        if (!mis) return FALSE;
        if (mis->CtlID == ID_LV_CONTROLS) {
            mis->itemHeight = static_cast<UINT>(app->sx(28));
            return TRUE;
        }
        if (mis->CtlType == ODT_COMBOBOX) {
            mis->itemHeight = static_cast<UINT>(mis->itemID == static_cast<UINT>(-1) ? app->sx(26) : app->sx(24));
            return TRUE;
        }
        return FALSE;
    }
    case WM_DRAWITEM: {
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (!dis) return FALSE;
        if (dis->CtlType == ODT_BUTTON) {
            draw_owner_button(dis, *app);
            return TRUE;
        }
        if (dis->CtlType == ODT_COMBOBOX) {
            draw_owner_combo(dis, *app);
            return TRUE;
        }
        if (dis->CtlType == ODT_LISTVIEW && dis->CtlID == ID_LV_CONTROLS) {
            draw_owner_listview(dis, *app);
            return TRUE;
        }
        return FALSE;
    }
    case WM_NOTIFY: {
        const auto* nm = reinterpret_cast<const NMHDR*>(lparam);
        if (nm && nm->hwndFrom == app->lv_header && nm->code == NM_CUSTOMDRAW) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lparam);
            if (cd->dwDrawStage == CDDS_PREPAINT) {
                return CDRF_NOTIFYITEMDRAW;
            }
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                HBRUSH hbr = CreateSolidBrush(RGB(14, 32, 46));
                FillRect(cd->hdc, &cd->rc, hbr);
                DeleteObject(hbr);

                HPEN rim = CreatePen(PS_SOLID, 1, kColGoldDark);
                HGDIOBJ op = SelectObject(cd->hdc, rim);
                MoveToEx(cd->hdc, cd->rc.left, cd->rc.bottom - 1, nullptr);
                LineTo(cd->hdc, cd->rc.right, cd->rc.bottom - 1);
                MoveToEx(cd->hdc, cd->rc.right - 1, cd->rc.top + app->sx(3), nullptr);
                LineTo(cd->hdc, cd->rc.right - 1, cd->rc.bottom - app->sx(3));
                SelectObject(cd->hdc, op);
                DeleteObject(rim);

                wchar_t txt[128]{};
                HDITEMW hdi{};
                hdi.mask = HDI_TEXT;
                hdi.pszText = txt;
                hdi.cchTextMax = static_cast<int>(std::size(txt));
                Header_GetItem(app->lv_header, static_cast<int>(cd->dwItemSpec), &hdi);

                SetBkMode(cd->hdc, TRANSPARENT);
                HGDIOBJ of = SelectObject(cd->hdc, app->font_bold);
                SetTextColor(cd->hdc, kColGold);
                RECT tr = cd->rc;
                tr.left += app->sx(10);
                DrawTextW(cd->hdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(cd->hdc, of);
                return CDRF_SKIPDEFAULT;
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (app->current_tab == 1) {
            POINT pt{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
            RECT hit = app->volume_bar_rc;
            InflateRect(&hit, app->sx(8), app->sx(8));
            if (PtInRect(&hit, pt)) {
                app->dragging_volume = true;
                SetCapture(hwnd);
                update_volume_from_mouse(*app, pt.x);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    case WM_MOUSEMOVE: {
        if (app->dragging_volume) {
            update_volume_from_mouse(*app, static_cast<short>(LOWORD(lparam)));
            return 0;
        }
        POINT pt{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
        ClientToScreen(hwnd, &pt);
        HWND child = WindowFromPoint(pt);
        int new_hover = 0;
        if (child && GetParent(child) == hwnd) {
            new_hover = GetDlgCtrlID(child);
        }
        if (new_hover != app->hovered_id) {
            const int prev = app->hovered_id;
            app->hovered_id = new_hover;
            if (prev > 0) InvalidateRect(GetDlgItem(hwnd, prev), nullptr, FALSE);
            if (new_hover > 0) InvalidateRect(GetDlgItem(hwnd, new_hover), nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        if (app->hovered_id > 0) {
            const int prev = app->hovered_id;
            app->hovered_id = 0;
            InvalidateRect(GetDlgItem(hwnd, prev), nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (app->dragging_volume) {
            app->dragging_volume = false;
            ReleaseCapture();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    case WM_COMMAND: {
        const int id = LOWORD(wparam);
        const int code = HIWORD(wparam);
        if (code == BN_CLICKED) {
            if (id == ID_NAV_VIDEO) {
                select_tab(*app, 0);
            } else if (id == ID_NAV_AUDIO) {
                select_tab(*app, 1);
            } else if (id == ID_NAV_CONTROLS) {
                select_tab(*app, 2);
            } else if (id == ID_CHK_VSYNC) {
                app->vsync_checked = !app->vsync_checked;
                InvalidateRect(app->chk_vsync, nullptr, TRUE);
            } else if (id == ID_CHK_SHOW_FPS) {
                app->show_fps_checked = !app->show_fps_checked;
                InvalidateRect(app->chk_show_fps, nullptr, TRUE);
            } else if (id == ID_CHK_MUTE_BG) {
                app->mute_bg_checked = !app->mute_bg_checked;
                InvalidateRect(app->chk_mute_bg, nullptr, TRUE);
            } else if (id == ID_CHK_SKIP_INTRO) {
                app->skip_intro_checked = !app->skip_intro_checked;
                InvalidateRect(app->chk_skip_intro, nullptr, TRUE);
            } else if (id == ID_BTN_DEFAULTS) {
                apply_config_to_ui(*app, wakfu::WakfuConfig{});
                set_status_text(*app, L"Predefiniti ripristinati.");
            } else if (id == ID_BTN_SAVE) {
                save_ui_config(*app);
            } else if (id == ID_BTN_PLAY) {
                launch_game(*app);
            } else if (id == ID_BTN_OPEN_SAVES) {
                std::error_code ec;
                std::filesystem::create_directories(app->saves_dir, ec);
                ShellExecuteW(hwnd, L"open", app->saves_dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                set_status_text(*app, L"Cartella saves/ aperta.");
            } else if (id == ID_BTN_OPEN_GAME) {
                std::error_code ec;
                std::filesystem::create_directories(app->game_dir, ec);
                ShellExecuteW(hwnd, L"open", app->game_dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                refresh_game_status(*app);
                InvalidateRect(hwnd, nullptr, TRUE);
                set_status_text(*app, L"Cartella game/ aperta.");
            }
        }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (app->font_ui) DeleteObject(app->font_ui);
        if (app->font_bold) DeleteObject(app->font_bold);
        if (app->font_title) DeleteObject(app->font_title);
        if (app->font_section) DeleteObject(app->font_section);
        if (app->font_subtitle) DeleteObject(app->font_subtitle);
        if (app->font_small) DeleteObject(app->font_small);
        if (app->font_play) DeleteObject(app->font_play);
        if (app->brush_bg) DeleteObject(app->brush_bg);
        if (app->brush_card) DeleteObject(app->brush_card);
        if (app->brush_dropdown) DeleteObject(app->brush_dropdown);
        if (app->custom_icon) DestroyIcon(app->custom_icon);
        app->hero_art.reset();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

bool get_png_encoder_clsid(CLSID& out_clsid) {
    UINT num = 0;
    UINT bytes = 0;
    Gdiplus::GetImageEncodersSize(&num, &bytes);
    if (bytes == 0 || num == 0) return false;
    std::vector<uint8_t> buf(bytes);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    if (Gdiplus::GetImageEncoders(num, bytes, info) != Gdiplus::Ok) return false;
    for (UINT i = 0; i < num; ++i) {
        if (info[i].MimeType && wcscmp(info[i].MimeType, L"image/png") == 0) {
            out_clsid = info[i].Clsid;
            return true;
        }
    }
    return false;
}

int capture_launcher_ui_png(LauncherApp& app) {
    select_tab(app, app.capture_tab);
    ShowWindow(app.hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(app.hwnd);
    MSG m{};
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    RECT crc{};
    GetClientRect(app.hwnd, &crc);
    const int w = crc.right - crc.left;
    const int h = crc.bottom - crc.top;
    int rc = 1;
    if (w > 0 && h > 0) {
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC screen_dc = GetDC(nullptr);
        HDC mem_dc = CreateCompatibleDC(screen_dc);
        HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, screen_dc);
        if (dib && bits) {
            HGDIOBJ old_bmp = SelectObject(mem_dc, dib);
            PrintWindow(app.hwnd, mem_dc, PW_CLIENTONLY | 0x00000002 /* PW_RENDERFULLCONTENT */);
            GdiFlush();

            auto* px = static_cast<uint8_t*>(bits);
            const size_t n_px = static_cast<size_t>(w) * static_cast<size_t>(h);
            for (size_t i = 0; i < n_px; ++i) {
                px[i * 4U + 3U] = 255U;
            }

            std::error_code ec;
            if (app.capture_png_path.has_parent_path()) {
                std::filesystem::create_directories(app.capture_png_path.parent_path(), ec);
            }
            CLSID png_clsid{};
            if (get_png_encoder_clsid(png_clsid)) {
                Gdiplus::Bitmap out_bmp(w, h, w * 4, PixelFormat32bppPARGB, px);
                if (out_bmp.Save(app.capture_png_path.wstring().c_str(), &png_clsid, nullptr) == Gdiplus::Ok) {
                    rc = 0;
                }
            }
            SelectObject(mem_dc, old_bmp);
        }
        if (dib) DeleteObject(dib);
        DeleteDC(mem_dc);
    }

    DestroyWindow(app.hwnd);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return rc;
}

int run_self_test(LauncherApp& app) {
    select_tab(app, 0);
    select_tab(app, 1);
    select_tab(app, 2);
    if (ListView_GetItemCount(app.lv_controls) != static_cast<int>(wakfu::kControlBindingCount)) {
        std::fprintf(stderr, "[SELFTEST] ListView item count mismatch\n");
        DestroyWindow(app.hwnd);
        return 1;
    }
    select_tab(app, 0);

    SendMessageW(app.cb_display_mode, CB_SETCURSEL, static_cast<WPARAM>(wakfu::WindowDisplayMode::Borderless), 0);
    SendMessageW(app.cb_resolution, CB_SETCURSEL, 2, 0);       // 1920 x 1080
    SendMessageW(app.cb_internal_scale, CB_SETCURSEL, 2, 0);   // 2x 1440p
    SendMessageW(app.cb_antialiasing, CB_SETCURSEL, 1, 0);     // FXAA
    SendMessageW(app.cb_anisotropy, CB_SETCURSEL, 3, 0);       // 16x
    SendMessageW(app.cb_fps_cap, CB_SETCURSEL, 4, 0);          // 240 FPS
    app.vsync_checked = false;
    app.show_fps_checked = true;
    app.volume_val = 75U;
    app.mute_bg_checked = true;
    app.skip_intro_checked = true;

    if (!save_ui_config(app)) {
        std::fprintf(stderr, "[SELFTEST] save_ui_config failed\n");
        DestroyWindow(app.hwnd);
        return 1;
    }

    wakfu::WakfuConfig check{};
    std::string err;
    if (!wakfu::load_config_file(app.config_path, check, &err) ||
        check.display_mode != wakfu::WindowDisplayMode::Borderless ||
        check.window_width != 1920U || check.window_height != 1080U ||
        std::fabs(check.internal_scale - 2.0f) > 0.05f ||
        check.antialiasing != wakfu::AntialiasingMode::Fxaa ||
        check.anisotropic_filtering != 16U || check.vsync ||
        check.fps_cap != 240U || !check.show_fps ||
        check.master_volume != 75U || !check.mute_in_background || !check.skip_intro_logos) {
        std::fprintf(stderr, "[SELFTEST] Saved config round-trip mismatch\n");
        DestroyWindow(app.hwnd);
        return 1;
    }

    std::printf("[PASS] wakfu_launcher self-test (3 tabs, 240 FPS, show_fps, config JSON round-trip OK)\n");
    DestroyWindow(app.hwnd);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hinstance, HINSTANCE, PWSTR, int) {
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
        using SetDpiCtxFn = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<SetDpiCtxFn>(
                reinterpret_cast<void*>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")))) {
            fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
        }
    }

    Gdiplus::GdiplusStartupInput gdi_in{};
    ULONG_PTR gdi_token = 0;
    if (Gdiplus::GdiplusStartup(&gdi_token, &gdi_in, nullptr) != Gdiplus::Ok) {
        return 1;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    int exit_code = 0;
    {
        LauncherApp app{};
        app.hinst = hinstance;
        app.exe_dir = current_exe_dir();
        app.project_root = wakfu::resolve_project_root();
        app.config_path = app.project_root / "wakfu_config.json";
        app.game_dir = wakfu::resolve_game_data_dir(app.project_root);
        app.saves_dir = app.project_root / "saves";

        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; ++i) {
                if (wcscmp(argv[i], L"--self-test") == 0) {
                    app.self_test = true;
                } else if (wcscmp(argv[i], L"--config") == 0 && i + 1 < argc) {
                    app.config_path = argv[++i];
                } else if (wcscmp(argv[i], L"--capture-ui") == 0 && i + 1 < argc) {
                    app.capture_ui = true;
                    app.capture_png_path = argv[++i];
                } else if (wcscmp(argv[i], L"--tab") == 0 && i + 1 < argc) {
                    app.capture_tab = std::clamp(_wtoi(argv[++i]), 0, 2);
                }
            }
            LocalFree(argv);
        }

        load_optional_game_artwork(app);
        refresh_game_status(app);

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &launcher_wnd_proc;
        wc.hInstance = hinstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = app.custom_icon ? app.custom_icon : LoadIconW(nullptr, IDI_APPLICATION);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kLauncherClass;
        RegisterClassExW(&wc);

        HDC screen_dc = GetDC(nullptr);
        const UINT sys_dpi = screen_dc ? static_cast<UINT>(GetDeviceCaps(screen_dc, LOGPIXELSX)) : 96U;
        if (screen_dc) ReleaseDC(nullptr, screen_dc);
        const int win_client_w = MulDiv(940, static_cast<int>(sys_dpi), 96);
        const int win_client_h = MulDiv(640, static_cast<int>(sys_dpi), 96);

        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT wr{0, 0, win_client_w, win_client_h};
        AdjustWindowRectEx(&wr, style, FALSE, 0);

        POINT pt{0, 0};
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
        const int total_w = wr.right - wr.left;
        const int total_h = wr.bottom - wr.top;
        const int pos_x = mi.rcWork.left + std::max<LONG>(0, (mi.rcWork.right - mi.rcWork.left - total_w) / 2);
        const int pos_y = mi.rcWork.top + std::max<LONG>(0, (mi.rcWork.bottom - mi.rcWork.top - total_h) / 2);

        HWND hwnd = CreateWindowExW(
            0, kLauncherClass, L"Islands of Wakfu \x2014 Launcher PC", style,
            pos_x, pos_y, total_w, total_h,
            nullptr, nullptr, hinstance, &app);
        if (!hwnd) {
            Gdiplus::GdiplusShutdown(gdi_token);
            return 1;
        }
        app.hwnd = hwnd;

        const BOOL dark_title = TRUE;
        DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark_title, sizeof(dark_title));

        build_controls_ui(hwnd, app);

        wakfu::WakfuConfig initial_cfg{};
        std::string cfg_err;
        if (!wakfu::load_config_file(app.config_path, initial_cfg, &cfg_err)) {
            apply_config_to_ui(app, wakfu::WakfuConfig{});
            set_status_text(app, L"Config non valida: usati predefiniti.");
        } else {
            apply_config_to_ui(app, initial_cfg);
            set_status_text(app, std::filesystem::exists(app.config_path)
                                     ? L"Configurazione caricata."
                                     : L"Pronto (valori predefiniti).");
        }

        if (app.self_test) {
            exit_code = run_self_test(app);
        } else if (app.capture_ui) {
            exit_code = capture_launcher_ui_png(app);
        } else {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            UpdateWindow(hwnd);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (!IsDialogMessageW(hwnd, &msg)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            exit_code = static_cast<int>(msg.wParam);
        }
    }

    Gdiplus::GdiplusShutdown(gdi_token);
    return exit_code;
}
