#ifndef PS2_HOST_SETTINGS_H
#define PS2_HOST_SETTINGS_H

#include <cstdint>
#include <string>

// Host presentation settings (session 18): what the player picks in the Settings window (F2),
// persisted to ps2x_settings.ini in the working directory. Owned by the main thread; nothing here
// reaches the guest except the widescreen camera factor, which the EE thread reads (atomic).
struct HostSettings
{
    enum class WindowMode : int
    {
        Windowed = 0,
        Borderless = 1, // borderless window covering the monitor ("windowed fullscreen")
        Exclusive = 2,  // exclusive fullscreen at the monitor's resolution
    };
    enum class Aspect : int
    {
        Standard = 0,   // 4:3, as a TV showed it
        Widescreen = 1, // 16:9
        Stretch = 2,    // fill the window ("Fill screen" with widescreenCamera)
    };

    int internalScale = 0; // GS internal resolution: 0 = match the window, else 1..8 x native
    // Session 29 (user): "Fill screen - wider view" is the default - right for any monitor shape.
    Aspect aspect = Aspect::Stretch;
    // Widen the 3D camera to the displayed aspect - PCSX2's widescreen patch for this game, as a
    // runtime hook (the projection's x scale times (4/3) / aspect). Menus and the HUD come out
    // narrower by the same factor, so they keep their shape (ps2_game_hooks.cpp).
    bool widescreenCamera = true;
    WindowMode windowMode = WindowMode::Windowed;
    bool bilinear = true;   // filter the final image when it is scaled to the window
    // Session 28: how the final image is scaled to the window - 0 sharp (nearest), 1 bilinear,
    // 2 area (every source pixel under a screen pixel, weighted by its overlap: no shimmer when the
    // internal resolution is above the window's, crisp anti-aliased pixels below it). Supersedes
    // `bilinear`, which is kept in step (scale_filter != 0) for older readers of the file.
    int scaleFilter = 1;
    // Swap interval 1 - no tearing - and, at a refresh that is a whole multiple of ~60 Hz, the
    // guest's VBlank locked to the display's own (hostDisplayClock*), so every frame is shown once.
    bool vsync = true;
    int windowWidth = 0;    // last windowed size (0 = the default)
    int windowHeight = 0;
    // Input (session 20). The controller is the pad and the PC keyboard is the PS2's USB keyboard,
    // as on the console. keyboardAsController brings back session 19's mapping: the keyboard is a
    // pad too, and types only while the game's on-screen keyboard is open (F3 flips it).
    bool keyboardAsController = false;
    bool vibration = true; // the game's actuators drive the controller's motors
    // Session 28 (v1.01). The SDL drivers controllers are read through (HostPadDriver: 0 automatic,
    // 1 XInput, 2 DirectInput); the controllers' player order as last arranged by hand (GUIDs,
    // ';'-separated); the multitap (0 = when a third player is there, 1 = always, 2 = never); which
    // player the keyboard plays as (0..3) with keyboardAsController; its keys, two per PS2 button
    // (raylib key codes, 0 = none, in kKeyBindNames' order); motor changes delayed this much (ms,
    // -1 = automatic: the audio output path's length, so the buzz lands with the music as heard).
    int padDriver = 0;
    std::string padOrder;
    int multitap = 0;
    int keyboardPlayer = 0;
    static constexpr int kKeyBindButtons = 16;
    int keyBindings[kKeyBindButtons][2] = {};
    int rumbleDelayMs = -1;
    // Session 35: holding a controller's SELECT opens the menu (a tap still reaches the game).
    bool selectOpensMenu = true;
    // Audio (session 21). The SPU2's own mix is the console's - these only turn the result down, as
    // a TV's volume knob would: 0..100 (the gain is the square, so the slider feels even), and
    // silence while the window is in the background.
    int volume = 100;
    bool muteUnfocused = false;
    // Session 28: WASAPI exclusive mode (ps2wasapi::setExclusive) - the device's shortest period.
    // Session 35 (user): shorter on some interfaces, much longer on many laptops' built-in audio.
    bool audioExclusive = false;
    // Session 28: the sound kept in step with the picture (hostAvSync), and what the PC cannot
    // measure itself - a TV's or monitor's own processing, a slow audio device - as ms the picture
    // is later than measured (negative: the sound is). Session 35: the picture waits for a slower
    // sound too, so negative offsets work.
    bool avSync = true;
    int avOffsetMs = 0;
    static constexpr int kAvOffsetMinMs = -150, kAvOffsetMaxMs = 150;
    // The game disc (session 22, ps2_disc.h): an image path, or "drive:M" for a disc drive. Empty =
    // ask at startup (the first-boot screen). Only the release layout uses it.
    std::string discSource;
    // Straight to the title screen: the intro movie reports itself finished at once (session 22);
    // session 24: the Sony and Harmonix logo screens are skipped too (ps2GameScreenRedirect).
    bool skipIntroMovie = false;
    // Session 24 (the user's idea): the very first start plays the whole intro, as a console would;
    // when it reaches the title, skip_intro turns on - once (a player who turns it off keeps it off).
    bool introSeen = false;
    // The launcher (session 23): the game starts behind it and waits at the title screen until Play.
    bool launcher = true;
    // Session 32: how the PS2's graphics work is spread over CPU threads (read at start). 0 =
    // automatic (fewer on a PC with few logical processors - hostCpuThreadsFewer), 1 = fewer (VIF1/VU1
    // and GS packets on the game thread: less CPU in all and no threads fighting over 2-4 cores),
    // 2 = more (their own threads, which a PC with many cores runs in parallel).
    int cpuThreads = 0;
    // Session 34: the game's frame rate. 0 = match the display (locked to its refresh when it is a
    // multiple of ~60 Hz: every frame shown once; else 60 Hz), 1 = the PS2's 59.94 Hz (NTSC, exact) on
    // the game's own clock - a fixed-refresh display then shows a frame twice now and then.
    // Session 35: the PS2's rate was the default in 1.0.2 RC7-RC9; the user then chose "match the
    // display" as the default again.
    int frameRate = 0;
    // Online play: the DNS server every lookup goes to first - PS Rewired's, which answers the
    // game's original server names (a console player types it into the network configuration).
    // Empty = the host's own resolver only. PS2X_ONLINE_DNS overrides it.
    std::string onlineDns = "67.222.156.250";
    // Session 35: the settings file's version (settings_version), for defaults that changed. Version 2
    // (1.0.2 RC7-RC9) had frame_rate 1 as its default - such a file takes 0 once; version 3 keeps it.
    // Files without a version (RC6 and older) keep what they saved (RC6's default was 0 too).
    static constexpr int kVersion = 3;
};

