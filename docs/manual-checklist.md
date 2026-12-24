# Manual checklist

Run `pwsh bench/make-sample.ps1` first; the files below are in `bench/media/`.

## Start-up
- [ ] `pwsh bench/run.ps1` reports a median under the limit.
- [ ] Double-clicking a video in Explorer (after setting "Open with") plays it.

## Controls
- [ ] Floating layout: panel appears on mouse move, fades about 2 s after the mouse stops while playing, stays while paused.
- [ ] Docked layout (L): bar sits under the video and never covers it; choice survives a restart.
- [ ] Docked + fullscreen and docked + borderless: the bar is replaced by the floating panel.
- [ ] Enter and leave fullscreen several times in a row (docked and floating layout): the panel shows on mouse move every time.
- [ ] Dragging the seek bar on a large file follows the pointer and lands exactly where released.
- [ ] Every bar button works: play/pause, seek (click and drag), volume (drag, speaker icon mutes), subtitles, audio, speed, borderless, fullscreen.
- [ ] Hovering the seek bar shows the time under the pointer in the time label.
- [ ] Narrow window: volume slider disappears first, then the time, the rest stays usable.
- [ ] Right-click menu: every item works and shows the right check mark.
- [ ] Menu > Settings > "Always start with defaults": change volume, layout and window size, restart: all back to defaults, and the menu choice itself is kept. Back on "Remember last settings", changes survive a restart again.

## Window
- [ ] Borderless (B): no title bar; drag the video to move, drag edges to resize; survives a restart.
- [ ] Smooth motion (I, menu > Smooth motion, or the GPU button left of Borderless): a 24/30 fps pan plays without judder on a 60 Hz+ screen; the GPU button is filled with the accent colour while on and outlined while off, in both the floating and docked controls, and follows the key and the menu tick; survives a restart; "Always start with defaults" turns it off.
- [ ] Smooth motion with `VP_MOTION_LOG` set: the log says "ready" within a second of the first frame, and while playing it shows interpolated presents (about display rate minus video rate per second). Turning it on while playing logs "primed with a … snapshot", and turning it off and on again, playing or paused, never blanks the picture (at most a short freeze on the current frame).
- [ ] Smooth motion with another window active and Zap still visible: the `VP_MOTION_LOG` present counts stay the same as with Zap active (first turn off any background frame rate limit in the graphics driver, see the README).
- [ ] Smooth motion on, app started without a file: the open-file button shows in the video area; opening a file then switches to smooth motion; a file that fails to load shows "Can't play this file".
- [ ] Smooth motion with subtitles: subtitle text stays sharp and still on moving footage (no ghosting); switching the subtitle track off and on works.
- [ ] Smooth motion while paused: seeking and resizing the window redraw the paused frame at once; resuming plays smoothly again. Mouse clicks and double-clicks on the video still work.
- [ ] Fullscreen: F, F11, double-click; Esc leaves; pointer hides with the controls.
- [ ] Window size and position are restored on the next start; a maximised window reopens maximised.
- [ ] Fullscreen moved to a monitor with different scaling (Win+Shift+Arrow) still covers it.
- [ ] Edit `%APPDATA%\Zap\settings.ini` to `window=9000,9000,800,600`: the window opens on the primary monitor.
- [ ] 125 % / 150 % display scaling: text and icons are sharp.

## Playback
- [ ] `sample.mkv`: two audio tracks (A or the menu switches between tones), embedded subtitle and `sample.srt` both listed; the `.srt` shows by default.
- [ ] Subtitles move up while the floating panel is visible and back down when it hides.
- [ ] Speed: `[` `]`, numpad - / +, and the menu.
- [ ] Volume: slider, wheel, Up/Down, M; level survives a restart.
- [ ] `long.mp4`: close at about 0:30, reopen: playback starts at 0:00 and "Resume from 0:30" appears near the top of the video; clicking it jumps to 0:30. Let it play to the end, reopen: starts at 0:00 with no offer.
- [ ] Resume offer: frosted, follows dark/light mode and the accent colour (play icon), sharp at 125 % / 150 %; sits at the top of the video in floating, docked, borderless and fullscreen layouts and follows the window when it moves, resizes or switches layout. Keyboard shortcuts keep working while it shows (it never takes focus). It fades out after about 9 s (stays while the pointer is on it) or on ×. Close the app while it is still showing, reopen: it is offered again at the same time; after it has gone, the new position is remembered as usual.
- [ ] At the end the last frame stays; Space plays again from the start.
- [ ] `audio-only.m4a` plays with a black window and working controls; `no-audio.mp4` plays silently.
- [ ] `broken.mkv`: "Can't play this file" above the "Open file" button, no dialog; the button and opening a good file afterwards work.
- [ ] `Árvíztűrő tükörfúrógép.mkv` opens, shows its name in the title, and offers to resume.
- [ ] Real files in H.264, HEVC, AV1 and VP9 play; with `VP_MPV_LOG` set, the log says "Using hardware decoding".

## Files
- [ ] No file: dark window with "Open file"; the button and Ctrl+O open the dialog; dropping a file plays it.
- [ ] Dropping a file while another plays replaces it.
- [ ] Opening a second video from Explorer while one plays: same window, comes to the front (also when the window is minimised or fullscreen); Task Manager shows one process.

## Theme
- [ ] Mica: title bar, docked bar and the empty window are one wallpaper-tinted surface while the window is active; video and its black bars stay opaque.
- [ ] Floating panel (also in fullscreen): the video shows through it, blurred and tinted, while playing.
- [ ] Switch Windows between dark and light: title bar, docked bar, floating panel and menus follow without a restart.
- [ ] Change the accent colour: seek and volume fill follow.
