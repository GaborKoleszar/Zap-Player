#include "resume_popup.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>

#include <vp/time_format.h>

#include "app_window.h"
#include "d2d.h"
#include "paths.h"

namespace win {
namespace {

constexpr wchar_t kPopupClass[] = L"ZapResumePopup";
constexpr UINT_PTR kFadeTimer = 1;
constexpr UINT_PTR kCountdownTimer = 2;
constexpr int kFadeStep = 255 / 9;   // about 150 ms at one step per 16 ms, like the floating panel
constexpr UINT kOfferMs = 9000;      // how long the offer stays when left alone
constexpr wchar_t kGlyphPlay = 0xE768;    // Segoe Fluent Icons
constexpr wchar_t kGlyphClose = 0xE711;

// Layout in DIPs.
constexpr float kHeight = 40;
constexpr float kPad = 4;            // around the two parts
constexpr float kIconLeft = 12;      // inside the resume part
constexpr float kIconSize = 16;
constexpr float kIconGap = 8;
constexpr float kTextRight = 14;
constexpr float kCloseWidth = 32;
constexpr float kGap = 2;            // between the two parts
constexpr float kTopMargin = 16;     // from the top of the video area

}  // namespace

ResumePopup::ResumePopup(AppWindow& app) : app_(app) {}

ResumePopup::~ResumePopup() {
    discard();
    release(text_format_);
    release(icon_format_);
    release(close_format_);
    if (hwnd_) DestroyWindow(hwnd_);
}

bool ResumePopup::create(HINSTANCE instance) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = Proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kPopupClass;
    RegisterClassExW(&wc);

    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kPopupClass, L"", WS_POPUP,
                            0, 0, 10, 10, app_.hwnd(), nullptr, instance, this);
    if (!hwnd_) return false;
    SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
    apply_backdrop();
    return true;
}

void ResumePopup::apply_backdrop() {
    // The same frosted look as the floating panel: acrylic blur of the video behind, rounded
    // corners, tinted for the theme. See FloatingPanel::apply_backdrop for why the accent policy.
    BOOL dark = app_.theme().dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    int corner = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);

    struct AccentPolicy { int state; int flags; DWORD gradient_color; int animation_id; };
    struct CompositionAttributeData { int attribute; void* data; SIZE_T size; };
    using SetCompositionAttributeFn = BOOL(WINAPI*)(HWND, CompositionAttributeData*);
    static auto set_attribute = reinterpret_cast<SetCompositionAttributeFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    bool blurred = false;
    if (set_attribute) {
        const D2D1_COLOR_F& c = app_.theme().panel_fill;
        auto byte = [](float v) { return static_cast<DWORD>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
        AccentPolicy policy{4 /* ACCENT_ENABLE_ACRYLICBLURBEHIND */, 0,
                            byte(c.a) << 24 | byte(c.b) << 16 | byte(c.g) << 8 | byte(c.r), 0};
        CompositionAttributeData data{19 /* WCA_ACCENT_POLICY */, &policy, sizeof(policy)};
        blurred = set_attribute(hwnd_, &data) != 0;
    }
    tinted_ = !blurred;
    if (!blurred) {
        int backdrop = 3;  // DWMSBT_TRANSIENTWINDOW (acrylic)
        DwmSetWindowAttribute(hwnd_, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop, sizeof(backdrop));
    }
}

void ResumePopup::theme_changed() {
    if (!hwnd_) return;
    apply_backdrop();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ResumePopup::discard() {
    release(brush_);
    release(target_);
}

bool ResumePopup::ensure_resources() {
    if (!dwrite_factory()) return false;
    auto make = [](const wchar_t* family, float size, IDWriteTextFormat*& out) {
        if (out) return;
        dwrite_factory()->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, size, L"", &out);
        if (out) {
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    };
    make(L"Segoe UI Variable Text", 13.0f, text_format_);
    make(L"Segoe Fluent Icons", kIconSize, icon_format_);
    make(L"Segoe Fluent Icons", 10.0f, close_format_);
    if (icon_format_) icon_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (close_format_) close_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!text_format_ || !icon_format_ || !close_format_) return false;
    if (target_ && target_dpi_ != app_.dpi()) discard();
    if (!ensure_window_target(hwnd_, app_.dpi(), target_, brush_)) return false;
    target_dpi_ = app_.dpi();
    return true;
}

