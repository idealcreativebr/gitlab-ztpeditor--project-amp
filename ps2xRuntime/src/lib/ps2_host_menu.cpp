// The in-game menu - see runtime/ps2_host_menu.h (session 23). Built into the runner with the
// debug panel (it owns the ImGui context); the state the runtime needs is ps2_host_menu_state.cpp.

#include "runtime/ps2_host_menu.h"
#include "runtime/ps2_capture.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_host_gamepad.h"
#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_audio_wasapi.h"
#include "runtime/ps2_cheats.h"
#include "runtime/ps2_harmonix_synth.h"
#include "runtime/ps2_disc.h"
#include "runtime/ps2_keyboard.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/gs/gs_gpu_backend.h"

#include "imgui.h"
#include "raylib.h"

#include <thread>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace
{
    enum Tab
    {
        kVideo,
        kAudio,
        kControls,
        kGame,
        kCheats,
        kAbout,
        kTabCount
    };
    const char *kTabNames[kTabCount] = {"Video", "Audio", "Controls", "Game", "Cheats", "About"};

    bool g_open = false;
    bool g_quitOpen = false;
    bool g_quitJustOpened = false;
    bool g_releaseWait = false; // closed, but a button that closed it is still held
    int g_tab = kVideo;
    int g_selectTab = -1;       // a tab to switch to this frame (L1 / R1)
    bool g_justOpened = false;
    // Session 28: the keyboard key being rebound (button * 2 + which of its two keys), -1 = none.
    int g_keyCapture = -1;
    bool g_keyCaptureEnded = false; // a capture took a key; it stays out of navigation until released

    // ---- the controller drives ImGui's keyboard navigation (not raylib's pad reading) ----------
    struct PadNav
    {
        uint16_t last = 0;
        uint16_t blocked = 0; // held when the menu opened: counts only after release
        bool lastGuide = false;

        // Returns the buttons newly pressed this frame.
        uint16_t feed(ImGuiIO &io, bool feedImGui)
        {
            if (!ps2HostGamepadActive())
                return 0;
            const HostPadSnapshot pad = ps2HostGamepadSnapshot();
            uint16_t held = pad.connected ? pad.buttons : 0u;
            if (pad.connected) // the left stick as the d-pad
            {
                held |= pad.ly < 0x40u ? 0x0010u : 0u;
                held |= pad.ly > 0xC0u ? 0x0040u : 0u;
                held |= pad.lx < 0x40u ? 0x0080u : 0u;
                held |= pad.lx > 0xC0u ? 0x0020u : 0u;
            }
            blocked &= held;
            held &= static_cast<uint16_t>(~blocked);
            const uint16_t pressed = held & static_cast<uint16_t>(~last);
            if (feedImGui)
            {
                struct Map
                {
                    uint16_t bit;
                    ImGuiKey key;
                };
                static const Map kMap[] = {{0x0010u, ImGuiKey_UpArrow},   {0x0040u, ImGuiKey_DownArrow},
                                           {0x0080u, ImGuiKey_LeftArrow}, {0x0020u, ImGuiKey_RightArrow},
                                           {0x4000u, ImGuiKey_Space},     {0x2000u, ImGuiKey_Escape}};
                const uint16_t changed = held ^ last;
                for (const Map &m : kMap)
                    if (changed & m.bit)
                        io.AddKeyEvent(m.key, (held & m.bit) != 0u);
            }
            last = held;
            return pressed;
        }

        bool guidePressed()
        {
            const bool guide = ps2HostGamepadActive() && ps2HostGamepadSnapshot().guide;
            const bool edge = guide && !lastGuide;
            lastGuide = guide;
            return edge;
        }

        void blockHeld()
        {
            const HostPadSnapshot pad = ps2HostGamepadSnapshot();
            blocked = pad.connected ? pad.buttons : 0u;
            last = 0;
        }
    };
    PadNav g_nav;

    // ---- look ----------------------------------------------------------------------------------
    struct Fonts
    {
        ImFont *regular = nullptr;
        ImFont *bold = nullptr;
    };
    Fonts g_fonts;
    bool g_fontsTried = false;

    void loadFonts()
    {
        if (g_fontsTried)
            return;
        g_fontsTried = true;
        std::filesystem::path dir;
        if (const char *windir = std::getenv("WINDIR"); windir && *windir)
            dir = std::filesystem::path(windir) / "Fonts";
        auto load = [&](const char *name) -> ImFont *
        {
            const std::filesystem::path file = dir / name;
            std::error_code ec;
            if (dir.empty() || !std::filesystem::exists(file, ec))
                return nullptr;
            return ImGui::GetIO().Fonts->AddFontFromFileTTF(file.string().c_str(), 20.0f);
        };
        g_fonts.regular = load("segoeui.ttf");
        g_fonts.bold = load("segoeuib.ttf");
        if (g_fonts.bold == nullptr)
            g_fonts.bold = g_fonts.regular;
    }

    const ImVec4 kAccent(0.30f, 0.78f, 1.00f, 1.0f);   // Amplitude's cyan
    const ImVec4 kAccentDim(0.16f, 0.36f, 0.52f, 1.0f);
    const ImVec4 kWarm(1.00f, 0.78f, 0.25f, 1.0f);

    void hint(const char *text)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", text);
        ImGui::PopStyleColor();
    }

    void heading(const char *text)
    {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        ImGui::SeparatorText(text);
        ImGui::PopStyleColor();
    }

    bool closeRequestedByKey()
    {
        // Escape (or the controller's Circle, fed as Escape) closes - unless it is closing a combo,
        // a text field or a popup inside the menu.
        return ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::IsAnyItemActive() &&
               !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    }

    void closeMenu()
    {
        g_keyCapture = -1;
        g_open = false;
        g_releaseWait = true;
    }

    // ---- the launcher (session 23) ---------------------------------------------------------------
    // The user's picture, after Dusklight's: once the game is set up it boots behind this, goes
    // straight to its title screen and waits there - the logo animating in the top half, the music
    // at a quarter, the attract demo held (ps2_game_hooks.cpp) - until Play hands the player the
    // title's own "press START" screen.
    struct Launcher
    {
        bool checked = false;     // ps2LauncherActive() read on the first frame
        bool on = false;
        double startedAt = 0.0;   // GetTime()
        double readyAt = -1.0;    // the title came up (or the wait for it gave up)
        bool playPending = false; // Play before the title was up: hand over when it is
        bool firstFrame = true;
        double autoPlayAt = -1.0; // PS2X_LAUNCHER_PLAY_AT=<s> (tests)
        // Session 24: skip intro off - the intro plays in view (the game has the controller, so
        // START skips the movie as on the console); the launcher comes up once the title is there.
        bool visibleIntro = false;
    };
    Launcher g_launcher;
    // Longer than any boot to the title (~10 s); past it the game is shown as it is - something
    // else (a memory card message?) may want the player.
    constexpr double kTitleWaitS = 45.0;

    void launcherPlay()
    {
        g_launcher.on = false;
        ps2LauncherSetActive(false);
        g_releaseWait = true; // the press that chose Play is not the title's START
        std::fprintf(stderr, "[launcher] play: over to the title screen\n");
    }

    void pushFont(ImFont *font, float size)
    {
        ImGui::PushFont(font != nullptr ? font : ImGui::GetFont(), size);
    }

    void centeredText(const char *text, const ImVec4 &color)
    {
        const float width = ImGui::CalcTextSize(text).x;
        ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowWidth() - width) * 0.5f));
        ImGui::TextColored(color, "%s", text);
    }

    void drawLauncher(const ImVec2 &display, float ui, float text)
    {
        const double now = GetTime();
        ImDrawList *bg = ImGui::GetBackgroundDrawList();

        // Until the title is up the game is hidden (its boot logos); then it fades in. After an intro
        // played in view (session 24) there is nothing to uncover: the panel fades in over the title.
        float cover = 1.0f;
        if (g_launcher.readyAt >= 0.0)
            cover = 1.0f - std::clamp(static_cast<float>((now - g_launcher.readyAt) / 0.8), 0.0f, 1.0f);
        float appear = 1.0f;
        if (g_launcher.visibleIntro)
        {
            appear = 1.0f - cover;
            cover = 0.0f;
        }
        if (cover > 0.0f)
            bg->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(8, 9, 16, static_cast<int>(255.0f * cover)));

        // The panel: the bottom ~38%, fading in from its top edge. Amplitude's logo box ends ~58% of
        // the way down the picture, so it stays clear; the title's "press START" line is under it.
        const float top = std::floor(display.y * 0.62f);
        const float solid = std::floor(display.y * 0.71f);
        const ImU32 clear = IM_COL32(6, 7, 12, 0);
        const ImU32 dark = IM_COL32(6, 7, 12, static_cast<int>(244.0f * appear));
        bg->AddRectFilledMultiColor(ImVec2(0.0f, top), ImVec2(display.x, solid), clear, clear, dark, dark);
        bg->AddRectFilled(ImVec2(0.0f, solid), display, dark);

        if (cover > 0.0f)
        {
            // The wait: the name, and a bar that sweeps while the game boots.
            ImGui::SetNextWindowPos(ImVec2(0.0f, display.y * 0.22f));
            ImGui::SetNextWindowSize(ImVec2(display.x, display.y * 0.30f));
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, cover);
            ImGui::Begin("##launcher-wait", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus);
            pushFont(g_fonts.bold, 58.0f * text);
            centeredText("PROJECT AMP", kWarm);
            ImGui::PopFont();
            const int dots = static_cast<int>(now * 3.0) % 4;
            char line[64];
            std::snprintf(line, sizeof(line), "Starting Amplitude%.*s", dots, "...");
            const float lineWidth = ImGui::CalcTextSize("Starting Amplitude...").x;
            ImGui::SetCursorPosX((ImGui::GetWindowWidth() - lineWidth) * 0.5f);
            ImGui::TextColored(ImVec4(0.55f, 0.62f, 0.78f, 1.0f), "%s", line);
            ImGui::Dummy(ImVec2(0.0f, 10.0f * ui));
            {
                const float w = 280.0f * ui, h = 3.0f * ui;
                const ImVec2 at(ImGui::GetWindowPos().x + (ImGui::GetWindowWidth() - w) * 0.5f, ImGui::GetCursorScreenPos().y);
                ImDrawList *dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), ImGui::GetColorU32(ImVec4(0.16f, 0.22f, 0.34f, 1.0f)), h);
                const float phase = static_cast<float>(std::fmod(now, 1.6) / 1.6);
                const float seg = w * 0.25f;
                const float x0 = at.x + (w + seg) * phase - seg;
                dl->AddRectFilled(ImVec2(std::max(at.x, x0), at.y), ImVec2(std::min(at.x + w, x0 + seg), at.y + h),
                                  ImGui::GetColorU32(kAccent), h);
            }
            ImGui::End();
            ImGui::PopStyleVar();
        }

        // Play, Settings, Quit - the controller's d-pad moves between them, Cross (or START) picks.
        const float rowTop = top + (display.y - top) * 0.20f;
        ImGui::SetNextWindowPos(ImVec2(0.0f, rowTop));
        ImGui::SetNextWindowSize(ImVec2(display.x, display.y - rowTop));
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, appear);
        ImGui::Begin("##launcher", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar);
        const float gap = 14.0f * ui;
        const float fit = std::min(1.0f, (display.x - 40.0f * ui) / (560.0f * ui));
        const float height = 58.0f * ui * fit;
        const float playW = 250.0f * ui * fit, settingsW = 170.0f * ui * fit, quitW = 120.0f * ui * fit;
        ImGui::SetCursorPosX(std::max(0.0f, (display.x - (playW + settingsW + quitW + 2.0f * gap)) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 10.0f * ui));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8.0f * ui);

        pushFont(g_fonts.bold, 27.0f * text * fit);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.50f, 0.78f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.62f, 0.92f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.30f, 0.72f, 1.00f, 1.0f));
        const char *playLabel = g_launcher.playPending ? "STARTING...##play" : "PLAY##play";
        if (ImGui::Button(playLabel, ImVec2(playW, height)))
            g_launcher.playPending = true;
        ImGui::PopStyleColor(3);
        if (g_launcher.firstFrame)
        {
            ImGui::SetItemDefaultFocus();
            ImGui::SetNavCursorVisible(true);
        }
        ImGui::PopFont();

        pushFont(g_fonts.regular, 22.0f * text * fit);
        ImGui::SameLine();
        if (ImGui::Button("Settings", ImVec2(settingsW, height)))
        {
            g_open = true;
            g_justOpened = true;
            g_nav.blockHeld();
        }
        ImGui::SameLine();
        if (ImGui::Button("Quit", ImVec2(quitW, height)))
        {
            g_quitOpen = true;
            g_quitJustOpened = true;
            g_nav.blockHeld();
        }
        ImGui::PopFont();
        ImGui::PopStyleVar(2);

        // Whether there is anything to play with.
        ImGui::Dummy(ImVec2(0.0f, 6.0f * ui));
        pushFont(g_fonts.regular, 17.0f * text);
        {
            const std::string name = ps2HostGamepadName();
            std::string line;
            ImVec4 color(0.55f, 0.62f, 0.78f, 1.0f);
            if (!name.empty())
                line = "Controller: " + name;
            else
            {
                bool unrecognised = false;
                for (const HostJoystickInfo &d : ps2HostGamepadDevices())
                    unrecognised |= !d.mapped;
                color = kWarm;
                if (unrecognised)
                    line = "A controller is connected but not set up - Settings > Controls sets it up.";
                else if (hostSettings().keyboardAsController)
                    line = "No controller - the keyboard plays: " + ps2KeyboardBindingSummary() + ".";
                else
                    line = "No controller found. Connect one, or turn on keyboard play in Settings > Controls.";
            }
            centeredText(line.c_str(), color);
        }
        if (!perfreport::gpuWarning().empty())
            centeredText("Running on the power-saving graphics chip - Settings > Video says how to switch.", kWarm);
        centeredText("Cross / Enter: select      Home / F1: settings      Esc: quit",
                     ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::PopFont();
        ImGui::End();
        ImGui::PopStyleVar();
        g_launcher.firstFrame = false;
    }

    // ---- Video ---------------------------------------------------------------------------------
    bool drawVideo(HostSettings &hs)
    {
        bool changed = false;
        heading("Window");
        static const char *kModes[] = {"Windowed", "Fullscreen (borderless)", "Fullscreen (exclusive)"};
        int mode = static_cast<int>(hs.windowMode);
        if (ImGui::Combo("Display mode", &mode, kModes, IM_ARRAYSIZE(kModes)))
        {
            hs.windowMode = static_cast<HostSettings::WindowMode>(mode);
            changed = true;
        }
        hint("Exclusive fullscreen has the lowest latency. Alt+Enter switches between a window and fullscreen.");

        // Session 28: which GPU draws the game (and a warning when a two-GPU PC picked the slow one).
        {
            const std::string gpu = perfreport::gpuInUse();
            if (!gpu.empty())
            {
                std::string text = "Graphics card: " + gpu.substr(0, gpu.find(" | "));
                hint(text.c_str());
            }
            const std::string warning = perfreport::gpuWarning();
            if (!warning.empty())
            {
                ImGui::PushStyleColor(ImGuiCol_Text, kWarm);
                ImGui::TextWrapped("%s", warning.c_str());
                ImGui::PopStyleColor();
            }
        }

        heading("Picture");
        static const char *kScales[] = {"Match window",       "1x native (640x448)", "2x (1280x896)",
                                        "3x (1920x1344)",     "4x (2560x1792)",      "5x (3200x2240) - 4K",
                                        "6x (3840x2688)",     "7x (4480x3136)",      "8x (5120x3584)"};
        int scale = std::clamp(hs.internalScale, 0, 8);
        if (ImGui::Combo("Internal resolution", &scale, kScales, IM_ARRAYSIZE(kScales)))
        {
            hs.internalScale = scale;
            changed = true;
        }
        {
            char text[160];
            std::snprintf(text, sizeof(text), "Rendering at %ux. Higher costs GPU time and video memory - lower it if the game stutters.",
                          GSGpuBackendScale());
            hint(text);
        }
        static const char *kAspects[] = {"4:3 (original)", "16:9 widescreen - wider view", "16:9 stretched",
                                         "Fill screen - wider view", "Fill screen - stretched"};
        using A = HostSettings::Aspect;
        int choice = 0;
        if (hs.aspect == A::Widescreen)
            choice = hs.widescreenCamera ? 1 : 2;
        else if (hs.aspect == A::Stretch)
            choice = hs.widescreenCamera ? 3 : 4;
        if (ImGui::Combo("Aspect ratio", &choice, kAspects, IM_ARRAYSIZE(kAspects)))
        {
            static const A kAspectOf[] = {A::Standard, A::Widescreen, A::Widescreen, A::Stretch, A::Stretch};
            hs.aspect = kAspectOf[choice];
            hs.widescreenCamera = choice == 1 || choice == 3;
            changed = true;
        }
        if (hs.aspect == A::Stretch && hs.widescreenCamera)
            hint("The picture fills the window or monitor at any shape - ultrawide, 16:10, a window dragged "
                 "wide: the 3D view shows more at the sides, menus and the HUD keep their shape in the middle.");
        else if (hs.widescreenCamera)
            hint("The 3D view shows more at the sides; menus and the HUD keep their shape in the middle.");
        else if (hs.aspect != A::Standard)
            hint("The 4:3 picture is stretched to fit - everything comes out wider.");
        static const char *kFilters[] = {"Sharp (nearest)", "Bilinear", "Area"};
        int filter = std::clamp(hs.scaleFilter, 0, 2);
        if (ImGui::Combo("Scaling filter", &filter, kFilters, IM_ARRAYSIZE(kFilters)))
        {
            hs.scaleFilter = filter;
            hs.bilinear = filter != 0;
            changed = true;
        }
        hint(filter == 2   ? "Area: each screen pixel averages exactly the picture pixels it covers - smooth, no shimmer "
                             "when rendering above the window's resolution, crisp when below it."
             : filter == 1 ? "Bilinear: smooth; can shimmer when the internal resolution is much higher than the window's."
                           : "Sharp: nearest pixel; blocky, uneven when the scale is not a whole number.");

        heading("Frame pacing");
        // Session 34: the game's frame rate - the display's, the PS2's own, or exactly 60.
        static const char *kRates[] = {"Match the display (smoothest)", "PS2 (59.94 Hz)"};
        int rate = std::clamp(hs.frameRate, 0, 1);
        if (ImGui::Combo("Game frame rate", &rate, kRates, IM_ARRAYSIZE(kRates)))
        {
            hs.frameRate = rate;
            changed = true;
        }
        if (rate == 1)
            hint("The speed of a real PlayStation 2 (NTSC, 59.94 frames a second). On a G-SYNC / FreeSync or 59.94 Hz "
                 "display every frame is shown evenly - record at 59.94 fps. On a 60 Hz display one frame shows twice "
                 "about every 15 seconds.");
        else if (hs.vsync && hostDisplayLocked())
        {
            // The rate the game runs at, locked to this display - what a recorder should run at so it
            // never drifts against the game (one clock, both on Windows' performance counter).
            const double fps = 1.0e9 / static_cast<double>(std::max<int64_t>(1, hostDisplayPeriodNs()));
            char text[400];
            std::snprintf(text, sizeof(text),
                          "Every frame is shown exactly once: the game runs at this display's own rate, %.3f frames a second "
                          "(a PS2 runs at 59.94). Recording? Set the recorder to the same %.3f fps and it captures every "
                          "frame - in OBS: Settings > Video > FPS type 'Fractional FPS Value', %lld / 1000.",
                          fps, fps, static_cast<long long>(std::llround(fps * 1000.0)));
            hint(text);
        }
        else
            hint("The game follows the display's own refresh when it can, so every frame is shown exactly once.");
        if (ImGui::Checkbox("VSync", &hs.vsync))
            changed = true;
        if (hs.vsync && hostFrameRateFixed())
            hint("The game keeps the frame rate chosen above; frames go out evenly spaced.");
        else if (hs.vsync)
        {
            char text[200];
            if (hostDisplayLocked())
                std::snprintf(text, sizeof(text), "Locked to the display: %.3f Hz, every frame shown once.",
                              1.0e9 / static_cast<double>(std::max<int64_t>(1, hostDisplayPeriodNs())));
            else
                std::snprintf(text, sizeof(text), "%s",
                              "Not locked to the display: its refresh rate is not a multiple of 60 Hz, it has variable refresh "
                              "(G-SYNC / FreeSync: the game keeps its own steady clock), or it is still being measured.");
            hint(text);
        }
        else
            hint("The game keeps its own steady 60 Hz clock. On a G-SYNC / FreeSync display this is smooth and tear-free.");

        // Session 32: how the PS2's graphics work is spread over the CPU (read at start).
        heading("Performance");
        static const char *kThreads[] = {"Automatic", "Fewer threads (2-4 core PCs)", "More threads (6+ cores)"};
        int threads = std::clamp(hs.cpuThreads, 0, 2);
        if (ImGui::Combo("CPU threads", &threads, kThreads, IM_ARRAYSIZE(kThreads)))
        {
            hs.cpuThreads = threads;
            changed = true;
        }
        {
            char text[260];
            std::snprintf(text, sizeof(text),
                          "Takes effect the next time the game starts. %sThis PC has %u logical processors%s.",
                          threads == 1 ? "Fewer: the PS2's graphics processing shares the game's thread - less CPU in all, best "
                                         "when there are few cores. "
                          : threads == 2 ? "More: it gets threads of its own, which run in parallel on a PC with many cores. "
                                         : "",
                          std::thread::hardware_concurrency(),
                          threads == 0 ? (hostCpuThreadsFewer() ? ": Automatic uses fewer threads" : ": Automatic uses more threads") : "");
            hint(text);
        }
        return changed;
    }

    // ---- Audio ---------------------------------------------------------------------------------
    bool drawAudio(HostSettings &hs)
    {
        bool changed = false;
        heading("Volume");
        int volume = std::clamp(hs.volume, 0, 100);
        if (ImGui::SliderInt("Volume", &volume, 0, 100, "%d%%"))
        {
            hs.volume = volume;
            changed = true;
        }
        if (volume > 0)
        {
            char text[160];
            const double gain = (volume / 100.0) * (volume / 100.0);
            std::snprintf(text, sizeof(text), "%.1f dB. The PS2's own mix is untouched; this turns its output down, like a TV.",
                          20.0 * std::log10(gain));
            hint(text);
        }
        if (ImGui::Checkbox("Mute when the game is in the background", &hs.muteUnfocused))
            changed = true;
        // Session 29 (user): exclusive output follows Windows' volume now (ps2_audio_wasapi.cpp), so
        // ticking it leaves the slider where the player last put it (session 28 set it to 50%).
        if (ImGui::Checkbox("Exclusive audio (lowest latency)", &hs.audioExclusive))
            changed = true;
        hint(hs.audioExclusive
                 ? "The game has the audio device to itself, at its shortest period: the music reaches you sooner. Other "
                   "programs are silent while it runs. Windows' volume slider still applies, as in shared mode."
                 : "Shares the audio device with other programs (Windows mixes them), at a longer period.");

        // Session 28: the sound kept in step with the picture (hostAvSync).
        heading("Picture and sound");
        char text[320];
        if (ImGui::Checkbox("Keep the sound in step with the picture", &hs.avSync))
            changed = true;
        {
            const HostAvSync av = hostAvSync();
            if (!hs.avSync)
                hint("Off: the music plays as early as the game allows, as close to the console as it gets - "
                     "the picture may trail it by a few ms.");
            else if (!av.known)
                hint("Measuring the picture's delay... (needs VSync on)");
            else
            {
                std::snprintf(text, sizeof(text),
                              "The picture reaches the screen ~%.1f ms after the game shows it%s, the sound the device ~%.1f ms after "
                              "it is played: the music is %s.",
                              av.videoMs, hs.avOffsetMs != 0 ? " (with the offset below)" : "", av.audioMs,
                              av.holdBackMs > 0.0 ? "held back to match" : "played early to match");
                hint(text);
                std::snprintf(text, sizeof(text), "Now: %.1f ms early, %.1f ms held back.", ps2SynthCompensationMs(),
                              ps2wasapi::extraDelayMs());
                hint(text);
            }
            int offset = hs.avOffsetMs;
            ImGui::BeginDisabled(!hs.avSync);
            if (ImGui::SliderInt("Display / speaker offset", &offset, -40, 150, "%d ms"))
            {
                hs.avOffsetMs = offset;
                changed = true;
            }
            ImGui::EndDisabled();
            hint("What the PC cannot measure. A TV or monitor shows the picture some ms after it gets it (most TVs: "
                 "10-30 ms even in game mode): if the picture still trails the music, move this right. If the sound "
                 "trails instead (Bluetooth headphones, a slow receiver), move it left.");
        }

        heading("Output");
        const PS2AudioMixer &mixer = ps2AudioMixer();
        const ps2wasapi::Status out = ps2wasapi::status();
        if (mixer.nativeOutput())
        {
            std::snprintf(text, sizeof(text), "%s: %.2f ms periods%s. About %.0f ms from a note to the device.",
                          out.device[0] ? out.device : "Default device", out.periodFrames * 1000.0 / std::max(1u, mixer.sampleRate()),
                          out.exclusive ? " (exclusive mode)" : out.lowLatency ? " (low-latency mode)" : "", mixer.outputPathLatencyMs());
            hint(text);
            if (!out.lowLatency)
                hint("This device's driver offers no shorter periods. Built-in audio on most PCs does.");
        }
        else
            hint("Output through raylib's audio device.");
        std::snprintf(text, sizeof(text), "SPU2 at %u Hz: 2 x 24 voices, effects and mixing as on the console.", mixer.sampleRate());
        hint(text);
        return changed;
    }

    // ---- Controls ------------------------------------------------------------------------------
    struct SetupStep
    {
        const char *prompt;
        const char *sdl;  // SDL mapping field
        bool stick;       // an axis: "+aN" -> "aN", "-aN" -> "aN~"
    };
    const SetupStep kSetupSteps[] = {
        {"Press the D-pad UP", "dpup", false},
        {"Press the D-pad DOWN", "dpdown", false},
        {"Press the D-pad LEFT", "dpleft", false},
        {"Press the D-pad RIGHT", "dpright", false},
        {"Press CROSS (the bottom face button)", "a", false},
        {"Press CIRCLE (the right face button)", "b", false},
        {"Press SQUARE (the left face button)", "x", false},
        {"Press TRIANGLE (the top face button)", "y", false},
        {"Press L1", "leftshoulder", false},
        {"Press R1", "rightshoulder", false},
        {"Press L2", "lefttrigger", false},
        {"Press R2", "righttrigger", false},
        {"Press SELECT", "back", false},
        {"Press START", "start", false},
        {"Press L3 (click the left stick)", "leftstick", false},
        {"Press R3 (click the right stick)", "rightstick", false},
        {"Push the LEFT stick to the RIGHT", "leftx", true},
        {"Push the LEFT stick DOWN", "lefty", true},
        {"Push the RIGHT stick to the RIGHT", "rightx", true},
        {"Push the RIGHT stick DOWN", "righty", true},
        {"Press the HOME / GUIDE button (opens this menu) - or Skip", "guide", false},
    };
    constexpr int kSetupStepCount = static_cast<int>(sizeof(kSetupSteps) / sizeof(kSetupSteps[0]));

    struct Setup
    {
        bool active = false;
        std::string guid, name;
        int step = 0;
        std::vector<std::string> bindings; // per step, "" = skipped
    };
    Setup g_setup;

    std::string buildMapping(const Setup &s)
    {
        std::string name = s.name;
        std::replace(name.begin(), name.end(), ',', ' ');
        std::string mapping = s.guid + "," + name + ",";
        for (int i = 0; i < kSetupStepCount; ++i)
        {
            std::string b = s.bindings[static_cast<size_t>(i)];
            if (b.empty())
                continue;
            if (kSetupSteps[i].stick && (b[0] == '+' || b[0] == '-'))
                b = b.substr(1) + (b[0] == '-' ? "~" : "");
            mapping += std::string(kSetupSteps[i].sdl) + ":" + b + ",";
        }
        return mapping + "platform:Windows,";
    }

    bool drawControls(HostSettings &hs)
    {
        bool changed = false;
        if (g_setup.active)
        {
            heading("Controller setup");
            ImGui::Text("%s", g_setup.name.c_str());
            if (g_setup.step < kSetupStepCount)
            {
                const std::string got = ps2HostGamepadCaptureNext();
                if (!got.empty())
                {
                    g_setup.bindings[static_cast<size_t>(g_setup.step)] = got;
                    ++g_setup.step;
                }
            }
            if (g_setup.step < kSetupStepCount)
            {
                ImGui::Spacing();
                ImGui::PushFont(g_fonts.bold, 0.0f);
                ImGui::TextColored(kWarm, "%s", kSetupSteps[g_setup.step].prompt);
                ImGui::PopFont();
                ImGui::Text("Step %d of %d", g_setup.step + 1, kSetupStepCount);
                ImGui::Spacing();
                hint("Use the mouse or keyboard for these buttons while you set the controller up.");
                if (ImGui::Button("Skip"))
                    ++g_setup.step;
                ImGui::SameLine();
                if (g_setup.step > 0 && ImGui::Button("Back"))
                    --g_setup.step;
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                {
                    ps2HostGamepadCaptureEnd(std::string());
                    g_setup.active = false;
                }
            }
            else
            {
                ImGui::TextColored(kAccent, "All set.");
                const std::string mapping = buildMapping(g_setup);
                hint(mapping.c_str());
                if (ImGui::Button("Save and use it"))
                {
                    ps2HostGamepadCaptureEnd(mapping);
                    g_setup.active = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Start over"))
                {
                    g_setup.step = 0;
                    std::fill(g_setup.bindings.begin(), g_setup.bindings.end(), std::string());
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                {
                    ps2HostGamepadCaptureEnd(std::string());
                    g_setup.active = false;
                }
            }
            return false;
        }

        // ---- Players (session 28) ----
        heading("Players");
        const std::vector<HostJoystickInfo> devices = ps2HostGamepadDevices();
        for (int player = 0; player < kHostPadPlayers; ++player)
        {
            std::string who = ps2HostGamepadPlayerName(player);
            const bool keyboard = hs.keyboardAsController && hs.keyboardPlayer == player;
            if (keyboard)
                who += who.empty() ? "Keyboard" : " + keyboard";
            ImGui::Text("Player %d:", player + 1);
            ImGui::SameLine(110.0f * ImGui::GetFontSize() / 18.0f);
            if (who.empty())
                ImGui::TextDisabled("%s", player == 0 ? "no controller yet" : "-");
            else
                ImGui::TextColored(kAccent, "%s", who.c_str());
        }
        static const char *kTaps[] = {"Automatic - plugged in for a third player", "Always plugged in", "Never"};
        int tap = std::clamp(hs.multitap, 0, 2);
        if (ImGui::Combo("Multitap", &tap, kTaps, IM_ARRAYSIZE(kTaps)))
        {
            hs.multitap = tap;
            changed = true;
        }
        hint("Each player plays with their own controller. Controllers take the first free player as they connect; pick a "
             "player beside a controller below to swap. Three or four players need the PS2 multitap, as on the console - "
             "the game then starts four-player matches.");

        // ---- Controllers ----
        heading("Controllers");
        if (!ps2HostGamepadActive())
            ImGui::TextWrapped("Controllers are read through raylib (SDL did not start): one controller, no vibration.");
        static const char *kDrivers[] = {"Automatic (recommended)", "XInput", "DirectInput"};
        int driver = std::clamp(hs.padDriver, 0, 2);
        if (ImGui::Combo("Controller driver", &driver, kDrivers, IM_ARRAYSIZE(kDrivers)))
        {
            hs.padDriver = driver;
            ps2HostGamepadSetDriver(static_cast<HostPadDriver>(driver));
            changed = true;
        }
        hint(driver == 0   ? "PlayStation, Switch and most other pads through SDL's own drivers; Xbox pads through XInput and Raw Input."
             : driver == 1 ? "Xbox-style pads through XInput only (at most four; triggers separate). Other pads through DirectInput."
                           : "Every pad through DirectInput - for old adapters. Xbox triggers share one axis; PlayStation pads lose vibration.");
        if (devices.empty())
            hint("No controllers found. Connect one - it is picked up at once.");
        static const char *kSeats[] = {"No player", "Player 1", "Player 2", "Player 3", "Player 4"};
        for (size_t i = 0; i < devices.size(); ++i)
        {
            const HostJoystickInfo &d = devices[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::Bullet();
            ImGui::TextUnformatted(d.name.c_str());
            if (d.mapped)
            {
                ImGui::SameLine();
                int seat = d.player + 1;
                ImGui::SetNextItemWidth(130.0f * ImGui::GetFontSize() / 18.0f);
                if (ImGui::Combo("##seat", &seat, kSeats, IM_ARRAYSIZE(kSeats)))
                    ps2HostGamepadAssign(d.instanceId, seat - 1);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(d.generic ? "Set up" : "Remap"))
            {
                g_setup = Setup{};
                g_setup.active = true;
                g_setup.guid = d.guid;
                g_setup.name = d.name;
                g_setup.bindings.assign(kSetupStepCount, std::string());
                ps2HostGamepadCaptureBegin(d.guid);
            }
            if (d.generic)
            {
                ImGui::Indent();
                hint(d.inUse ? "Read with a generic layout - if its buttons are wrong, Set up teaches the game this controller."
                             : "Read with a generic layout: press a button on it to join, or Set up to teach the game its buttons.");
                ImGui::Unindent();
            }
            ImGui::PopID();
        }
        hint("Mappings you make are kept in controller_mappings.txt beside the settings.");
        {
            // Copy a seat change made here into the settings (the PadPoll thread applies it).
            const std::string order = ps2HostGamepadPadOrder();
            if (order != hs.padOrder && order.find_first_not_of(';') != std::string::npos)
            {
                hs.padOrder = order;
                changed = true;
            }
        }

        heading("Vibration");
        if (ImGui::Checkbox("Vibration", &hs.vibration))
            changed = true;
        if (hs.vibration)
        {
            static const char *kTimings[] = {"With the music (automatic)", "As soon as the game sends it", "Custom delay"};
            int timing = hs.rumbleDelayMs < 0 ? 0 : (hs.rumbleDelayMs == 0 ? 1 : 2);
            if (ImGui::Combo("Vibration timing", &timing, kTimings, IM_ARRAYSIZE(kTimings)))
            {
                hs.rumbleDelayMs = timing == 0 ? -1 : (timing == 1 ? 0 : std::max(1, hostRumbleDelayMs()));
                changed = true;
            }
            if (timing == 2)
            {
                int ms = std::clamp(hs.rumbleDelayMs, 1, 100);
                if (ImGui::SliderInt("Delay", &ms, 1, 100, "%d ms"))
                {
                    hs.rumbleDelayMs = ms;
                    changed = true;
                }
            }
            char text[220];
            std::snprintf(text, sizeof(text),
                          "Now %d ms after the game sets the motors. Automatic puts the buzz where a PS2 does beside the music: "
                          "the sound here takes longer to reach the speakers, and a PS2 sends motor changes at the next frame.",
                          hostRumbleDelayMs());
            hint(text);
        }

        // ---- Keyboard ----
        heading("Keyboard");
        if (ImGui::Checkbox("Keyboard also works as a controller", &hs.keyboardAsController))
            changed = true;
        if (!hs.keyboardAsController)
            hint("The keyboard is the PS2's USB keyboard: it types wherever the game accepts text.");
        else
        {
            static const char *kPlayers[] = {"Player 1", "Player 2", "Player 3", "Player 4"};
            int kp = std::clamp(hs.keyboardPlayer, 0, 3);
            if (ImGui::Combo("Keyboard plays as", &kp, kPlayers, IM_ARRAYSIZE(kPlayers)))
            {
                hs.keyboardPlayer = kp;
                changed = true;
            }
            hint("Click a key to change it, then press the new key (Delete clears it). It types while the game's on-screen "
                 "keyboard is open; F3 switches by hand.");
            static const char *kLabels[HostSettings::kKeyBindButtons] = {
                "Up", "Down", "Left", "Right", "Cross", "Circle", "Square", "Triangle",
                "L1", "R1", "L2", "R2", "L3", "R3", "Start", "Select"};
            const float scale = ImGui::GetFontSize() / 18.0f;
            if (ImGui::BeginTable("##keys", 6, ImGuiTableFlags_SizingFixedFit))
            {
                for (int b = 0; b < HostSettings::kKeyBindButtons; ++b)
                {
                    if (b % 2 == 0)
                        ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(kLabels[b]);
                    for (int k = 0; k < 2; ++k)
                    {
                        ImGui::TableNextColumn();
                        ImGui::PushID(b * 2 + k);
                        const bool capturing = g_keyCapture == b * 2 + k;
                        std::string label = capturing ? std::string("press a key...") : ps2KeyName(hs.keyBindings[b][k]);
                        if (label.empty())
                            label = "-";
                        if (capturing)
                            ImGui::PushStyleColor(ImGuiCol_Button, kAccentDim);
                        if (ImGui::Button((label + "##key").c_str(), ImVec2(120.0f * scale, 0.0f)))
                            g_keyCapture = capturing ? -1 : b * 2 + k;
                        if (capturing)
                            ImGui::PopStyleColor();
                        ImGui::PopID();
                    }
                }
                ImGui::EndTable();
            }
            if (g_keyCapture >= 0)
            {
                // Any key but the menu's own (F1/F2/F12, F3 switches typing); Delete or Backspace clears.
                for (int key = 1; key < 512; ++key)
                {
                    if (!IsKeyPressed(key) || key == KEY_F1 || key == KEY_F2 || key == KEY_F3 || key == KEY_F12)
                        continue;
                    int &slot = hs.keyBindings[g_keyCapture / 2][g_keyCapture % 2];
                    slot = (key == KEY_DELETE || key == KEY_BACKSPACE) ? 0 : key;
                    if (slot != 0) // one key, one button
                        for (auto &keys : hs.keyBindings)
                            for (int &other : keys)
                                if (&other != &slot && other == slot)
                                    other = 0;
                    g_keyCapture = -1;
                    g_keyCaptureEnded = true;
                    changed = true;
                    break;
                }
                if (g_keyCapture >= 0 && ImGui::Button("Cancel"))
                    g_keyCapture = -1;
            }
            else if (ImGui::Button("Default keys"))
            {
                hostDefaultKeyBindings(hs.keyBindings);
                changed = true;
            }
        }

        heading("Shortcuts");
        hint("F1 or the controller's Home / Guide button: this menu.  Escape: quit (asks first).  Alt+Enter: fullscreen.  "
             "F11: save a bug snapshot (picture + GS dump, in the snapshots folder).  F12: the runtime debugger.");
        return changed;
    }

    // ---- Game ----------------------------------------------------------------------------------
    bool drawGame(HostSettings &hs)
    {
        bool changed = false;
        heading("Start-up");
        if (ImGui::Checkbox("Start at the launcher", &hs.launcher))
            changed = true;
        hint("The game starts behind the launcher and waits at its title screen, music low, until you choose Play. "
             "Off: no launcher - the game starts in view, as on the console.");
        if (ImGui::Checkbox("Skip the intro", &hs.skipIntroMovie))
            changed = true;
        hint("Straight to the title screen: no Sony and Harmonix logos, no intro movie. The first start plays them "
             "once, as the console did, and then turns this on. Off: every start plays them (START skips the movie).");

        heading("Game disc");
        if (ps2disc::Disc *disc = ps2disc::current())
        {
            char text[512];
            std::snprintf(text, sizeof(text), disc->kind() == ps2disc::Disc::Kind::Drive ? "Playing from the disc in drive %s" : "Playing from %s",
                          disc->description().c_str());
            hint(text);
            if (!hs.discSource.empty())
            {
                if (ImGui::Button("Choose a different disc next time"))
                {
                    hs.discSource.clear();
                    changed = true;
                }
            }
            else
                hint("The disc choices appear the next time the game starts.");
        }
        else
            hint("Developer layout: the extracted disc folder.");

        if (ps2disc::current() != nullptr)
        {
            heading("Saves");
            static bool s_confirmImport = false;
            if (ImGui::Button("Open the saves folder"))
                ps2disc::openInExplorer(ps2disc::memoryCardDirectory());
            ImGui::SameLine();
            if (!s_confirmImport)
            {
                if (ImGui::Button("Import saves from a PS2 or PCSX2..."))
                    s_confirmImport = true;
            }
            else
            {
                ImGui::NewLine();
                ImGui::TextWrapped("The game restarts to import saves; progress the game has not saved is lost.");
                if (ImGui::Button("Restart and import"))
                {
                    if (ps2disc::relaunch("--import-saves"))
                    {
                        std::fprintf(stderr, "[saves] restarting to import saves\n");
                        capture::finish();
                        std::fflush(nullptr);
                        std::_Exit(0);
                    }
                    s_confirmImport = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                    s_confirmImport = false;
            }
        }

        heading("Online");
        {
            static char s_dns[64] = {};
            static bool s_loaded = false;
            if (!s_loaded)
            {
                std::snprintf(s_dns, sizeof(s_dns), "%s", hs.onlineDns.c_str());
                s_loaded = true;
            }
            if (ImGui::InputText("DNS server", s_dns, sizeof(s_dns)) && ImGui::IsItemDeactivatedAfterEdit() == false)
            {
            }
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                hs.onlineDns = s_dns;
                hostSettingsApplyNetwork();
                changed = true;
            }
            hint("PS Rewired: 67.222.156.250 (empty = your PC's own). The game keeps running while this menu is open, so an online "
                 "match goes on.");
        }
        return changed;
    }

    // ---- Cheats --------------------------------------------------------------------------------
    void drawCheats()
    {
        heading("Cheats");
        const std::vector<Ps2Cheat> &cheats = ps2CheatList();
        if (cheats.empty())
        {
            hint("No cheats are known for this game.");
            return;
        }
        hint("The game's own cheats (the button codes also work, as on the console). They are not kept: every start begins "
             "with them off. Unlike the codes, these do not stop the game saving. Gameplay cheats are off-limits in an online match.");
        for (size_t i = 0; i < cheats.size(); ++i)
        {
            const Ps2Cheat &c = cheats[i];
            const int state = ps2CheatState(i);
            ImGui::PushID(static_cast<int>(i));
            ImGui::BeginDisabled(state < 0);
            if (c.action)
            {
                if (state > 0)
                {
                    ImGui::BeginDisabled();
                    ImGui::Button((c.name + " - done").c_str());
                    ImGui::EndDisabled();
                }
                else if (ImGui::Button(c.name.c_str()))
                    ps2CheatActivate(i);
            }
            else if (c.states > 2)
            {
                char label[96];
                std::snprintf(label, sizeof(label), "%s: %d of %d", c.name.c_str(), std::max(0, state) + 1, c.states);
                if (ImGui::Button(label))
                    ps2CheatActivate(i);
            }
            else
            {
                bool on = state > 0;
                if (ImGui::Checkbox(c.name.c_str(), &on))
                    ps2CheatActivate(i);
            }
            ImGui::EndDisabled();
            if (state < 0)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("(%s)", ps2CheatUnavailableReason(i));
            }
            ImGui::Indent();
            hint((c.description + "  Code: " + c.code).c_str());
            ImGui::Unindent();
            ImGui::PopID();
        }
    }

    // ---- About ---------------------------------------------------------------------------------
    void drawAbout()
    {
        heading("Project Amp");
        ImGui::TextWrapped("Amplitude (SCUS-97258) for PlayStation 2, statically recompiled for PC.");
        hint("Amplitude is Harmonix's and Sony's; you play it from your own disc or disc image. The recompiler and runtime are "
             "PS2Recomp (GPL-3.0); THIRD_PARTY_NOTICES.txt and the licenses folder beside the program list everything else.");
        heading("Shortcuts");
        hint("F1 / Home: this menu.  Escape: quit.  Alt+Enter: fullscreen.  F3: keyboard typing / controller (when the keyboard "
             "is a controller).  F11: bug snapshot.  F12: the runtime debugger.");
    }
}

bool ps2HostMenuUpdate()
{
    loadFonts();
    {
        // Session 28: the key that ended a rebind stays out of navigation until it is released.
        static int s_endedFrames = 0;
        if (g_keyCaptureEnded && ++s_endedFrames > 1)
        {
            bool anyDown = false;
            for (int key = 1; key < 512 && !anyDown; ++key)
                anyDown = IsKeyDown(key);
            if (!anyDown)
            {
                g_keyCaptureEnded = false;
                s_endedFrames = 0;
            }
        }
    }
    ps2HostMenuSetAvailable(true);
    ImGuiIO &io = ImGui::GetIO();
    {
        // PS2X_MENU_OPEN=<1..6> (tests, screenshots): open at start on that tab.
        static bool s_first = true;
        if (s_first)
        {
            s_first = false;
            if (const char *value = std::getenv("PS2X_MENU_OPEN"); value != nullptr && *value != 0)
            {
                g_open = true;
                g_justOpened = true;
                const int tab = std::atoi(value);
                if (tab >= 1 && tab <= kTabCount)
                    g_selectTab = tab - 1;
            }
        }
    }

    // The launcher: read once whether it is up, then watch for the title screen.
    if (!g_launcher.checked)
    {
        g_launcher.checked = true;
        g_launcher.on = ps2LauncherActive();
        g_launcher.visibleIntro = g_launcher.on && !ps2LauncherBootHidden();
        g_launcher.startedAt = GetTime();
        if (const char *value = std::getenv("PS2X_LAUNCHER_PLAY_AT"); value != nullptr && *value != 0)
            g_launcher.autoPlayAt = std::atof(value);
    }
    if (g_launcher.on)
    {
        const double now = GetTime();
        if (g_launcher.readyAt < 0.0)
        {
            // The hidden boot's fast start (session 24) gets to the title in ~2-3 s; if it has not
            // after 20, something else holds the game (a memory card message?) - back to real time.
            if (ps2EeTurbo() && now - g_launcher.startedAt > 20.0)
            {
                ps2EeSetTurbo(false);
                std::fprintf(stderr, "[launcher] no title screen after 20 s - the game back at real speed\n");
            }
            if (ps2LauncherTitleReached())
                g_launcher.readyAt = now;
            else if (!g_launcher.visibleIntro && now - g_launcher.startedAt > kTitleWaitS)
            {
                g_launcher.readyAt = now;
                std::fprintf(stderr, "[launcher] no title screen after %.0f s - showing the game as it is\n", kTitleWaitS);
            }
        }
        if (g_launcher.autoPlayAt >= 0.0 && now - g_launcher.startedAt >= g_launcher.autoPlayAt)
        {
            g_launcher.autoPlayAt = -1.0;
            g_launcher.playPending = true;
        }
        if (g_launcher.playPending && g_launcher.readyAt >= 0.0 && !g_open && !g_quitOpen)
            launcherPlay();
    }

    // The close button / Alt+F4 (the run loop turned it into a request).
    if (ps2HostMenuTakeQuitRequest() && !g_quitOpen)
    {
        g_quitOpen = true;
        g_quitJustOpened = true;
        g_nav.blockHeld();
    }

    if (IsKeyPressed(KEY_F1) || IsKeyPressed(KEY_F2) || g_nav.guidePressed())
    {
        if (g_open)
            closeMenu();
        else if (!g_quitOpen)
        {
            g_open = true;
            g_justOpened = true;
            g_nav.blockHeld();
        }
    }
    // Escape with nothing open: quit? Not while the game's on-screen keyboard has it (a real Esc for
    // the game) or when the keyboard is a controller and Esc one of its keys (Circle by default).
    if (!g_open && !g_quitOpen && IsKeyPressed(KEY_ESCAPE) && !ps2GameTextEntryActive() && !ps2KeyboardKeyIsPadButton(KEY_ESCAPE))
    {
        g_quitOpen = true;
        g_quitJustOpened = true;
        g_nav.blockHeld();
    }

    // An intro playing in view has no launcher over it yet (session 24): the game has the controller.
    const bool launcherUp = g_launcher.on && (!g_launcher.visibleIntro || g_launcher.readyAt >= 0.0 || ps2LauncherTitleReached());
    const bool showing = g_open || g_quitOpen || launcherUp;
    // L1 / R1 switch tabs; the rest drives ImGui.
    const uint16_t pressed = g_nav.feed(io, showing);
    if (launcherUp && !g_open && !g_quitOpen && (pressed & 0x0008u)) // START on the launcher: Play
        g_launcher.playPending = true;
    if (g_open && !g_setup.active)
    {
        if (pressed & 0x0400u) // L1
            g_selectTab = (g_tab + kTabCount - 1) % kTabCount;
        if (pressed & 0x0800u) // R1
            g_selectTab = (g_tab + 1) % kTabCount;
    }
    if (showing)
    {
        // Keyboard + SDL-fed navigation; never raylib's own pad reading (ps2_disc_setup.cpp #194).
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        // Session 28: a key being rebound is not navigation.
        if (g_keyCapture >= 0 || g_keyCaptureEnded)
            io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;
        io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    }

    // After closing: the game gets input again once every button and Enter/Space/Escape are up.
    if (!showing && g_releaseWait)
    {
        const HostPadSnapshot pad = ps2HostGamepadSnapshot();
        const bool padHeld = pad.connected && pad.buttons != 0u;
        const bool keyHeld = IsKeyDown(KEY_ENTER) || IsKeyDown(KEY_SPACE) || IsKeyDown(KEY_ESCAPE) || IsKeyDown(KEY_F1);
        if (!padHeld && !keyHeld)
            g_releaseWait = false;
    }
    ps2HostMenuSetBlocking(showing || g_releaseWait);
    return showing;
}

void ps2HostMenuDraw()
{
    ImGuiIO &io = ImGui::GetIO();
    const ImVec2 display = io.DisplaySize;
    const float ui = std::clamp(display.y / 720.0f, 0.75f, 3.0f);
    const ImGuiStyle &style = ImGui::GetStyle();
    const float fontScale = std::max(0.01f, style.FontScaleMain * style.FontScaleDpi * io.FontGlobalScale);
    const float text = ui / fontScale;
    HostSettings &hs = hostSettings();
    bool changed = false;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * ui);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * ui);
    ImGui::PushStyleVar(ImGuiStyleVar_TabRounding, 5.0f * ui);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * ui, 6.0f * ui));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * ui, 8.0f * ui));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f * ui, 18.0f * ui));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.06f, 0.10f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.06f, 0.07f, 0.12f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.30f, 0.78f, 1.00f, 0.35f));
    ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(0.10f, 0.14f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TabHovered, kAccentDim);
    ImGui::PushStyleColor(ImGuiCol_TabSelected, ImVec4(0.18f, 0.44f, 0.64f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.20f, 0.34f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.33f, 0.55f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.42f, 0.70f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.10f, 0.13f, 0.20f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, kAccent);
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, kAccent);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, kWarm);
    constexpr int kColors = 13;
    constexpr int kVars = 6;
    if (g_fonts.regular != nullptr)
        ImGui::PushFont(g_fonts.regular, 18.0f * text);

    if (g_launcher.on && (!g_launcher.visibleIntro || g_launcher.readyAt >= 0.0))
        drawLauncher(display, ui, text);

    if (g_open)
    {
        // The game shows through, dimmed.
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 110));
        const ImVec2 size(std::min(display.x - 32.0f, 820.0f * ui), std::min(display.y - 32.0f, 600.0f * ui));
        ImGui::SetNextWindowPos(ImVec2((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f));
        ImGui::SetNextWindowSize(size);
        if (g_justOpened)
            ImGui::SetNextWindowFocus();
        ImGui::Begin("##project-amp-menu", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoResize);
        if (g_fonts.bold != nullptr)
            ImGui::PushFont(g_fonts.bold, 30.0f * text);
        ImGui::TextColored(kWarm, "PROJECT AMP");
        if (g_fonts.bold != nullptr)
            ImGui::PopFont();
        ImGui::SameLine();
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 260.0f * ui);
        ImGui::AlignTextToFramePadding();
        hint("L1 / R1: tabs    Circle / Esc: close");

        if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTooltip))
        {
            for (int t = 0; t < kTabCount; ++t)
            {
                const ImGuiTabItemFlags flags = (g_selectTab == t) ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(kTabNames[t], nullptr, flags))
                {
                    g_tab = t;
                    const float footer = ImGui::GetFrameHeightWithSpacing() + 12.0f * ui;
                    ImGui::BeginChild("##page", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
                    ImGui::PushItemWidth(std::min(360.0f * ui, ImGui::GetContentRegionAvail().x * 0.6f));
                    switch (t)
                    {
                    case kVideo: changed |= drawVideo(hs); break;
                    case kAudio: changed |= drawAudio(hs); break;
                    case kControls: changed |= drawControls(hs); break;
                    case kGame: changed |= drawGame(hs); break;
                    case kCheats: drawCheats(); break;
                    default: drawAbout(); break;
                    }
                    ImGui::PopItemWidth();
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }
        g_selectTab = -1;
        ImGui::Separator();
        if (ImGui::Button(g_launcher.on ? "Back" : "Back to the game"))
            closeMenu();
        if (g_justOpened)
        {
            ImGui::SetItemDefaultFocus();
            g_justOpened = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Quit Project Amp"))
        {
            g_quitOpen = true;
            g_quitJustOpened = true;
        }
        if (closeRequestedByKey() && !g_quitOpen && !g_setup.active && g_keyCapture < 0 && !g_keyCaptureEnded)
            closeMenu();
        ImGui::End();
    }

    if (g_quitOpen)
    {
        if (g_quitJustOpened)
        {
            ImGui::OpenPopup("Quit Project Amp?");
        }
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("Quit Project Amp?", nullptr,
                                   ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove))
        {
            ImGui::TextUnformatted("Quit the game? An online match or anything not saved ends here.");
            ImGui::Spacing();
            if (ImGui::Button("Keep playing"))
            {
                g_quitOpen = false;
                if (!g_open)
                    g_releaseWait = true;
                ImGui::CloseCurrentPopup();
            }
            if (g_quitJustOpened)
            {
                ImGui::SetItemDefaultFocus();
                g_quitJustOpened = false;
            }
            ImGui::SameLine();
            if (ImGui::Button("Quit"))
            {
                ps2HostMenuConfirmQuit();
                ImGui::CloseCurrentPopup();
            }
            if (g_quitOpen && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            {
                g_quitOpen = false;
                if (!g_open)
                    g_releaseWait = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        else if (!g_quitJustOpened)
            g_quitOpen = false;
    }

    if (g_fonts.regular != nullptr)
        ImGui::PopFont();
    ImGui::PopStyleColor(kColors);
    ImGui::PopStyleVar(kVars);
    if (changed)
        hostSettingsSave();
}