// Session 28: the PS2 buttons the keyboard can press, in HostSettings::keyBindings order, and their
// pad bits; hostDefaultKeyBindings fills the defaults (session 19's keys).
extern const char *const kKeyBindNames[HostSettings::kKeyBindButtons];
extern const uint16_t kKeyBindPadBits[HostSettings::kKeyBindButtons];
void hostDefaultKeyBindings(int bindings[HostSettings::kKeyBindButtons][2]);

// Session 28: how much later than the game sets them the controller's motors should run (ms):
// rumble_delay_ms, or automatically what puts the buzz where a console puts it beside the music -
// our music reaches the speaker later than the console's (output path less the synth's early
// start), and the console's pad sends motor data at the next VBlank.
int hostRumbleDelayMs();

// Session 28: audio/video sync. A PS2 on a CRT shows a frame ~1.4 ms after the game's flip and plays
// its music on time; here the picture reaches the screen V ms after the flip (measured: when each
// frame's fence signals - the display taking it - plus one refresh through the compositor) and a
// note reaches the speaker the output path's A ms after it is scheduled. The synth can play notes
// early, as far as the game's look-ahead allows (ps2SynthCompensationMs); the output can hold all
// sound back (ps2wasapi::setExtraDelayMs). Both are chosen so the music lands with the picture:
// sound faster than picture -> notes on schedule and the difference held back; slower -> notes
// early by the difference (what the look-ahead allows). av_sync=0: notes as early as possible and
// nothing held back - the old rule, the sound as close to the console's as it gets.
// Session 35: the look-ahead gives notes ~5 ms; the laptops' sound trailed their picture by 20-30 ms
// (240 Hz flips: picture 3-10 ms, sound path 37 ms). The picture now waits too: whole frames
// (GSGpuBackendSetPictureDelay - the fewest that leave the sound at most 6 ms behind what the early
// notes cover), then the sound is held back whatever the picture is now later.
struct HostAvSync
{
    bool known = false;      // a picture latency has been measured
    double videoMs = 0.0;    // flip -> on screen, measured, plus av_offset_ms and the picture delay
    double audioMs = 0.0;    // the output path (schedule -> device)
    double earlyCapMs = 10.0; // the most the synth may play its notes early
    double holdBackMs = 0.0; // all sound held back this much
    int pictureDelayFrames = 0; // the picture held back this many frames
    double pictureDelayMs = 0.0;
};
HostAvSync hostAvSync();
// Main thread, once a frame: chooses the picture delay (it moves only after holding 2 s, and keeps
// a delay that still works unless one frame fewer clearly would).
void hostAvSyncUpdate();
// Main thread, once a frame: when it reached the screen, ns after its flip (from its frame fence).
void hostDisplayNoteVideoLatency(int64_t flipToShownNs);
void hostDisplayResetVideoLatency(); // the window changed: measured afresh (main thread)

