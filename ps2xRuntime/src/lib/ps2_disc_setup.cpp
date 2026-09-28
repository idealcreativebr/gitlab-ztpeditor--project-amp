#include "ps2_disc_setup.h"
#include "runtime/ps2_host_gamepad.h"

#include "runtime/ps2_disc.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_save_import.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "rlImGui.h"
#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
    // One disc check at a time, off the UI thread: a drive takes seconds to spin up and read.
    struct DiscCheck
    {
        std::atomic<int> state{0}; // 0 idle, 1 checking, 2 finished
        std::string setting;
        std::string label;         // what the player picked, for the status line
        std::unique_ptr<ps2disc::Disc> disc;
        ps2disc::Identity identity;
        std::string error;
        std::thread thread;

        void start(const std::string &what, const std::string &shown)
        {
            if (thread.joinable())
                thread.join();
            setting = what;
            label = shown;
            disc.reset();
            identity = {};
            error.clear();
            state.store(1);
            thread = std::thread([this]()
                                 {
                                     disc = ps2disc::openFromSetting(setting, error);
                                     if (disc)
                                         identity = disc->identify();
                                     state.store(2); });
        }

        ~DiscCheck()
        {
            if (thread.joinable())
                thread.join();
        }
    };

    // The DVD drives, watched in the background: which have a disc, and whether it is the game
    // (checked once per insertion - it spins the drive up).
    struct DriveWatch
    {
        struct Drive
        {
            char letter = 0;
            bool mediaPresent = false;
            std::string label;
            bool checked = false;
            bool matches = false;
            std::string what; // "Amplitude (SCUS-97258)", or what is wrong with the disc
        };
        std::mutex mutex;
        std::vector<Drive> drives;
        std::atomic<bool> scanned{false}; // the drive list is known (identifying the discs comes after)
        std::atomic<bool> stop{false};
        std::atomic<bool> paused{false}; // while the player's own choice is being checked
        std::thread thread;

        void publish(const std::map<char, Drive> &current)
        {
            std::vector<Drive> list;
            for (const auto &entry : current)
                list.push_back(entry.second);
            std::lock_guard<std::mutex> lock(mutex);
            drives = std::move(list);
            scanned.store(true);
        }

        void begin()
        {
            thread = std::thread([this]()
                                 {
                                     std::map<char, Drive> known;
                                     while (!stop.load())
                                     {
                                         // The drives first, so the screen lists them at once; then each new disc
                                         // is identified (spinning up and reading the game's ELF takes seconds).
                                         std::map<char, Drive> current;
                                         for (const ps2disc::DriveInfo &info : ps2disc::listDrives())
                                         {
                                             Drive d = known.count(info.letter) ? known[info.letter] : Drive{};
                                             const bool changed = d.letter == 0 || d.mediaPresent != info.mediaPresent ||
                                                                  d.label != info.label;
                                             d.letter = info.letter;
                                             d.mediaPresent = info.mediaPresent;
                                             d.label = info.label;
                                             if (changed)
                                             {
                                                 d.checked = false;
                                                 d.matches = false;
                                                 d.what.clear();
                                             }
                                             current[d.letter] = d;
                                         }
                                         known = std::move(current);
                                         publish(known);
                                         for (auto &entry : known)
                                         {
                                             Drive &d = entry.second;
                                             if (stop.load() || paused.load())
                                                 break;
                                             if (!d.mediaPresent || d.checked)
                                                 continue;
                                             const auto t0 = std::chrono::steady_clock::now();
                                             std::string error;
                                             std::unique_ptr<ps2disc::Disc> disc = ps2disc::Disc::openDrive(d.letter, error);
                                             const ps2disc::Identity id = disc ? disc->identify() : ps2disc::Identity{};
                                             d.checked = true;
                                             d.matches = id.matches;
                                             d.what = !disc ? error
                                                            : (id.matches ? std::string(ps2disc::expectedGame().title) + " (" +
                                                                                ps2disc::expectedGame().serial + ")"
                                                                          : id.message);
                                             std::fprintf(stderr, "[setup] drive %c: %s (%.1f s)\n", d.letter, d.what.c_str(),
                                                          std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
                                             publish(known);
                                         }
                                         for (int i = 0; i < 15 && !stop.load(); ++i)
                                             std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                     } });
        }

        std::vector<Drive> snapshot()
        {
            std::lock_guard<std::mutex> lock(mutex);
            return drives;
        }

        ~DriveWatch()
        {
            stop.store(true);
            if (thread.joinable())
                thread.join();
        }
    };

    // A controller on this screen: SDL's reading (ps2_host_gamepad - the pads' proper mappings, as
    // the game uses) turned into the keys ImGui navigates with. Not ImGui's gamepad navigation: that
    // reads pads through raylib/GLFW, which read a Switch Pro Controller as holding face-down, L1,
    // L2 and SELECT from the first frame - and so pressed the first button on the page by itself.
    // A button already held when the screen opens counts only once it has been released.
    struct PadNav
    {
        uint16_t last = 0;
        uint16_t blocked = 0;
        bool first = true;

        void feed(ImGuiIO &io)
        {
            ps2HostGamepadFrame();
            if (!ps2HostGamepadActive())
                return;
            const HostPadSnapshot pad = ps2HostGamepadSnapshot();
            uint16_t held = pad.connected ? pad.buttons : 0u;
            if (pad.connected) // the left stick as the d-pad
            {
                held |= pad.ly < 0x40u ? 0x0010u : 0u;
                held |= pad.ly > 0xC0u ? 0x0040u : 0u;
                held |= pad.lx < 0x40u ? 0x0080u : 0u;
                held |= pad.lx > 0xC0u ? 0x0020u : 0u;
            }
            if (first)
            {
                blocked = held;
                first = false;
            }
            blocked &= held;
            held &= static_cast<uint16_t>(~blocked);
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
            {
                if (changed & m.bit)
                    io.AddKeyEvent(m.key, (held & m.bit) != 0u);
            }
            last = held;
        }
    };

    // What pressed a button that opens a system dialog (a picker once opened with no click: the log
    // says which input did it).
    void logActivation(const char *what)
    {
        const ImGuiInputSource source = ImGui::GetCurrentContext()->ActiveIdSource;
        std::string held;
        if (IsGamepadAvailable(0))
        {
            for (int b = 0; b <= GAMEPAD_BUTTON_RIGHT_THUMB; ++b)
            {
                if (IsGamepadButtonDown(0, b))
                    held += " " + std::to_string(b);
            }
        }
        std::fprintf(stderr, "[setup] %s opened (%s; pad0=%s held=[%s] mouseL=%d enter=%d space=%d t=%.2f)\n", what,
                     source == ImGuiInputSource_Gamepad    ? "gamepad"
                     : source == ImGuiInputSource_Keyboard ? "keyboard"
                                                           : "mouse",
                     IsGamepadAvailable(0) ? GetGamepadName(0) : "none", held.c_str(), IsMouseButtonDown(0) ? 1 : 0,
                     IsKeyDown(KEY_ENTER) ? 1 : 0, IsKeyDown(KEY_SPACE) ? 1 : 0, GetTime());
    }

    std::string pathText(const std::filesystem::path &path)
    {
        const std::u8string s = path.u8string();
        return std::string(s.begin(), s.end());
    }

    std::filesystem::path textPath(const std::string &utf8)
    {
        return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
    }

    // The save import page: memory cards found on this PC (a background scan of PCSX2's folder and
    // the memory card adapters' SD cards), or a card, save file or folder the player picks or drops;
    // the game's saves in it, one checkbox each.
    struct SaveImport
    {
        struct Found
        {
            std::filesystem::path path;
            std::string label;
        };
        std::mutex mutex;
        std::vector<Found> found;
        std::atomic<int> scan{0}; // 0 not started, 1 looking, 2 done
        std::thread thread;

        bool haveSource = false;
        ps2save::Source source;
        std::vector<ps2save::Save> saves; // the game's, in `source`
        std::vector<uint8_t> selected;
        std::string status;
        bool statusOk = false;

        static std::string prefix() { return ps2disc::expectedGame().saveFolderPrefix; }

        static std::string titles(const std::vector<ps2save::Save> &list)
        {
            std::string out;
            for (const ps2save::Save &s : list)
                out += (out.empty() ? "" : ", ") + s.title();
            return out;
        }

        void startScan()
        {
            if (scan.load() != 0)
                return;
            scan.store(1);
            thread = std::thread([this]()
                                 {
                                     for (const std::filesystem::path &p : ps2save::knownLocations(ps2disc::expectedGame().serial))
                                     {
                                         const ps2save::Source src = ps2save::read(p);
                                         const std::vector<ps2save::Save> ours = ps2save::forGame(src.saves, prefix());
                                         if (ours.empty())
                                             continue;
                                         std::lock_guard<std::mutex> lock(mutex);
                                         found.push_back({p, src.kind + ": " + pathText(p.filename()) + "   (" + titles(ours) + ")"});
                                     }
                                     scan.store(2); });
        }

        void choose(const std::filesystem::path &path)
        {
            source = ps2save::read(path);
            saves = ps2save::forGame(source.saves, prefix());
            selected.assign(saves.size(), 1);
            haveSource = !saves.empty();
            statusOk = false;
            const std::string name = pathText(path.filename());
            if (!source.error.empty())
                status = name + ": " + source.error;
            else if (saves.empty())
                status = name + " has no Amplitude saves (" + std::to_string(source.saves.size()) + " saves of other games).";
            else
                status.clear();
            std::fprintf(stderr, "[saves] %s: %s, %zu saves, %zu Amplitude's%s%s\n", pathText(path).c_str(),
                         source.kind.c_str(), source.saves.size(), saves.size(), source.error.empty() ? "" : " - ",
                         source.error.c_str());
        }

        void import(const std::filesystem::path &mcRoot, const std::filesystem::path &backupRoot)
        {
            char stamp[32] = {};
            const std::time_t now = std::time(nullptr);
            std::tm tm{};
#if defined(_WIN32)
            localtime_s(&tm, &now);
#else
            localtime_r(&now, &tm);
#endif
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H.%M.%S", &tm);
            const std::filesystem::path backupDir = backupRoot / stamp;
            std::vector<ps2save::Save> done;
            bool anyReplaced = false;
            std::string failures;
            for (size_t i = 0; i < saves.size(); ++i)
            {
                if (!selected[i])
                    continue;
                bool replaced = false;
                std::string error;
                if (ps2save::install(saves[i], mcRoot, backupDir, replaced, error))
                {
                    done.push_back(saves[i]);
                    anyReplaced = anyReplaced || replaced;
                    std::fprintf(stderr, "[saves] imported %s (%s, %zu files)%s\n", saves[i].folder.c_str(),
                                 saves[i].title().c_str(), saves[i].files.size(), replaced ? ", the old one backed up" : "");
                }
                else
                {
                    failures += (failures.empty() ? "" : " ") + error;
                    std::fprintf(stderr, "[saves] %s\n", error.c_str());
                }
            }
            statusOk = failures.empty();
            status.clear();
            if (!done.empty())
                status = "Imported " + titles(done) + ".";
            if (anyReplaced)
                status += " The saves they replaced are in " + pathText(backupDir) + ".";
            if (!failures.empty())
                status += (status.empty() ? "" : " ") + failures;
            haveSource = false;
        }

        ~SaveImport()
        {
            if (thread.joinable())
                thread.join();
        }
    };

    std::string describeSetting(const std::string &setting)
    {
        if (setting.rfind("drive:", 0) == 0 && setting.size() >= 7u)
            return "the disc in drive " + setting.substr(6, 1) + ":";
        const size_t slash = setting.find_last_of("\\/");
        return slash == std::string::npos ? setting : setting.substr(slash + 1u);
    }

    // Segoe UI where Windows has it; ImGui's own font otherwise. Loaded once (ImGui 1.92 builds
    // glyphs on demand at any size, so one font serves every size here).
    struct Fonts
    {
        ImFont *regular = nullptr;
        ImFont *bold = nullptr;
    };
    Fonts loadFonts()
    {
        static Fonts s_fonts = []()
        {
            Fonts fonts;
            ImGuiIO &io = ImGui::GetIO();
            std::filesystem::path dir;
            if (const char *windir = std::getenv("WINDIR"); windir && *windir)
                dir = std::filesystem::path(windir) / "Fonts";
            auto load = [&](const char *name) -> ImFont *
            {
                const std::filesystem::path file = dir / name;
                std::error_code ec;
                if (dir.empty() || !std::filesystem::exists(file, ec))
                    return nullptr;
                return io.Fonts->AddFontFromFileTTF(file.string().c_str(), 20.0f);
            };
            fonts.regular = load("segoeui.ttf");
            fonts.bold = load("segoeuib.ttf");
            if (!fonts.bold)
                fonts.bold = fonts.regular;
            return fonts;
        }();
        return s_fonts;
    }
}