float ResumePopup::text_width() {
    if (label_width_ >= 0) return label_width_;
    label_width_ = 120;  // a fallback if DirectWrite is missing
    if (!dwrite_factory()) return label_width_;
    ensure_resources();
    if (!text_format_) return label_width_;
    IDWriteTextLayout* layout = nullptr;
    if (SUCCEEDED(dwrite_factory()->CreateTextLayout(label_.c_str(), static_cast<UINT32>(label_.size()),
                                                     text_format_, 1000, kHeight, &layout))) {
        DWRITE_TEXT_METRICS m{};
        if (SUCCEEDED(layout->GetMetrics(&m))) label_width_ = m.widthIncludingTrailingWhitespace;
        layout->Release();
    }
    return label_width_;
}

D2D1_RECT_F ResumePopup::part_rect(Part part) const {
    float resume_right = kPad + kIconLeft + kIconSize + kIconGap + std::max(label_width_, 0.0f) + kTextRight;
    if (part == Part::Resume) return {kPad, kPad, resume_right, kHeight - kPad};
    if (part == Part::Close) return {resume_right + kGap, kPad, resume_right + kGap + kCloseWidth, kHeight - kPad};
    return {0, 0, resume_right + kGap + kCloseWidth + kPad, kHeight};  // the whole popup
}

ResumePopup::Part ResumePopup::hit(LPARAM lp) const {
    float scale = 96.0f / static_cast<float>(app_.dpi());
    float x = GET_X_LPARAM(lp) * scale, y = GET_Y_LPARAM(lp) * scale;
    for (Part p : {Part::Resume, Part::Close}) {
        D2D1_RECT_F r = part_rect(p);
        if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return p;
    }
    return Part::None;
}

