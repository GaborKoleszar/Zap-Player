#pragma once
#include <windows.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>

#include <vp/player.h>
#include <vp/resume_store.h>
#include <vp/settings.h>

#include "theme.h"

namespace win {

class ControlBar;
class FloatingPanel;
class MotionPresenter;
class Placeholder;
class ResumePopup;

inline constexpr UINT WM_APP_PLAYER_WAKEUP = WM_APP + 1;
inline constexpr UINT WM_APP_UI_READY = WM_APP + 2;
inline constexpr UINT WM_APP_RESUME_OFFER = WM_APP + 16;

// The main window: owns the player, the video area and both control layouts.
class AppWindow {
public:
    AppWindow();
    ~AppWindow();

    // Creates the window without showing it.
    bool create(HINSTANCE instance, const vp::Settings& settings, bool bench);
    // Creates the mpv player rendering into the video area.
    void start_player();
    // Puts the window on screen. Showing a window takes tens of milliseconds, so this is called
    // after the player has been told to open the file: the two then run side by side.
    void show();

    HWND hwnd() const { return hwnd_; }
    vp::Player& player() { return *player_; }
    vp::Settings& settings() { return settings_; }
    const Theme& theme() const { return theme_; }
    UINT dpi() const { return dpi_; }

    void open_file(const std::string& path_utf8);
    void open_file_dialog();
    void show_message(std::wstring text);
    // The "Resume from" offer was clicked (`resume`), dismissed or timed out.
    void close_resume_offer(bool resume);

    void toggle_fullscreen();
    bool is_fullscreen() const { return fullscreen_; }
    void set_borderless(bool borderless);
    bool is_borderless() const { return borderless_; }
    void set_layout(vp::ControlLayout layout);
    // Chooses what the next start begins with; written to disk straight away.
    void set_startup_mode(vp::StartupMode mode);
    void set_speed(double speed);
    // Display-synced frame interpolation; remembered like the other settings.
    void set_smooth_motion(bool on);
    bool smooth_motion() const { return settings_.smooth_motion; }
    void cycle_speed(int direction);
    void cycle_audio();
    void cycle_subtitle();
    void change_volume(int delta);

    // Screen rectangle of the video area (where the floating panel sits).
    RECT video_rect_screen() const;
    // Any mouse or keyboard activity: shows the overlay controls and restarts the idle timer.
    void on_user_activity();
    // Menus keep the overlay controls from hiding while they are open.
    void set_menu_open(bool open);

private:
    static LRESULT CALLBACK MainProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK VideoProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK StripProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_strip(HWND strip, UINT msg, WPARAM wp, LPARAM lp);

    void on_player_wakeup();
    void on_ui_ready();
    // Motion-compensated smooth motion (see MotionPresenter). Until the presenter is ready, and
    // whenever it cannot be used, mpv's blending stays in charge.
    void start_motion();
    // Hands the picture back to mpv's window; seamless while a video is showing.
    void stop_motion();
    void end_motion();  // tears the presenter down at once
    void activate_motion();
    void deactivate_motion();
    void on_motion_handover_tick();
    void on_motion_status(WPARAM status, LPARAM id);
    bool subtitle_selected() const;
    void layout_children();
    bool strip_visible() const;
    bool overlay_wanted() const;
    void update_overlay();
    void invalidate_controls();
    void paint_video_placeholder(HWND video);
    RECT open_button_rect() const;
    bool on_key(WPARAM vk, bool repeat);
    LRESULT hit_test_borderless(LPARAM lp) const;
    void offer_resume();
    void remember_position();
    void autosave_position();
    void save_state();
    void update_title();
    void disable_video_children();
    int scale(int dip) const { return MulDiv(dip, static_cast<int>(dpi_), 96); }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND video_ = nullptr;
    HWND strip_ = nullptr;
    UINT dpi_ = 96;
    Theme theme_;
    vp::Settings settings_;
    bool bench_ = false;
    bool bench_reported_ = false;

    std::unique_ptr<vp::Player> player_;
    std::unique_ptr<MotionPresenter> motion_;  // destroyed before player_
    enum class MotionStage {
        Starting,  // setting up on its thread; mpv's window shows the video
        Ready,     // set up, window hidden: waiting for a video to show
        Priming,   // beneath mpv's window, taking over its current picture
        Active,    // on top, mpv's frames go through it
        Leaving,   // mpv draws into its window again; on top until that window has drawn
    };
    MotionStage motion_stage_ = MotionStage::Starting;
    ULONGLONG handover_started_ = 0;
    ULONGLONG handover_done_at_ = 0;  // 0 until mpv's window is back and configured
    bool video_shown_ = false;  // the current file's first frame is up (cleared when it fails to load)
    std::optional<vp::ResumeStore> resume_;
    std::string current_path_;   // UTF-8; empty when nothing is loaded
    std::wstring message_;       // shown in the video area when there is no picture
    // Remembered position of the current file while it is being offered (playback starts at 0).
    // While set, the stored position is left alone, so ignoring the offer does not lose it.
    std::optional<double> resume_offer_;
    std::unique_ptr<ResumePopup> resume_popup_;

    bool ui_ready_ = false;      // false until the first frame: keeps UI work off the startup path
    std::unique_ptr<ControlBar> docked_bar_;
    std::unique_ptr<FloatingPanel> panel_;
    std::unique_ptr<Placeholder> placeholder_;

    bool fullscreen_ = false;
    bool borderless_ = false;
    WINDOWPLACEMENT saved_placement_{sizeof(WINDOWPLACEMENT)};

    bool pressed_ = false;       // left button went down on the video
    POINT press_point_{};
    POINT last_mouse_{-1, -1};
    ULONGLONG last_activity_ = 0;
    bool cursor_hidden_ = false;
    double subtitle_lift_ = 0;   // fraction of the video height subtitles are currently raised by
    bool menu_open_ = false;
    bool closing_ = false;       // WM_CLOSE has started
    ULONGLONG last_autosave_ = 0;
    double autosaved_position_ = -1;
    std::atomic<bool> wakeup_pending_{false};
    int disable_children_ticks_ = 0;  // idle ticks left to keep disabling mpv's (new) window
};

}  // namespace win