namespace
{
    bool g_setupShown = false;
}

bool ps2DiscSetupShown()
{
    return g_setupShown;
}

bool ps2DiscSetupRun(bool forceChoice, bool importSaves)
{
    HostSettings &hs = hostSettings();
    DiscCheck check;
    DriveWatch watch;
    watch.begin();

    // The remembered disc (or PS2X_DISC, for tests) is tried first; when it is fine the game starts
    // with this screen showing only a "reading" line for as long as the check takes. Coming here to
    // import saves, that waits until the player is done with the import.
    std::string remembered = hs.discSource;
    if (const char *env = std::getenv("PS2X_DISC"); env && *env)
        remembered = env;
    auto startRemembered = [&]()
    {
        if (!remembered.empty() && !forceChoice)
            check.start(remembered, describeSetting(remembered));
    };
    enum class Page { Disc, Import };
    Page page = importSaves ? Page::Import : Page::Disc;
    bool importFirst = importSaves; // then "Done" goes on to the game
    if (page == Page::Disc)
        startRemembered();
    SaveImport saveImport;

    std::string status;
    const std::string userData = ps2disc::userDataDirectory();
    const std::filesystem::path mcRoot = textPath(ps2disc::memoryCardDirectory());
    const std::filesystem::path backupRoot = textPath(userData) / "save_backups";
    const Fonts fonts = loadFonts();
    ImGuiIO &io = ImGui::GetIO();
    // ImGui's window layout file with the rest of the player's data, not in the game folder.
    static const std::string s_imguiIni = userData + "/imgui.ini";
    io.IniFilename = s_imguiIni.c_str();
    // Keyboard navigation; a controller drives it through SDL (PadNav), not through raylib's own
    // gamepad reading, which ImGui's gamepad navigation would use.
    const ImGuiConfigFlags savedFlags = io.ConfigFlags;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
    PadNav padNav;
    auto restore = [&]() { io.ConfigFlags = savedFlags; };
    float contentHeight = 0.0f; // the page's height last frame, to fit it into small windows

    while (!WindowShouldClose())
    {
        if (check.state.load() == 2)
        {
            check.thread.join();
            check.state.store(0);
            watch.paused.store(false);
            if (check.disc && check.identity.matches)
            {
                ps2disc::setCurrent(std::move(check.disc));
                if (hs.discSource != check.setting && std::getenv("PS2X_DISC") == nullptr)
                {
                    hs.discSource = check.setting;
                    hostSettingsSave();
                }
                restore();
                return true;
            }
            status = check.label + ": " + (check.disc ? check.identity.message : check.error);
        }
        auto choose = [&](const std::string &setting)
        {
            status.clear();
            watch.paused.store(true);
            check.start(setting, describeSetting(setting));
        };

        const bool busy = check.state.load() == 1;
        // A memory card or save file dropped on the window opens it in the import page.
        if (IsFileDropped())
        {
            FilePathList dropped = LoadDroppedFiles();
            if (dropped.count > 0u && !busy)
            {
                page = Page::Import;
                saveImport.choose(textPath(dropped.paths[0]));
            }
            UnloadDroppedFiles(dropped);
        }
        padNav.feed(io);

        if (page == Page::Import)
        {
            g_setupShown = true;
            saveImport.startScan();
            // Tests: PS2X_SAVE_IMPORT=<card, save file or folder> picks it; with
            // PS2X_SAVE_IMPORT_COMMIT=1 its Amplitude saves are imported and the game goes on.
            static bool s_testDone = false;
            const char *testPath = std::getenv("PS2X_SAVE_IMPORT");
            if (!s_testDone && testPath && *testPath)
            {
                s_testDone = true;
                saveImport.choose(textPath(testPath));
                if (const char *commit = std::getenv("PS2X_SAVE_IMPORT_COMMIT"); commit && *commit == '1' && saveImport.haveSource)
                {
                    saveImport.import(mcRoot, backupRoot);
                    page = Page::Disc;
                    importFirst = false;
                    startRemembered();
                }
            }
        }

        BeginDrawing();
        ClearBackground(Color{8, 9, 16, 255});
        rlImGuiBegin();
        {
            const ImVec2 display = io.DisplaySize;
            const float ui = std::clamp(display.y / 720.0f, 1.0f, 3.0f); // everything scales with the window
            // Font sizes are multiplied by ImGui's global scales (the debug panel sets the DPI one);
            // this screen sizes its text from the window alone.
            const ImGuiStyle &style = ImGui::GetStyle();
            const float fontScale = std::max(0.01f, style.FontScaleMain * style.FontScaleDpi * io.FontGlobalScale);
            const float text = ui / fontScale;
            const float body = 19.0f * text;
            const float column = std::min(display.x * 0.86f, 620.0f * ui);
            // 14% down, less when the window is too short for the page (the default 640x448 is).
            const float top = std::clamp(display.y - contentHeight - 8.0f * ui, 0.0f, display.y * 0.14f);
            ImGui::SetNextWindowPos(ImVec2((display.x - column) * 0.5f, top));
            ImGui::SetNextWindowSize(ImVec2(column, display.y - top));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14.0f * ui, 10.0f * ui));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * ui, 9.0f * ui));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * ui);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(1.0f, 0.78f, 0.25f, 0.9f));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.20f, 0.34f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.20f, 0.33f, 0.55f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.25f, 0.42f, 0.70f, 1.0f));
            ImGui::Begin("##disc-setup", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBackground);
            ImGui::PushFont(fonts.regular, body);

            ImGui::PushFont(fonts.bold, 54.0f * text);
            ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "PROJECT AMP");
            ImGui::PopFont();
            ImGui::TextColored(ImVec4(0.55f, 0.62f, 0.78f, 1.0f), "Amplitude for PlayStation 2, recompiled for PC");
            ImGui::Dummy(ImVec2(0.0f, 12.0f * ui));

            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (page == Page::Import)
            {
                ImGui::PushFont(fonts.bold, 26.0f * text);
                ImGui::TextUnformatted("Import saves");
                ImGui::PopFont();
                ImGui::TextWrapped("Bring your FreQs and remixes over from PCSX2 or a PlayStation 2. Only Amplitude's "
                                   "saves are copied; a save they replace is kept in a backup folder.");
                ImGui::Dummy(ImVec2(0.0f, 6.0f * ui));
                if (!saveImport.haveSource)
                {
                    ImGui::SeparatorText("Found on this PC");
                    std::vector<SaveImport::Found> found;
                    {
                        std::lock_guard<std::mutex> lock(saveImport.mutex);
                        found = saveImport.found;
                    }
                    for (size_t i = 0; i < found.size(); ++i)
                    {
                        ImGui::PushID(static_cast<int>(i));
                        if (ImGui::Button(found[i].label.c_str(), ImVec2(-1.0f, 0.0f)))
                            saveImport.choose(found[i].path);
                        ImGui::PopID();
                    }
                    if (saveImport.scan.load() != 2)
                        ImGui::TextDisabled("Looking for PCSX2 memory cards and memory card adapters...");
                    else if (found.empty())
                        ImGui::TextWrapped("No Amplitude saves in PCSX2's memory cards, or on an SD card or USB stick.");
                    ImGui::Dummy(ImVec2(0.0f, 6.0f * ui));
                    ImGui::SeparatorText("Or choose");
                    if (ImGui::Button("A memory card or save file...", ImVec2(half, 0.0f)))
                    {
                        logActivation("save file picker");
                        const std::string path = ps2disc::chooseSaveFile(GetWindowHandle());
                        if (!path.empty())
                            saveImport.choose(textPath(path));
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("A folder...", ImVec2(half, 0.0f)))
                    {
                        logActivation("folder picker");
                        const std::string path = ps2disc::chooseFolder(
                            GetWindowHandle(), "Choose a PCSX2 folder memory card, or a folder of PS2 saves");
                        if (!path.empty())
                            saveImport.choose(textPath(path));
                    }
                    ImGui::PushFont(fonts.regular, 15.0f * text);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    ImGui::TextWrapped("Memory cards: PCSX2 (.ps2, or a folder card), MemCard PRO (.mc2), SD2PSX (.mcd), "
                                       "Open PS2 Loader (.vmc, .bin). Saves: uLaunchELF (.psu, or the save's folder), "
                                       "Action Replay (.max), CodeBreaker (.cbs), SharkPort / X-Port (.sps, .xps), "
                                       "PS3 (.psv). You can also drop one onto this window.");
                    ImGui::PopStyleColor();
                    ImGui::PopFont();
                }
                else
                {
                    const std::string heading = pathText(saveImport.source.path.filename()) + "  -  " + saveImport.source.kind;
                    ImGui::SeparatorText(heading.c_str());
                    size_t count = 0;
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f * ui, 4.0f * ui));
                    for (size_t i = 0; i < saveImport.saves.size(); ++i)
                    {
                        const ps2save::Save &s = saveImport.saves[i];
                        std::error_code ec;
                        std::string label = s.title() + "   (" + s.folder + ")";
                        if (std::filesystem::exists(mcRoot / textPath(s.folder), ec))
                            label += "  - replaces yours";
                        label += "##save" + std::to_string(i);
                        bool on = saveImport.selected[i] != 0;
                        if (ImGui::Checkbox(label.c_str(), &on))
                            saveImport.selected[i] = on ? 1 : 0;
                        count += on ? 1u : 0u;
                    }
                    ImGui::PopStyleVar();
                    ImGui::Dummy(ImVec2(0.0f, 4.0f * ui));
                    ImGui::BeginDisabled(count == 0u);
                    const std::string importLabel = count == 1u ? std::string("Import 1 save")
                                                                : "Import " + std::to_string(count) + " saves";
                    if (ImGui::Button(importLabel.c_str(), ImVec2(half, 0.0f)))
                        saveImport.import(mcRoot, backupRoot);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (ImGui::Button("Choose another", ImVec2(half, 0.0f)))
                    {
                        saveImport.haveSource = false;
                        saveImport.status.clear();
                    }
                }
                if (!saveImport.status.empty())
                {
                    ImGui::Dummy(ImVec2(0.0f, 4.0f * ui));
                    ImGui::PushStyleColor(ImGuiCol_Text, saveImport.statusOk ? ImVec4(0.55f, 0.9f, 0.55f, 1.0f)
                                                                             : ImVec4(1.0f, 0.5f, 0.45f, 1.0f));
                    ImGui::TextWrapped("%s", saveImport.status.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::Dummy(ImVec2(0.0f, 8.0f * ui));
                ImGui::Separator();
                if (ImGui::Button(importFirst && !remembered.empty() ? "Done - start the game" : "Back", ImVec2(half, 0.0f)))
                {
                    page = Page::Disc;
                    saveImport.haveSource = false;
                    saveImport.status.clear();
                    if (importFirst)
                    {
                        importFirst = false;
                        startRemembered();
                    }
                }
            }
            else if (busy)
            {
                const int dots = static_cast<int>(GetTime() * 3.0) % 4;
                ImGui::Text("Reading %s%.*s", check.label.c_str(), dots, "...");
                ImGui::TextDisabled("A disc drive can take a few seconds to spin up.");
            }
            else
            {
                g_setupShown = true;
                ImGui::TextWrapped("This port plays from your own copy of the game: Amplitude for PlayStation 2, "
                                   "North American release (%s). Nothing from the game comes with it.",
                                   ps2disc::expectedGame().serial);
                ImGui::Dummy(ImVec2(0.0f, 8.0f * ui));

                const std::vector<DriveWatch::Drive> drives = watch.snapshot();
                ImGui::SeparatorText("Play from the disc in a DVD drive");
                if (!watch.scanned.load())
                    ImGui::TextDisabled("Looking for DVD drives...");
                else if (drives.empty())
                    ImGui::TextDisabled("No DVD drive was found on this PC.");
                for (const DriveWatch::Drive &drive : drives)
                {
                    ImGui::PushID(drive.letter);
                    std::string text = std::string("Drive ") + drive.letter + ":   ";
                    if (!drive.mediaPresent)
                        text += "no disc";
                    else if (!drive.checked)
                        text += "reading the disc...";
                    else
                        text += drive.what;
                    ImGui::BeginDisabled(!drive.mediaPresent || (drive.checked && !drive.matches));
                    if (ImGui::Button(text.c_str(), ImVec2(-1.0f, 0.0f)))
                        choose(std::string("drive:") + drive.letter);
                    ImGui::EndDisabled();
                    ImGui::PopID();
                }
                ImGui::Dummy(ImVec2(0.0f, 8.0f * ui));
                ImGui::SeparatorText("Or from a disc image");
                if (ImGui::Button("Choose a disc image (.iso)...", ImVec2(-1.0f, 0.0f)))
                {
                    logActivation("image picker");
                    const std::string path = ps2disc::chooseImageFile(GetWindowHandle());
                    if (!path.empty())
                        choose(path);
                }
                if (!status.empty())
                {
                    ImGui::Dummy(ImVec2(0.0f, 6.0f * ui));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.5f, 0.45f, 1.0f));
                    ImGui::TextWrapped("%s", status.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::Dummy(ImVec2(0.0f, 12.0f * ui));
                ImGui::Separator();
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * ui, 4.0f * ui));
                if (ImGui::Checkbox("Skip the intro (start at the title screen)", &hs.skipIntroMovie))
                    hostSettingsSave();
                // Saves from a PS2 or PCSX2, on the same row (the page is as tall as a small window).
                const char *importLabel = "Import saves...";
                const float importWidth = ImGui::CalcTextSize(importLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f;
                ImGui::SameLine(ImGui::GetContentRegionMax().x - importWidth);
                if (ImGui::Button(importLabel))
                    page = Page::Import;
                ImGui::PopStyleVar();
                ImGui::PushFont(fonts.regular, 15.0f * text);
                ImGui::TextDisabled("Your choice is remembered; F1 in the game changes it. Saves and settings are kept in");
                ImGui::TextDisabled("%s", userData.c_str());
                ImGui::PopFont();
            }

            ImGui::PopFont();
            contentHeight = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y;
            ImGui::End();
            ImGui::PopStyleColor(5);
            ImGui::PopStyleVar(4);
        }
        rlImGuiEnd();
        EndDrawing();
    }
    restore();
    return false;
}