HostSettings &hostSettings();
// Session 32: does "automatic" CPU threads mean fewer threads on this PC (few logical processors)?
bool hostCpuThreadsFewer();
// Session 33: keep the calling thread (the game thread and the VIF1/GIF workers) off logical
// processors 0 and 1, where Windows handles most device interrupts. See the definition.
void hostPlaceHotThread(const char *name);
// Session 35: log the calling thread's stack size ("[threads] <name> stack: N KB"), with a warning
// below 4 MB - the game thread needs more than 1 MB going online (CMakeLists.txt, /STACK).
void hostLogThreadStack(const char *name);
void hostSettingsLoad();
void hostSettingsSave();
// Hands the online DNS server to the network layer (after hostSettingsLoad).
void hostSettingsApplyNetwork();

// Windows: make the process per-monitor DPI aware (v2) - call before the window exists. Then
// Windows never bitmap-stretches the window (which blurred every internal resolution at 150-200%
// display scaling) and every window size raylib reports is in physical pixels, before and after
// a resize or a move to another monitor. raylib's own FLAG_WINDOW_HIGHDPI fixes its logical ->
// physical scale at creation and drew the picture 1.25x too large after a maximise (session 18).
void hostEnableDpiAwareness();
// The display scale (DPI / 96) of the monitor a native window handle is on; 1 elsewhere.
float hostWindowDpiScale(void *nativeWindow);

// The displayed aspect ratio for a window of the given size (width / height). 4:3 while a
// full-screen video plays, whatever the setting (session 20: widescreen is for the 3D view -
// "stretched video is bad video", the user).
float hostDisplayAspect(int windowWidth, int windowHeight);
// The MPEG stubs report each full-screen video picture they hand the game, and the end of the
// stream; a video counts as showing until 250 ms after its last picture (any thread).
void hostNoteFullscreenVideoFrame();
void hostEndFullscreenVideo();
bool hostFullscreenVideo();

