#pragma once
#include <windows.h>

#include <atomic>
#include <memory>
#include <thread>

namespace win {

// Posted to the notify window by MotionPresenter. wParam is one of the MotionStatus values,
// lParam the presenter's id(): messages from a presenter that has since been replaced are stale.
inline constexpr UINT WM_APP_MOTION = WM_APP + 3;
enum MotionStatus : WPARAM {
    kMotionFailed = 0,     // setup failed or the device was lost: fall back to mpv's blending
    kMotionReady = 1,      // render context exists: prime() once a video is on screen
    kMotionPrimed = 2,     // the window shows mpv's current picture: show() it, then switch mpv's output
    kMotionUnprimed = 3,   // no snapshot of mpv's picture could be taken: switch anyway
};

// Shows video through the motion-compensated interpolation engine.
//
// Owns a child window covering the video area, a D3D11 device and flip-model swap chain on it,
// and an mpv render context. A thread of its own receives each frame mpv decodes, renders it
// into the engine (with a subtitle-free copy when subtitles are on), estimates motion, and at
// every vsync presents the source frame or the in-between picture for that moment.
//
// Created and destroyed on the UI thread. Setup happens on the presenter's thread; the result
// arrives as WM_APP_MOTION. Turn mpv's output back to the window (set_motion_output(false))
// before destroying this; destroying it while mpv still uses it is allowed too (on exit).
class MotionPresenter {
public:
    MotionPresenter(HINSTANCE instance, HWND parent, void* mpv_handle, HWND notify);
    ~MotionPresenter();
    MotionPresenter(const MotionPresenter&) = delete;
    MotionPresenter& operator=(const MotionPresenter&) = delete;

    // Fits the window to the parent's client area.
    void layout();
    // Shows the window beneath mpv's own and fills it with a snapshot of mpv's current picture
    // (answered by kMotionPrimed or kMotionUnprimed), so that raising it changes nothing visible.
    void prime();
    // Raises the window above its siblings (mpv's window included).
    void show();
    void hide();
    HWND hwnd() const { return hwnd_; }
    // Whether a subtitle track is selected: only then is a subtitle-free copy rendered.
    void set_subtitles(bool on) { subtitles_ = on; }
    LPARAM id() const { return id_; }

private:
    void run();

    HWND hwnd_ = nullptr;
    HWND parent_ = nullptr;
    HWND notify_ = nullptr;
    void* mpv_ = nullptr;
    LPARAM id_ = 0;
    HANDLE quit_ = nullptr;
    HANDLE update_ = nullptr;
    std::atomic<bool> subtitles_{false};
    std::atomic<bool> prime_{false};
    std::thread thread_;
};

}  // namespace win
