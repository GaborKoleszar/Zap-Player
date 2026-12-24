#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <string>

namespace win {

class AppWindow;

// The "Resume from 12:34" offer shown near the top of the video when a file with a remembered
// position opens. Playback itself starts from the beginning; clicking the offer seeks to the
// remembered position. A small frosted window owned by the main window, like the floating panel:
// it never takes focus and goes away on its own after a few seconds.
class ResumePopup {
public:
    explicit ResumePopup(AppWindow& app);
    ~ResumePopup();

    bool create(HINSTANCE instance);
    void show(double seconds);  // fades in and starts the countdown
    void hide();                // fades out; does not report back to the app
    bool shown() const { return want_visible_; }
    void reposition();          // follow the video area (and the DPI)
    void theme_changed();

private:
    enum class Part { None, Resume, Close };

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void apply_backdrop();
    bool ensure_resources();
    void discard();
    void paint();
    float text_width();         // in DIPs
    D2D1_RECT_F part_rect(Part part) const;  // in DIPs
    Part hit(LPARAM lp) const;
    void finish(bool resume);   // the user chose, or the countdown ran out

    AppWindow& app_;
    HWND hwnd_ = nullptr;
    UINT target_dpi_ = 0;
    ID2D1HwndRenderTarget* target_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    IDWriteTextFormat* text_format_ = nullptr;
    IDWriteTextFormat* icon_format_ = nullptr;
    IDWriteTextFormat* close_format_ = nullptr;

    std::wstring label_;
    float label_width_ = -1;    // DIPs; measured on demand
    bool tinted_ = true;        // no blur behind the window: paint the tint ourselves
    bool want_visible_ = false;
    int alpha_ = 0;
    Part hover_ = Part::None;
    Part pressed_ = Part::None;
    bool tracking_leave_ = false;
};

}  // namespace win