void ResumePopup::reposition() {
    if (!hwnd_ || !want_visible_) return;
    RECT video = app_.video_rect_screen();
    int dpi = static_cast<int>(app_.dpi());
    D2D1_RECT_F whole = part_rect(Part::None);
    int w = static_cast<int>(whole.right * dpi / 96.0f + 0.5f);
    int h = MulDiv(static_cast<int>(kHeight), dpi, 96);
    int x = video.left + ((video.right - video.left) - w) / 2;
    int y = video.top + MulDiv(static_cast<int>(kTopMargin), dpi, 96);

    RECT now;
    GetWindowRect(hwnd_, &now);
    if (now.left == x && now.top == y && now.right - now.left == w && now.bottom - now.top == h) return;
    SetWindowPos(hwnd_, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void ResumePopup::show(double seconds) {
    if (!hwnd_) return;
    label_ = widen(vp::resume_label(seconds));
    label_width_ = -1;
    text_width();
    hover_ = pressed_ = Part::None;
    want_visible_ = true;
    reposition();
    InvalidateRect(hwnd_, nullptr, FALSE);
    if (!IsWindowVisible(hwnd_)) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    SetTimer(hwnd_, kFadeTimer, 16, nullptr);
    SetTimer(hwnd_, kCountdownTimer, kOfferMs, nullptr);
}

void ResumePopup::hide() {
    if (!hwnd_ || !want_visible_) return;
    want_visible_ = false;
    KillTimer(hwnd_, kCountdownTimer);
    SetTimer(hwnd_, kFadeTimer, 16, nullptr);
}

void ResumePopup::finish(bool resume) {
    if (!want_visible_) return;
    hide();
    app_.close_resume_offer(resume);
}

void ResumePopup::paint() {
    PAINTSTRUCT ps;
    BeginPaint(hwnd_, &ps);
    EndPaint(hwnd_, &ps);
    if (!ensure_resources()) return;

    const Theme& t = app_.theme();
    target_->BeginDraw();
    if (tinted_) target_->Clear(t.panel_fill);
    else target_->Clear(D2D1::ColorF(0, 0, 0, 0));

    D2D1_RECT_F resume = part_rect(Part::Resume);
    D2D1_RECT_F close = part_rect(Part::Close);
    for (auto [part, r] : {std::pair{Part::Resume, resume}, std::pair{Part::Close, close}}) {
        if (hover_ != part) continue;
        D2D1_COLOR_F fill = t.hover_fill;
        if (pressed_ == part) fill.a *= 0.6f;  // pressed controls look a little lighter, as in WinUI
        brush_->SetColor(fill);
        target_->FillRoundedRectangle(D2D1::RoundedRect(r, 4, 4), brush_);
    }

    float icon_x = resume.left + kIconLeft;
    brush_->SetColor(t.accent);
    target_->DrawText(&kGlyphPlay, 1, icon_format_, D2D1::RectF(icon_x, resume.top, icon_x + kIconSize, resume.bottom),
                      brush_);
    float text_x = icon_x + kIconSize + kIconGap;
    brush_->SetColor(t.text);
    text_format_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    target_->DrawText(label_.c_str(), static_cast<UINT32>(label_.size()), text_format_,
                      D2D1::RectF(text_x, resume.top, resume.right, resume.bottom), brush_);

    brush_->SetColor(hover_ == Part::Close ? t.text : t.text_dim);
    target_->DrawText(&kGlyphClose, 1, close_format_, close, brush_);

    if (target_->EndDraw() == D2DERR_RECREATE_TARGET) discard();
}

LRESULT CALLBACK ResumePopup::Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        static_cast<ResumePopup*>(cs->lpCreateParams)->hwnd_ = hwnd;
    }
    auto* self = reinterpret_cast<ResumePopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT ResumePopup::handle(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_PAINT:
            paint();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SIZE:
            resize_window_target(target_, hwnd_);
            return 0;
        case WM_CLOSE:
            return 0;  // goes only with its owner (see FloatingPanel)
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_TIMER:
            if (wp == kFadeTimer) {
                alpha_ = std::clamp(alpha_ + (want_visible_ ? kFadeStep : -kFadeStep), 0, 255);
                SetLayeredWindowAttributes(hwnd_, 0, static_cast<BYTE>(alpha_), LWA_ALPHA);
                if (alpha_ == 255 || alpha_ == 0) {
                    KillTimer(hwnd_, kFadeTimer);
                    if (alpha_ == 0) ShowWindow(hwnd_, SW_HIDE);
                }
            } else if (wp == kCountdownTimer) {
                finish(false);
            }
            return 0;
        case WM_MOUSEMOVE: {
            app_.on_user_activity();
            if (!tracking_leave_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                tracking_leave_ = TrackMouseEvent(&tme) != 0;
                // The offer stays while the pointer is on it.
                KillTimer(hwnd_, kCountdownTimer);
            }
            Part p = hit(lp);
            if (p != hover_) {
                hover_ = p;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            tracking_leave_ = false;
            hover_ = pressed_ = Part::None;
            InvalidateRect(hwnd_, nullptr, FALSE);
            if (want_visible_) SetTimer(hwnd_, kCountdownTimer, kOfferMs, nullptr);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            pressed_ = hit(lp);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP: {
            Part p = hit(lp);
            bool clicked = p != Part::None && p == pressed_;
            pressed_ = Part::None;
            InvalidateRect(hwnd_, nullptr, FALSE);
            if (clicked) finish(p == Part::Resume);
            return 0;
        }
        case WM_MOUSEWHEEL:
            return SendMessageW(app_.hwnd(), msg, wp, lp);
        default:
            return DefWindowProcW(hwnd_, msg, wp, lp);
    }
}

}  // namespace win
