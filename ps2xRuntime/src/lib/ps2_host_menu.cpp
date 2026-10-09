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
#include "imgui_internal.h" // SetFocusID: the controller lands on a page's first setting
#include "raylib.h"

#include <thread>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

// The window's mouse pointer (raylib's ShowCursor clashes with user32's at link time - LNK4088).
extern "C"
{
    struct GLFWwindow;
    GLFWwindow *glfwGetCurrentContext(void);
    void glfwSetInputMode(GLFWwindow *window, int mode, int value);
}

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
        centeredText("Cross / Enter: select      SELECT / Home / F1: settings      Esc: quit",
                     ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::PopFont();
        ImGui::End();
        ImGui::PopStyleVar();
        g_launcher.firstFrame = false;
    }

    // ---- rows (session 35) ----------------------------------------------------------------------
    // The user: "the menu options are getting a bit overwhelming ... an easy to use, easy to look at
    // basic menu, and then ... an advanced tab with more options". Each setting is one row - its name
    // on the left, its control on the right - and what it does is shown once, under the page, for the
    // row the controller or the mouse is on (not as text under every setting). On a focused row the
    // d-pad's Left / Right step the value; Cross opens a list or flips a switch.
    std::string g_helpHover, g_helpFocus, g_helpShown;
    // When the menu opens, or L1 / R1 switch tabs, the page's first setting takes the controller's
    // focus - one frame later, after the window's own default focus (the Back button) has settled.
    int g_focusTab = -1;
    int g_focusPending = 0; // 2 = next frame, 1 = this frame

    void focusFirstRowSoon(int tab)
    {
        g_focusTab = tab;
        g_focusPending = 2;
    }

    // After a row's control: the first one drawn takes the focus when it is due.
    void claimFocus()
    {
        if (g_focusPending != 1 || g_focusTab != g_tab)
            return;
        g_focusPending = 0;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        GImGui->NavHighlightItemUnderNav = true;
    }

    void claimFocusIfFirst()
    {
        claimFocus();
    }

    void describe(const std::string &text)
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            g_helpHover = text;
        else if (ImGui::IsItemFocused())
            g_helpFocus = text;
    }

    bool beginRows(const char *id)
    {
        if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp))
            return false;
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 0.42f);
        ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.58f);
        return true;
    }

    void rowName(const char *name)
    {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(name);
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-FLT_MIN);
    }

    // Left / Right on the focused row (not while a slider is being dragged): the previous / next value.
    bool stepByArrows(int &value, int lo, int hi, int step = 1)
    {
        if (!ImGui::IsItemFocused() || ImGui::IsItemActive())
            return false;
        int v = value;
        if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
            v -= step;
        if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
            v += step;
        v = std::clamp(v, lo, hi);
        if (v == value)
            return false;
        value = v;
        return true;
    }

    bool rowChoice(const char *name, int &index, const char *const *items, int count, const std::string &help)
    {
        rowName(name);
        ImGui::PushID(name);
        bool changed = ImGui::Combo("##value", &index, items, count);
        claimFocus();
        changed |= stepByArrows(index, 0, count - 1);
        describe(help);
        ImGui::PopID();
        return changed;
    }

    bool rowToggle(const char *name, bool &value, const std::string &help)
    {
        rowName(name);
        ImGui::PushID(name);
        bool changed = ImGui::Checkbox(value ? "On###value" : "Off###value", &value);
        claimFocus();
        int v = value ? 1 : 0;
        if (stepByArrows(v, 0, 1))
        {
            value = v != 0;
            changed = true;
        }
        describe(help);
        ImGui::PopID();
        return changed;
    }

    bool rowSlider(const char *name, int &value, int lo, int hi, const char *format, int step, const std::string &help)
    {
        rowName(name);
        ImGui::PushID(name);
        bool changed = ImGui::SliderInt("##value", &value, lo, hi, format);
        claimFocus();
        changed |= stepByArrows(value, lo, hi, step);
        describe(help);
        ImGui::PopID();
        return changed;
    }

    bool rowButton(const char *name, const char *button, const std::string &help)
    {
        rowName(name);
        ImGui::PushID(name);
        ImGui::PushID(button);
        const bool pressed = ImGui::Button(button);
        claimFocus();
        describe(help);
        ImGui::PopID();
        ImGui::PopID();
        return pressed;
    }

    // A line of information in the value column (dim, or in `color`).
    void rowText(const char *name, const std::string &text, const ImVec4 *color = nullptr)
    {
        rowName(name);
        ImGui::PushStyleColor(ImGuiCol_Text, color != nullptr ? *color : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
    }

    // The A/V sync in one line (the Audio tab and Advanced).
    std::string syncSummary(const HostSettings &hs)
    {
        if (!hs.avSync)
            return "Off: the picture and the sound each as soon as they can.";
        const HostAvSync av = hostAvSync();
        if (!av.known)
            return hs.vsync ? "Measuring..." : "Needs VSync on (Video > Advanced) to measure the picture.";
        char text[200];
        const double held = ps2wasapi::extraDelayMs();
        if (av.pictureDelayFrames > 0)
            std::snprintf(text, sizeof(text), "In step: the picture waits %d frame%s (%.0f ms) for the sound%s.", av.pictureDelayFrames,
                          av.pictureDelayFrames == 1 ? "" : "s", av.pictureDelayMs, held >= 0.5 ? ", then the sound a little" : "");
        else if (held >= 0.5)
            std::snprintf(text, sizeof(text), "In step: the sound waits %.1f ms for the picture.", held);
        else
            std::snprintf(text, sizeof(text), "In step: notes play %.1f ms early to meet the picture.", ps2SynthCompensationMs());
        return text;
    }

    bool drawVideoAdvanced(HostSettings &hs);
    bool drawAudioAdvanced(HostSettings &hs);
    bool drawControlsAdvanced(HostSettings &hs);
    bool drawGameAdvanced(HostSettings &hs);

    // ---- Video ---------------------------------------------------------------------------------
    bool drawVideo(HostSettings &hs)
    {
        bool changed = false;
        if (beginRows("##video"))
        {
            static const char *kModes[] = {"Windowed", "Fullscreen (borderless)", "Fullscreen (exclusive)"};
            int mode = static_cast<int>(hs.windowMode);
            if (rowChoice("Display mode", mode, kModes, IM_ARRAYSIZE(kModes),
                          "Windowed, or the whole screen. Borderless switches at once and lets other windows on top; exclusive "
                          "gives the game the screen to itself - the shortest delay to the screen. Alt+Enter also switches."))
            {
                hs.windowMode = static_cast<HostSettings::WindowMode>(mode);
                changed = true;
            }

            static const char *kScales[] = {"Match window",       "1x native (640x448)", "2x (1280x896)",
                                            "3x (1920x1344)",     "4x (2560x1792)",      "5x (3200x2240) - 4K",
                                            "6x (3840x2688)",     "7x (4480x3136)",      "8x (5120x3584)"};
            int scale = std::clamp(hs.internalScale, 0, 8);
            char help[320];
            std::snprintf(help, sizeof(help),
                          "How sharp the picture is: the PS2's 640x448, times this. Match window picks it from the window's "
                          "size (now %ux). Higher costs graphics power - lower it if the game stutters.",
                          GSGpuBackendScale());
            if (rowChoice("Resolution", scale, kScales, IM_ARRAYSIZE(kScales), help))
            {
                hs.internalScale = scale;
                changed = true;
            }

            static const char *kAspects[] = {"4:3 (original)", "16:9 widescreen - wider view", "16:9 stretched",
                                             "Fill screen - wider view", "Fill screen - stretched"};
            using A = HostSettings::Aspect;
            int choice = 0;
            if (hs.aspect == A::Widescreen)
                choice = hs.widescreenCamera ? 1 : 2;
            else if (hs.aspect == A::Stretch)
                choice = hs.widescreenCamera ? 3 : 4;
            if (rowChoice("Aspect ratio", choice, kAspects, IM_ARRAYSIZE(kAspects),
                          "4:3 is the picture as a TV showed it. Fill screen fits any monitor shape - ultrawide, 16:10, a window "
                          "dragged wide. 'Wider view': the 3D shows more at the sides while menus and the HUD keep their shape. "
                          "'Stretched': the 4:3 picture is stretched to fit."))
            {
                static const A kAspectOf[] = {A::Standard, A::Widescreen, A::Widescreen, A::Stretch, A::Stretch};
                hs.aspect = kAspectOf[choice];
                hs.widescreenCamera = choice == 1 || choice == 3;
                changed = true;
            }
            ImGui::EndTable();
        }

        // Session 28: a two-GPU PC that picked the slow one.
        const std::string warning = perfreport::gpuWarning();
        if (!warning.empty())
        {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kWarm);
            ImGui::TextWrapped("%s", warning.c_str());
            ImGui::PopStyleColor();
        }
        changed |= drawVideoAdvanced(hs);
        return changed;
    }

    // ---- Audio ---------------------------------------------------------------------------------
    bool drawAudio(HostSettings &hs)
    {
        bool changed = false;
        if (beginRows("##audio"))
        {
            int volume = std::clamp(hs.volume, 0, 100);
            char help[200];
            if (volume > 0)
                std::snprintf(help, sizeof(help), "%.1f dB. The PS2's own mix is untouched; this turns its output down, like a TV.",
                              40.0 * std::log10(volume / 100.0));
            else
                std::snprintf(help, sizeof(help), "Silent. The PS2's own mix is untouched; this turns its output down, like a TV.");
            if (rowSlider("Volume", volume, 0, 100, "%d%%", 5, help))
            {
                hs.volume = volume;
                changed = true;
            }
            if (rowToggle("Mute in the background", hs.muteUnfocused, "Silent while another window is in front of the game."))
                changed = true;

            // Session 35 (user: "an automatic sync option ... the audio and video should hit at the same time").
            static const char *kSync[] = {"Automatic (recommended)", "Off"};
            int sync = hs.avSync ? 0 : 1;
            if (rowChoice("Audio / video sync", sync, kSync, IM_ARRAYSIZE(kSync),
                          "Automatic: the PC measures how long the picture takes to reach the screen and the sound to reach the "
                          "speakers, and the faster one waits for the other - a note's sound and its picture land together. Off: "
                          "each as soon as it can. A TV's or Bluetooth headphones' own delay: Sync fine-tune, under Advanced."))
            {
                hs.avSync = sync == 0;
                changed = true;
            }
            rowText("", syncSummary(hs));
            ImGui::EndTable();
        }
        changed |= drawAudioAdvanced(hs);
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

        const std::vector<HostJoystickInfo> devices = ps2HostGamepadDevices();
        if (beginRows("##players"))
        {
            for (int player = 0; player < kHostPadPlayers; ++player)
            {
                std::string who = ps2HostGamepadPlayerName(player);
                if (hs.keyboardAsController && hs.keyboardPlayer == player)
                    who += who.empty() ? "Keyboard" : " + keyboard";
                char name[16];
                std::snprintf(name, sizeof(name), "Player %d", player + 1);
                rowName(name);
                if (who.empty())
                    ImGui::TextDisabled("%s", player == 0 ? "no controller yet" : "-");
                else
                    ImGui::TextColored(kAccent, "%s", who.c_str());
            }
            ImGui::EndTable();
        }

        heading("Controllers");
        if (!ps2HostGamepadActive())
            hint("Controllers are read through raylib (SDL did not start): one controller, no vibration.");
        if (devices.empty())
            hint("No controllers found. Connect one - it is picked up at once.");
        else if (beginRows("##pads"))
        {
            static const char *kSeats[] = {"No player", "Player 1", "Player 2", "Player 3", "Player 4"};
            for (size_t i = 0; i < devices.size(); ++i)
            {
                const HostJoystickInfo &d = devices[i];
                ImGui::PushID(static_cast<int>(i));
                rowName(d.name.c_str());
                const char *button = d.generic ? "Set up" : "Remap";
                const float buttonW = ImGui::CalcTextSize(button).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                if (d.mapped)
                {
                    int seat = d.player + 1;
                    ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - buttonW - ImGui::GetStyle().ItemSpacing.x));
                    const bool picked = ImGui::Combo("##seat", &seat, kSeats, IM_ARRAYSIZE(kSeats));
                    claimFocus();
                    if (picked || stepByArrows(seat, 0, 4))
                        ps2HostGamepadAssign(d.instanceId, seat - 1);
                    describe("The player this controller plays as. Picking a player another controller has swaps the two. Three or "
                             "four players need the multitap (under Advanced), as on the console.");
                    ImGui::SameLine();
                }
                else if (d.generic && !d.inUse)
                {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("press a button to join");
                    ImGui::SameLine();
                }
                if (ImGui::Button(button))
                {
                    g_setup = Setup{};
                    g_setup.active = true;
                    g_setup.guid = d.guid;
                    g_setup.name = d.name;
                    g_setup.bindings.assign(kSetupStepCount, std::string());
                    ps2HostGamepadCaptureBegin(d.guid);
                }
                describe(d.generic ? "Read with a generic layout - if its buttons are wrong, Set up teaches the game this controller, "
                                     "one button at a time. Mappings are kept in controller_mappings.txt beside the settings."
                                   : "Teach the game this controller's buttons again, one button at a time.");
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        {
            // Copy a seat change made here into the settings (the PadPoll thread applies it).
            const std::string order = ps2HostGamepadPadOrder();
            if (order != hs.padOrder && order.find_first_not_of(';') != std::string::npos)
            {
                hs.padOrder = order;
                changed = true;
            }
        }

        ImGui::Spacing();
        if (beginRows("##controls"))
        {
            if (rowToggle("Vibration", hs.vibration, "The game's rumble on the controller."))
                changed = true;
            if (rowToggle("Keyboard plays too", hs.keyboardAsController,
                          "On: the keyboard is a controller as well (its keys: under Advanced) and types only while the game's "
                          "on-screen keyboard is open (F3 switches by hand). Off: it is the PS2's USB keyboard and types wherever "
                          "the game takes text."))
                changed = true;
            ImGui::EndTable();
        }
        ImGui::Spacing();
        hint(hs.selectOpensMenu ? "Hold SELECT (or press Home / Guide, or F1) for this menu."
                                : "Home / Guide or F1: this menu.");
        changed |= drawControlsAdvanced(hs);
        return changed;
    }

    // ---- Game ----------------------------------------------------------------------------------
    bool drawGame(HostSettings &hs)
    {
        bool changed = false;
        if (!beginRows("##game"))
            return false;
        if (rowToggle("Start at the launcher", hs.launcher,
                      "The game starts behind the launcher and waits at its title screen, music low, until you choose Play. "
                      "Off: no launcher - the game starts in view, as on the console."))
            changed = true;
        if (rowToggle("Skip the intro", hs.skipIntroMovie,
                      "Straight to the title screen: no Sony and Harmonix logos, no intro movie. The first start plays them "
                      "once, as the console did, and then turns this on. Off: every start plays them (START skips the movie)."))
            changed = true;

        ps2disc::Disc *disc = ps2disc::current();
        if (disc != nullptr)
        {
            char text[512];
            std::snprintf(text, sizeof(text), disc->kind() == ps2disc::Disc::Kind::Drive ? "The disc in drive %s" : "%s",
                          disc->description().c_str());
            rowText("Game disc", text);
            if (!hs.discSource.empty())
            {
                if (rowButton("", "Choose a different disc next time", "The disc choices appear the next time the game starts."))
                {
                    hs.discSource.clear();
                    changed = true;
                }
            }
            else
                rowText("", "The disc choices appear the next time the game starts.");

            static bool s_confirmImport = false;
            if (rowButton("Saves", "Open the saves folder", "Your memory card (FreQs, unlocked songs, remixes) - back it up to keep your progress."))
                ps2disc::openInExplorer(ps2disc::memoryCardDirectory());
            if (!s_confirmImport)
            {
                if (rowButton("", "Import saves from a PS2 or PCSX2...",
                              "Copies Amplitude's saves from a PCSX2 memory card, a card dump, or saves copied off a console "
                              "(uLaunchELF, Action Replay MAX, CodeBreaker, SharkPort / X-Port, PS3). The game restarts for it."))
                    s_confirmImport = true;
            }
            else
            {
                rowText("", "The game restarts to import saves; progress the game has not saved is lost.", &kWarm);
                rowName("");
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
        else
            rowText("Game disc", "Developer layout: the extracted disc folder.");
        ImGui::EndTable();
        changed |= drawGameAdvanced(hs);
        return changed;
    }

    // Session 28: the keyboard's keys, two per PS2 button (Advanced, with "Keyboard plays too").
    bool drawKeyBindings(HostSettings &hs)
    {
        bool changed = false;
        ImGui::Spacing();
        hint("Keyboard keys - click one to change it, then press the new key (Delete clears it). The keyboard types while the "
             "game's on-screen keyboard is open; F3 switches by hand.");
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
        return changed;
    }

    // ---- Advanced sections (session 35) --------------------------------------------------------
    // The user: the rarer settings belong in their own tab - an "Advanced" section at the bottom of
    // Video, Audio, Controls and Game, folded until opened (the everyday rows stay uncluttered).
    bool advancedSection(const char *id)
    {
        ImGui::Spacing();
        ImGui::PushID(id);
        const bool open = ImGui::CollapsingHeader("Advanced");
        claimFocusIfFirst();
        describe("More settings for this tab - Cross (or a click) opens or closes them.");
        ImGui::PopID();
        return open;
    }

    bool drawVideoAdvanced(HostSettings &hs)
    {
        bool changed = false;
        char text[400];
        if (advancedSection("##video") && beginRows("##adv-video"))
        {
            // Session 34/35: the game's frame rate - the display's (the default), or the PS2's own.
            static const char *kRates[] = {"Match the display (recommended)", "PS2 - 59.94 Hz"};
            int rate = std::clamp(hs.frameRate, 0, 1);
            if (rowChoice("Frame rate", rate, kRates, IM_ARRAYSIZE(kRates),
                          "Match the display: the game runs at the display's own refresh when it is a multiple of ~60 Hz - every "
                          "frame shown exactly once, about 0.1% faster than a PS2 on a 60 Hz screen. PS2: the speed of a real "
                          "PlayStation 2 (NTSC, 59.94 frames a second); on a G-SYNC / FreeSync or 59.94 Hz display every frame "
                          "is shown evenly, on a 60 Hz one a frame shows twice about every 15 seconds."))
            {
                hs.frameRate = rate;
                changed = true;
            }
            if (rowToggle("VSync", hs.vsync,
                          "No tearing; with 'Match the display' the game also locks to the display's refresh. Off for a G-SYNC / "
                          "FreeSync display: the game keeps its own steady clock and the display follows it."))
                changed = true;
            if (hs.vsync && hostFrameRateFixed())
                std::snprintf(text, sizeof(text), "59.94 frames a second, sent out evenly spaced. Recording? Set the recorder to 59.94 fps.");
            else if (hs.vsync && hostDisplayLocked())
            {
                // The rate the game runs at, locked to this display - what a recorder should run at so it
                // never drifts against the game (one clock, both on Windows' performance counter).
                const double fps = 1.0e9 / static_cast<double>(std::max<int64_t>(1, hostDisplayPeriodNs()));
                std::snprintf(text, sizeof(text),
                              "Locked to the display: %.3f frames a second, every frame shown once. Recording? Set the recorder to "
                              "the same rate - in OBS: Settings > Video > FPS type 'Fractional FPS Value', %lld / 1000.",
                              fps, static_cast<long long>(std::llround(fps * 1000.0)));
            }
            else if (hs.vsync)
                std::snprintf(text, sizeof(text), "%s",
                              "Not locked to the display: its refresh rate is not a multiple of 60 Hz, it has variable refresh "
                              "(G-SYNC / FreeSync: the game keeps its own steady clock), or it is still being measured.");
            else
                std::snprintf(text, sizeof(text), "%s", "The game keeps its own steady clock. On a G-SYNC / FreeSync display this is smooth and tear-free.");
            rowText("", text);

            static const char *kFilters[] = {"Sharp (nearest)", "Bilinear", "Area"};
            int filter = std::clamp(hs.scaleFilter, 0, 2);
            if (rowChoice("Scaling filter", filter, kFilters, IM_ARRAYSIZE(kFilters),
                          "How the picture is scaled to the window. Sharp: nearest pixel - blocky, uneven when the scale is not a "
                          "whole number. Bilinear: smooth; can shimmer when the resolution is much higher than the window's. Area: "
                          "each screen pixel averages exactly the picture pixels it covers - no shimmer above the window's "
                          "resolution, crisp below it."))
            {
                hs.scaleFilter = filter;
                hs.bilinear = filter != 0;
                changed = true;
            }

            // Session 32: how the PS2's graphics work is spread over the CPU (read at start).
            static const char *kThreads[] = {"Automatic", "Fewer threads (2-4 core PCs)", "More threads (6+ cores)"};
            int threads = std::clamp(hs.cpuThreads, 0, 2);
            std::snprintf(text, sizeof(text),
                          "Takes effect the next time the game starts. Fewer: the PS2's graphics processing shares the game's "
                          "thread - less CPU in all, best with few cores. More: it gets threads of its own, which run in parallel "
                          "on a PC with many cores. This PC has %u logical processors: Automatic uses %s threads.",
                          std::thread::hardware_concurrency(), hostCpuThreadsFewer() ? "fewer" : "more");
            if (rowChoice("CPU threads", threads, kThreads, IM_ARRAYSIZE(kThreads), text))
            {
                hs.cpuThreads = threads;
                changed = true;
            }
            const std::string gpu = perfreport::gpuInUse();
            if (!gpu.empty())
                rowText("Graphics card", gpu.substr(0, gpu.find(" | ")));
            ImGui::EndTable();
        }
        return changed;
    }

    bool drawAudioAdvanced(HostSettings &hs)
    {
        bool changed = false;
        char text[400];
        if (advancedSection("##audio") && beginRows("##adv-audio"))
        {
            // Session 35 (user): "lowest latency" is not always true - on a laptop's built-in audio it was much longer.
            if (rowToggle("Exclusive audio", hs.audioExclusive,
                          "The game takes the audio device for itself, at the device's shortest period; other programs go silent. "
                          "On some audio interfaces that lowers the delay, on many laptops' built-in audio it raises it - compare "
                          "the Output line below. Windows' volume slider still applies."))
                changed = true;
            int offset = std::clamp(hs.avOffsetMs, HostSettings::kAvOffsetMinMs, HostSettings::kAvOffsetMaxMs);
            ImGui::BeginDisabled(!hs.avSync);
            if (rowSlider("Sync fine-tune", offset, HostSettings::kAvOffsetMinMs, HostSettings::kAvOffsetMaxMs, "%d ms", 1,
                          "For delays the PC cannot measure, with Audio / video sync on Automatic. The picture still trails the "
                          "music (a TV: most add 10-30 ms even in game mode)? Move this right. The sound trails (Bluetooth "
                          "headphones, a slow receiver)? Move it left. 0 = only what is measured."))
            {
                hs.avOffsetMs = offset;
                changed = true;
            }
            ImGui::EndDisabled();
            const HostAvSync av = hostAvSync();
            if (hs.avSync && av.known)
            {
                std::snprintf(text, sizeof(text), "Measured: the picture reaches the screen %.1f ms after the game shows it, the "
                              "sound the device %.1f ms after it is played.",
                              av.videoMs - av.pictureDelayMs - static_cast<double>(hs.avOffsetMs), av.audioMs);
                rowText("", text);
            }

            const PS2AudioMixer &mixer = ps2AudioMixer();
            const ps2wasapi::Status out = ps2wasapi::status();
            if (mixer.nativeOutput())
            {
                std::snprintf(text, sizeof(text), "%s: %.2f ms periods%s. About %.0f ms from a note to the device.%s",
                              out.device[0] ? out.device : "Default device", out.periodFrames * 1000.0 / std::max(1u, mixer.sampleRate()),
                              out.exclusive ? " (exclusive mode)" : out.lowLatency ? " (low-latency mode)" : "", mixer.outputPathLatencyMs(),
                              out.lowLatency ? "" : " This device's driver offers no shorter periods.");
                rowText("Output", text);
            }
            else
                rowText("Output", "Through raylib's audio device.");
            ImGui::EndTable();
        }
        return changed;
    }

    bool drawControlsAdvanced(HostSettings &hs)
    {
        bool changed = false;
        char text[400];
        if (!advancedSection("##controls"))
            return false;
        if (beginRows("##adv-controls"))
        {
            static const char *kDrivers[] = {"Automatic (recommended)", "XInput", "DirectInput"};
            int driver = std::clamp(hs.padDriver, 0, 2);
            if (rowChoice("Controller driver", driver, kDrivers, IM_ARRAYSIZE(kDrivers),
                          "Automatic: PlayStation, Switch and most other pads through SDL's own drivers, Xbox pads through XInput and "
                          "Raw Input. XInput: Xbox-style pads through XInput only (at most four; triggers separate). DirectInput: "
                          "every pad - for old adapters; Xbox triggers share one axis, PlayStation pads lose vibration."))
            {
                hs.padDriver = driver;
                ps2HostGamepadSetDriver(static_cast<HostPadDriver>(driver));
                changed = true;
            }
            static const char *kTaps[] = {"Automatic - for a third player", "Always plugged in", "Never"};
            int tap = std::clamp(hs.multitap, 0, 2);
            if (rowChoice("Multitap", tap, kTaps, IM_ARRAYSIZE(kTaps),
                          "Three or four players need the PS2 multitap, as on the console - the game then starts four-player "
                          "matches. Automatic plugs it in when a third player has a controller."))
            {
                hs.multitap = tap;
                changed = true;
            }
            if (rowToggle("Hold SELECT for this menu", hs.selectOpensMenu,
                          "Holding a controller's SELECT for half a second opens this menu; a tap still reaches the game (in a song "
                          "it switches between the first and third person view). Off: SELECT goes straight to the game - Home / "
                          "Guide or F1 open the menu."))
                changed = true;
            if (hs.vibration)
            {
                static const char *kTimings[] = {"With the music (automatic)", "As soon as the game sends it", "Custom delay"};
                int timing = hs.rumbleDelayMs < 0 ? 0 : (hs.rumbleDelayMs == 0 ? 1 : 2);
                std::snprintf(text, sizeof(text),
                              "Now %d ms after the game sets the motors. Automatic puts the buzz where a PS2 does beside the music: "
                              "the sound here takes longer to reach the speakers, and a PS2 sends motor changes at the next frame.",
                              hostRumbleDelayMs());
                if (rowChoice("Vibration timing", timing, kTimings, IM_ARRAYSIZE(kTimings), text))
                {
                    hs.rumbleDelayMs = timing == 0 ? -1 : (timing == 1 ? 0 : std::max(1, hostRumbleDelayMs()));
                    changed = true;
                }
                if (timing == 2)
                {
                    int ms = std::clamp(hs.rumbleDelayMs, 1, 100);
                    if (rowSlider("Vibration delay", ms, 1, 100, "%d ms", 1, text))
                    {
                        hs.rumbleDelayMs = ms;
                        changed = true;
                    }
                }
            }
            if (hs.keyboardAsController)
            {
                static const char *kPlayers[] = {"Player 1", "Player 2", "Player 3", "Player 4"};
                int kp = std::clamp(hs.keyboardPlayer, 0, 3);
                if (rowChoice("Keyboard plays as", kp, kPlayers, IM_ARRAYSIZE(kPlayers), "The player the keyboard controls."))
                {
                    hs.keyboardPlayer = kp;
                    changed = true;
                }
            }
            ImGui::EndTable();
        }
        if (hs.keyboardAsController)
            changed |= drawKeyBindings(hs);
        else
            hint("Keyboard keys: turn on \"Keyboard plays too\" above.");
        return changed;
    }

    bool drawGameAdvanced(HostSettings &hs)
    {
        bool changed = false;
        if (advancedSection("##game") && beginRows("##adv-online"))
        {
            static char s_dns[64] = {};
            static bool s_loaded = false;
            if (!s_loaded)
            {
                std::snprintf(s_dns, sizeof(s_dns), "%s", hs.onlineDns.c_str());
                s_loaded = true;
            }
            rowName("DNS server");
            ImGui::InputText("##dns", s_dns, sizeof(s_dns));
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                hs.onlineDns = s_dns;
                hostSettingsApplyNetwork();
                changed = true;
            }
            describe("PS Rewired: 67.222.156.250 (empty = your PC's own). The game keeps running while this menu is open, so an "
                     "online match goes on.");
            ImGui::EndTable();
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
        hint("F1, the controller's Home / Guide, or holding SELECT: this menu.  Escape: quit (asks first).  Alt+Enter: "
             "fullscreen.  F3: keyboard typing / controller (when the keyboard plays).  F11: save a bug snapshot (picture + GS "
             "dump, in the snapshots folder).  F12: the runtime debugger.");
    }

    // ---- the mouse pointer (session 35) ----------------------------------------------------------
    // The user: "the mouse to automatically hide when in full screen, borderless or exclusive". In
    // fullscreen it shows when the mouse moves and hides after 2.5 s still - but stays while a menu is
    // up once the mouse was used there. Hidden, ImGui leaves the pointer alone (NoMouseCursorChange).
    void updateCursor(bool showing)
    {
        static bool s_hidden = false;
        static double s_movedAt = -1.0e9;
        static bool s_usedInMenu = false;
        const double now = GetTime();
        const Vector2 delta = GetMouseDelta();
        const bool moved = delta.x != 0.0f || delta.y != 0.0f || GetMouseWheelMove() != 0.0f ||
                           IsMouseButtonPressed(MOUSE_BUTTON_LEFT) || IsMouseButtonPressed(MOUSE_BUTTON_RIGHT);
        if (moved)
            s_movedAt = now;
        s_usedInMenu = showing && (s_usedInMenu || moved);
        // PS2X_TEST_CURSOR_WINDOWED=1 (tests): a window counts as fullscreen here.
        static const bool s_testWindowed = []()
        {
            const char *value = std::getenv("PS2X_TEST_CURSOR_WINDOWED");
            return value != nullptr && *value == '1';
        }();
        const bool fullscreen = hostSettings().windowMode != HostSettings::WindowMode::Windowed || s_testWindowed;
        const bool hide = fullscreen && now - s_movedAt > 2.5 && !s_usedInMenu;
        if (hide == s_hidden)
            return;
        s_hidden = hide;
        std::fprintf(stderr, "[menu] mouse pointer %s\n", hide ? "hidden (fullscreen, mouse still)" : "shown");
        constexpr int kGlfwCursor = 0x00033001, kGlfwCursorNormal = 0x00034001, kGlfwCursorHidden = 0x00034002;
        if (GLFWwindow *window = glfwGetCurrentContext())
            glfwSetInputMode(window, kGlfwCursor, hide ? kGlfwCursorHidden : kGlfwCursorNormal);
        ImGuiIO &io = ImGui::GetIO();
        if (hide)
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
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
            focusFirstRowSoon(g_tab);
        }
    }
    else if (ps2HostGamepadTakeMenuRequest() && !g_open && !g_quitOpen)
    {
        // Session 35: SELECT held during play (the game saw no SELECT - ps2_host_gamepad.cpp).
        g_open = true;
        g_justOpened = true;
        g_nav.blockHeld();
        focusFirstRowSoon(g_tab);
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
    // Session 35: SELECT while our menus have the controller - closes the menu, or opens it from the
    // launcher (the game gets no input then, so a press is enough). Not while setting a controller up.
    if ((pressed & 0x0001u) && hostSettings().selectOpensMenu && !g_setup.active && g_keyCapture < 0)
    {
        if (g_open)
            closeMenu();
        else if (launcherUp && !g_quitOpen)
        {
            g_open = true;
            g_justOpened = true;
            g_nav.blockHeld();
            focusFirstRowSoon(g_tab);
        }
    }
    if (g_open && !g_setup.active)
    {
        if (pressed & 0x0400u) // L1
            g_selectTab = (g_tab + kTabCount - 1) % kTabCount;
        if (pressed & 0x0800u) // R1
            g_selectTab = (g_tab + 1) % kTabCount;
        if (g_selectTab >= 0)
            focusFirstRowSoon(g_selectTab);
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
    updateCursor(g_open || g_quitOpen || launcherUp);
    return g_open || g_quitOpen || launcherUp;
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
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.10f, 0.15f, 0.25f, 1.0f)); // the Advanced sections
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.16f, 0.27f, 0.44f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.20f, 0.33f, 0.55f, 1.0f));
    constexpr int kColors = 16;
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
        const ImVec4 kHelpText(0.72f, 0.78f, 0.88f, 1.0f);

        if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTooltip))
        {
            for (int t = 0; t < kTabCount; ++t)
            {
                const ImGuiTabItemFlags flags = (g_selectTab == t) ? ImGuiTabItemFlags_SetSelected : 0;
                if (ImGui::BeginTabItem(kTabNames[t], nullptr, flags))
                {
                    if (g_tab != t)
                        g_helpShown.clear();
                    g_tab = t;
                    // Session 35: under the page, what the focused (or pointed at) row does.
                    const float helpH = ImGui::GetTextLineHeightWithSpacing() * 3.0f + 4.0f * ui;
                    const float footer = ImGui::GetFrameHeightWithSpacing() + 12.0f * ui + helpH + 10.0f * ui;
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
                    if (!g_helpHover.empty())
                        g_helpShown = g_helpHover;
                    else if (!g_helpFocus.empty())
                        g_helpShown = g_helpFocus;
                    g_helpHover.clear();
                    g_helpFocus.clear();
                    ImGui::Separator();
                    ImGui::BeginChild("##help", ImVec2(0, helpH), ImGuiChildFlags_None,
                                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
                    ImGui::PushStyleColor(ImGuiCol_Text, kHelpText);
                    ImGui::TextWrapped("%s", g_helpShown.c_str());
                    ImGui::PopStyleColor();
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }
        g_selectTab = -1;
        if (g_focusPending == 1)
            g_focusPending = 0; // nothing on that page to focus
        else if (g_focusPending > 1)
            --g_focusPending;
        ImGui::Separator();
        if (ImGui::Button(g_launcher.on ? "Back" : "Back to the game"))
            closeMenu();
        describe("Closes this menu - so do Circle, Escape and SELECT.");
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
        describe("Quits the game (it asks first).");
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
