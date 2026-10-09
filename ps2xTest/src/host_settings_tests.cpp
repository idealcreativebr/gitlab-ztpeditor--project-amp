#include "MiniTest.h"
#include "runtime/ps2_host_settings.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace
{
    void setSettingsPath(const std::string &path)
    {
#if defined(_WIN32)
        _putenv_s("PS2X_SETTINGS", path.c_str());
#else
        setenv("PS2X_SETTINGS", path.c_str(), 1);
#endif
    }

    // Loads `text` as the settings file over fresh defaults.
    HostSettings loadFrom(const std::filesystem::path &file, const std::string &text)
    {
        {
            std::ofstream out(file, std::ios::trunc);
            out << text;
        }
        hostSettings() = HostSettings{};
        hostSettingsLoad();
        return hostSettings();
    }
}

void register_host_settings_tests()
{
    MiniTest::Case("HostSettings", [](TestCase &tc)
                   {
        tc.Run("session 35: defaults, the RC7-RC9 frame rate migrated, the wider sync range", [](TestCase &t)
               {
            const HostSettings saved = hostSettings();
            const std::filesystem::path file = std::filesystem::temp_directory_path() / "ps2x_settings_test.ini";
            setSettingsPath(file.string());

            const HostSettings defaults;
            t.Equals(defaults.frameRate, 0, "'match the display' is the default");
            t.IsTrue(defaults.vsync, "VSync is on by default");
            t.IsTrue(defaults.avSync, "the A/V sync is on (automatic) by default");
            t.IsTrue(defaults.selectOpensMenu, "holding SELECT opens the menu by default");

            HostSettings s = loadFrom(file, "vsync=1\nframe_rate=1\n");
            t.Equals(s.frameRate, 1, "a file from before settings_version keeps its frame rate (RC6: the PS2's, chosen)");
            s = loadFrom(file, "settings_version=2\nframe_rate=1\n");
            t.Equals(s.frameRate, 0, "an RC7-RC9 file (PS2 rate by default) takes 'match the display' once");
            s = loadFrom(file, "settings_version=3\nframe_rate=1\n");
            t.Equals(s.frameRate, 1, "a current file keeps the PS2's rate");
            s = loadFrom(file, "settings_version=3\nav_offset_ms=-100\nselect_menu=0\n");
            t.Equals(s.avOffsetMs, -100, "the sound may trail by up to 150 ms now");
            t.IsFalse(s.selectOpensMenu, "select_menu=0 is read");
            s = loadFrom(file, "settings_version=3\nav_offset_ms=-500\n");
            t.Equals(s.avOffsetMs, HostSettings::kAvOffsetMinMs, "clamped to the range");

            // Saved with the version: loads back unchanged, frame rate included.
            hostSettings() = HostSettings{};
            hostSettings().frameRate = 1;
            hostSettings().avOffsetMs = -30;
            hostSettingsSave();
            hostSettings() = HostSettings{};
            hostSettingsLoad();
            t.Equals(hostSettings().frameRate, 1, "a saved PS2 rate survives the next start");
            t.Equals(hostSettings().avOffsetMs, -30, "and so does the offset");

            std::error_code ec;
            std::filesystem::remove(file, ec);
            setSettingsPath("");
            hostSettings() = saved;
        });
    });
}