// THE DISPLAY CLOCK (session 18). The guest's VBlank ran on its own 60.00 Hz host timer and the
// display refreshed on another, at a random phase: frames were shown twice or skipped whenever the
// two slid past each other - judder, worse in heavy scenes where frame times vary. With vsync on,
// the main thread's swaps return on display refreshes; it estimates the refresh period and phase
// from them (a small PLL) and publishes a lock here when ~60 Hz is a whole multiple of it. The EE
// scheduler then puts each VBlankStart just after a display refresh (hostDisplayLockedDeadline),
// so the game runs at the panel's own rate (59.94 or 60.00 Hz) and each frame is shown exactly once.
// The music and the chart both advance per guest frame, so they stay together.
// `directFlip`: the window's frames go straight to the display (exclusive fullscreen) - lock to the
// display's own vblank; otherwise the compositor takes them on ITS clock - lock to DWM's (session 23).
void hostDisplayClockUpdate(int64_t swapReturnNs, double refreshHz, bool vsyncOn, bool directFlip = false);
void hostDisplayClockReset();
bool hostDisplayLocked();
// The deadline for the next guest VBlankStart after one at `previousNs` (steady_clock ns), snapped
// to the display clock; `nominalNs` when not locked.
int64_t hostDisplayLockedDeadline(int64_t previousNs, int64_t nominalNs);
// Session 24: the lock stood down because the clock it followed kept jumping (EE-thread guard in
// hostDisplayLockedDeadline; PS2X_LOCK_STEADY_GUARD=0 = off).
bool hostDisplayClockUnsteady();
// Tests: lock to this grid (phase = a display refresh, period = the guest frame, refresh = the
// display's own period, offset = VBlank after the refresh), and clear the guard (unless !clearGuard).
void hostDisplayLockForTest(int64_t phaseNs, int64_t periodNs, int64_t refreshNs, int64_t offsetNs, bool clearGuard = true);
// For stats: the locked guest frame period (ns), 0 when not locked.
int64_t hostDisplayPeriodNs();
// The compositor's refresh clock (DwmGetCompositionTimingInfo): the steady_clock time of the last
// display vblank and the refresh period, in ns. False where there is none (session 23).
bool hostCompositorVblank(int64_t &vblankNs, int64_t &periodNs);
// Session 23: the host's flip -> swap time for the frame just presented (main thread, once per
// present). Sets how far ahead of the display refresh the guest VBlank sits (the "lead").
// `workNs`: flip -> frame drawn (the host's own work); `fenceWaitNs`: then waiting for the previous
// frame to leave the queue.
void hostDisplayNotePresent(int64_t workNs, int64_t fenceWaitNs);
// The current lead: guest VBlank -> the display refresh that shows its frame (0 when not locked).
int64_t hostDisplayPresentLeadNs();
// Session 34: in a composed window (windowed, or borderless DWM composes), how long after its
// VBlank each frame is handed over (the main thread holds a frame that is ready earlier) - so the
// swap lands half a refresh from DWM's cutoff whatever the frame cost. 0 = no hold.
int64_t hostDisplayComposedHoldNs();
// Session 34: the window swaps with interval 0 (its copy is made at once, not held for a vblank) -
// the composed timing aims mid-slot then, early in the slot otherwise. Main thread.
void hostDisplaySetSwapImmediate(bool immediate);
// Session 34: the refresh grid the frame lock follows (a vblank of that clock, steady ns, and its
// refresh period) - DWM's for a composed window. False when not locked.
bool hostDisplayLockGrid(int64_t &vblankNs, int64_t &refreshNs);
// Session 35: the compositor's grid for a composed window - the lock's when locked, else DWM's own
// clock (the PS2's frame rate runs unlocked). False where there is none.
bool hostDisplayComposedGrid(int64_t &vblankNs, int64_t &refreshNs);
// Session 34: the frame_rate setting (any thread). The game's own frame period in ns: 1001/60000 s
// for the PS2's 59.94 Hz, and with "match the display" the 16.667 ms it always had (the display lock
// places those VBlanks itself). hostFrameRateFixed: the PS2's rate - no lock.
int64_t hostGuestFramePeriodNs();
bool hostFrameRateFixed();
// Session 34, the PS2's rate on a fixed-refresh display (main thread, once per presented frame):
// when to swap a frame whose even hand-over time is idealNs - the display slot it goes to, moved on
// by one (a frame shown twice) only when the two clocks have slid a refresh apart. idealNs itself
// otherwise (variable refresh, no clock, the setting off).
int64_t hostDisplayFixedRateSwapNs(int64_t idealNs);
// Session 34: sleep until a steady-clock time (ns): a high-resolution waitable timer for all but the
// last ~0.3 ms, then yields (caller's thread; any thread).
void hostSleepUntilNs(int64_t targetNs);
// Back to the widest lead and hold it (~30 s): the queue stuck again right after a recovery.
void hostDisplayWidenLead();
// Session 28: was the GPU done with the last presented frame 1.5 ms before the refresh meant to
// show it (main thread, a fence checked then)? Steers the adaptive lead.
void hostDisplayNoteFrameDone(bool inTime);
// Session 28: the GPU was seen done with a presented frame this long after its flip (main thread,
// polled at ~1 ms steps, so up to ~1 ms late): the adaptive lead keeps above the last ~30 s of these.
void hostDisplayNoteFrameDoneSeen(int64_t sinceFlipNs);
// PS2X_PRESENT_LEAD=adaptive: the short, GPU-steered lead (opt-in; the checks above run only then).
bool hostDisplayAdaptiveLead();
// Session 28: a borderless window covering the monitor is often flipped straight to the display -
// NVIDIA's OpenGL here: its frame fence signals at the display's own vblank, where a copy into the
// compositor's surface would signal soon after the swap. Locked to the compositor's clock (9.7 ms
// off the display's here), every frame then waited ~5 ms for the one before and missed its refresh:
// 21.5 ms from the flip to scan-out, exclusive fullscreen 14.7. Fed (main thread) with when each
// frame's post-swap fence was seen signalled; hostDisplayWindowFlips() then says to lock to the
// display's own clock, as with exclusive fullscreen. Reset when the window mode changes.
void hostDisplayNoteSwapFenceDone(int64_t doneNs);
bool hostDisplayWindowFlips();
bool hostDisplayWindowFlipsDecided(); // a first verdict since the window last changed
void hostDisplayResetWindowFlips();
// Session 28: a frame was shown a refresh late (its fence still pending after this VBlank): widen
// the lead by 2 ms and hold it ~20 s.
void hostDisplayNoteMissedRefresh();
// Frames go straight to the display (exclusive fullscreen), locked, and unchanged for 5 s: only
// then does a pending frame fence mean "a whole refresh behind" (with a compositor it need not).
bool hostDisplayDirectFlipSettled(int64_t nowNs);
// Session 23: the host loop's wake-up. It used to poll with 250 us sleeps, which Windows rounds to
// ~1 ms, so it saw the game's flip ~1.35 ms late and by then had the next frame's GS work to run
// before presenting. The guest's VBlank, its flip and a GS sync request now wake it at once.
void hostLoopWake();
void hostLoopWait(int64_t maxNs);
// Session 23: the display's own vblank clock (D3DKMTWaitForVerticalBlankEvent on a thread, for the
// monitor the window is on). PS2X_VBLANK_CLOCK=0 = DWM's clock only.
void hostVblankClockStart(void *nativeWindow);
void hostVblankClockStop();
bool hostRealVblank(int64_t &vblankNs, int64_t &periodNs);
// Diagnostic: where DWM's vblank grid sits after the display's real one, ms (-1 = unknown).
double hostVblankPhaseDiffMs();

// What the widescreen hook multiplies the camera's horizontal projection scale by: 1 when off,
// else (4/3) / displayed aspect. Set by the main thread every frame, read by the EE thread.
float hostWidescreenFactor();
void hostSetWidescreenFactor(float factor);

// EE thread, at every VBlankStart (ps2_game_hooks.cpp): re-applies a changed widescreen factor to
// the cameras that already exist, so the setting takes effect within a frame.
void ps2GameHooksOnVBlank();
// Online: Amplitude's clock sync and song position, logged as `[online]` (session 22; called from
// the SCE-RT network stubs, so only while online).
void ps2GameHooksOnlineTiming(uint8_t *rdram, uint64_t vsyncTick);

// The PC keyboard's lock keys: bit 0 Num Lock, 1 Caps Lock, 2 Scroll Lock (session 19).
uint8_t hostKeyboardLocks();

// True while the game's on-screen keyboard (Amplitude's KeyboardPanel) is open - set by the
// Enter/Exit hooks in ps2_game_hooks.cpp, read by the main thread's keyboard routing (ps2_pad.cpp).
bool ps2GameTextEntryActive();

// ---- The launcher's game side (session 23, ps2_game_hooks.cpp) ----------------------------------
// The launcher shows over the title screen until "Play": the title's own attract demo waits, and the
// intro movie is skipped on the way there.
// Amplitude's title screen started (sub_18D200 set its attract deadline, screen +0x70) - hand edit
// in src/runner/sub_0018D200_0x18d200.cpp.
void ps2LauncherOnTitleEnter(uint8_t *rdram, uint32_t screen);
// EE thread, every VBlank: holds / re-arms the attract deadline.
void ps2LauncherOnVBlank(uint8_t *rdram);
// The launcher is up (hold the attract demo, skip the intro movie) - set by the menu.
void ps2LauncherSetActive(bool active);
bool ps2LauncherActive();
bool ps2LauncherTitleReached();
// Session 24: the launcher covers the boot (with "skip intro" on: the game goes straight to its
// title behind it). Off, a launcher start plays the intro in view - logos, movie, START skips it -
// and the launcher comes up over the title.
void ps2LauncherSetBootHidden(bool hidden);
bool ps2LauncherBootHidden();
// Session 24 (EeScheduler.cpp): the hidden boot runs uncapped - the guest's VBlanks, alarms and
// spins at host speed - until the title; switching it off re-anchors the clock to real time there.
void ps2EeSetTurbo(bool on);
bool ps2EeTurbo();
// Session 24: this is the first start (the release layout, intro_seen=0). ps2IntroTakeFirstBootDone
// (main thread) is true once, when that start has reached the title - then skip_intro turns on.
void ps2IntroSetFirstBoot(bool firstBoot);
bool ps2IntroTakeFirstBootDone();
// Session 24, hand edit in src/runner/sub_0020D718_0x20d718.cpp (the game's "go to screen" by name):
// with skip_intro on, before the title, the Sony and Harmonix logo screens become the game's own
// "blank" screen - the boot then goes on as soon as its data has loaded. PS2X_SKIP_LOGOS=0/1 overrides.
struct R5900Context;
void ps2GameScreenRedirect(uint8_t *rdram, R5900Context *ctx);

#endif
