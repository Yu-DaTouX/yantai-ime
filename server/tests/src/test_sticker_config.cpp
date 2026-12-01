#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"

#include "config/ime_config.h"
#include "engine/contracts/key_chord.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

namespace
{
class ScopedEnv
{
  public:
    ScopedEnv(const wchar_t *name, const std::wstring &value) : name_(name)
    {
        wchar_t buffer[32768];
        const DWORD length = GetEnvironmentVariableW(name, buffer, 32768);
        had_previous_ = length != 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
        previous_.assign(buffer, length);
        SetEnvironmentVariableW(name, value.c_str());
    }
    ~ScopedEnv()
    {
        SetEnvironmentVariableW(name_.c_str(), had_previous_ ? previous_.c_str() : nullptr);
    }

    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;

  private:
    std::wstring name_;
    std::wstring previous_;
    bool had_previous_ = false;
};

// 配置与数据目录一起指到临时目录，跑完再指回来：这些用例会改全局配置状态。
class ScopedProfile
{
  public:
    explicit ScopedProfile(const std::filesystem::path &root)
        : config_dir_(L"METASEQUOIA_IME_CONFIG_DIR", (root / L"metasequoiaime").wstring()),
          data_dir_(L"METASEQUOIA_IME_DATA_DIR", (root / L"metasequoiaime").wstring())
    {
    }

  private:
    ScopedEnv config_dir_;
    ScopedEnv data_dir_;
};

std::string ReadText(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}
} // namespace

// [stickers] 两个开关、[keybindings] sticker_panel / sticker_quick_send 与 [general] floating_toolbar_stickers 要真的
// 读得进内存、写得回 config.toml——设置页的开关全靠这条链路，模板里有关但读不到等于没有。
TEST_CASE(sticker_settings_round_trip_through_config_file)
{
    namespace fs = std::filesystem;
    const fs::path root = test::TempRoot() / (L"msime-表情配置-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    fs::remove_all(root, error);
    fs::create_directories(root / L"metasequoiaime", error);
    REQUIRE(!error);
    fs::copy_file(MSIME_DEFAULT_CONFIG_PATH, root / L"metasequoiaime" / L"config.default.toml",
                  fs::copy_options::overwrite_existing, error);
    REQUIRE(!error);

    {
        ScopedProfile profile(root);
        InitImeConfig();
        // 出厂默认：全开，快捷键 Ctrl+Shift+KeyB。
        REQUIRE(GetConfiguredStickersEnabled());
        REQUIRE(GetConfiguredStickerRestoreClipboard());
        // 铸币大头模式出厂关：默认贴出去的是缩到表情大小的图。
        REQUIRE(!GetConfiguredStickerBigHeadMode());
        REQUIRE(GetConfiguredFloatingToolbarItems().stickers);
        REQUIRE(GetConfiguredStickerAutoTagEndpoint().empty());
        REQUIRE(GetConfiguredStickerAutoTagModel().empty());
        REQUIRE_EQ(GetConfiguredStickerPanelBinding(), std::string("Ctrl+Shift+KeyB"));
        REQUIRE_EQ(GetConfiguredStickerQuickSendBinding(), std::string("Ctrl+Shift+KeyQ"));
        // 出厂快捷键必须能被契约里的解析器认出来，否则面板永远打不开。
        FanyImeKeyChord::Binding panel;
        REQUIRE(FanyImeKeyChord::Parse(GetConfiguredStickerPanelBinding(), panel));
        REQUIRE(panel.Matches('B', FanyImeKeyChord::Control | FanyImeKeyChord::Shift));

        REQUIRE(SetConfiguredStickersEnabled(false));
        REQUIRE(SetConfiguredStickerRestoreClipboard(false));
        REQUIRE(SetConfiguredStickerBigHeadMode(true));
        REQUIRE(SetConfiguredFloatingToolbarItemEnabled("stickers", false));
        REQUIRE(SetConfiguredStickerAutoTagEndpoint("http://127.0.0.1:8080/v1"));
        REQUIRE(SetConfiguredStickerAutoTagModel("qwen3-vl"));
        REQUIRE(!GetConfiguredStickersEnabled());
        REQUIRE(!GetConfiguredStickerRestoreClipboard());
        REQUIRE(GetConfiguredStickerBigHeadMode());
        REQUIRE(!GetConfiguredFloatingToolbarItems().stickers);

        // 未知按钮名照旧被拒，不会顺手写到 random 键上。
        REQUIRE(!SetConfiguredFloatingToolbarItemEnabled("sticker", true));

        const std::string written = ReadText(root / L"metasequoiaime" / L"config.toml");
        REQUIRE(written.find("enabled = false") != std::string::npos);
        REQUIRE(written.find("big_head_mode = true") != std::string::npos);
        REQUIRE(written.find("floating_toolbar_stickers = false") != std::string::npos);
        REQUIRE(written.find("auto_tag_endpoint = \"http://127.0.0.1:8080/v1\"") != std::string::npos);
        REQUIRE(written.find("auto_tag_model = \"qwen3-vl\"") != std::string::npos);

        // 重新读一遍：值来自文件，不是残留在内存里的那份。
        InitImeConfig();
        REQUIRE(!GetConfiguredStickersEnabled());
        REQUIRE(!GetConfiguredStickerRestoreClipboard());
        REQUIRE(GetConfiguredStickerBigHeadMode());
        REQUIRE(!GetConfiguredFloatingToolbarItems().stickers);
        REQUIRE_EQ(GetConfiguredStickerAutoTagEndpoint(), std::string("http://127.0.0.1:8080/v1"));
        REQUIRE_EQ(GetConfiguredStickerAutoTagModel(), std::string("qwen3-vl"));
    }
    InitImeConfig();
    fs::remove_all(root, error);
}

// 快捷键页的表情面板一项：写法要真的落进 config.toml，重读后还在；空串表示不绑定；
// 格式不对的串不能写进去，否则设置页会显示一个永远打不开的键。
TEST_CASE(sticker_panel_binding_round_trips_and_rejects_bad_format)
{
    namespace fs = std::filesystem;
    const fs::path root = test::TempRoot() / (L"msime-表情快捷键-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code error;
    fs::remove_all(root, error);
    fs::create_directories(root / L"metasequoiaime", error);
    REQUIRE(!error);
    fs::copy_file(MSIME_DEFAULT_CONFIG_PATH, root / L"metasequoiaime" / L"config.default.toml",
                  fs::copy_options::overwrite_existing, error);
    REQUIRE(!error);

    {
        ScopedProfile profile(root);
        InitImeConfig();
        REQUIRE(SetConfiguredStickerPanelBinding("Ctrl+Shift+KeyM"));
        REQUIRE_EQ(GetConfiguredStickerPanelBinding(), std::string("Ctrl+Shift+KeyM"));
        REQUIRE(SetConfiguredStickerQuickSendBinding("Ctrl+Shift+KeyK"));
        REQUIRE_EQ(GetConfiguredStickerQuickSendBinding(), std::string("Ctrl+Shift+KeyK"));

        // 不绑定：空串合法，读回来还是空串。
        REQUIRE(SetConfiguredStickerPanelBinding(""));
        REQUIRE_EQ(GetConfiguredStickerPanelBinding(), std::string(""));

        // 没有 Ctrl、键名认不出、带 Alt 都不是这个编辑器能产出的写法，一律不落盘。
        REQUIRE(!SetConfiguredStickerPanelBinding("Shift+KeyM"));
        REQUIRE(!SetConfiguredStickerPanelBinding("Ctrl+Shift+Nope"));
        REQUIRE(!SetConfiguredStickerPanelBinding("Ctrl+Alt+KeyM"));
        REQUIRE_EQ(GetConfiguredStickerPanelBinding(), std::string(""));

        REQUIRE(SetConfiguredStickerPanelBinding("Ctrl+KeyJ"));
        const std::string written = ReadText(root / L"metasequoiaime" / L"config.toml");
        REQUIRE(written.find("sticker_panel = \"Ctrl+KeyJ\"") != std::string::npos);
        REQUIRE(written.find("sticker_quick_send = \"Ctrl+Shift+KeyK\"") != std::string::npos);

        // 重开配置：值来自文件，不是内存里剩下的那一份。
        InitImeConfig();
        REQUIRE_EQ(GetConfiguredStickerPanelBinding(), std::string("Ctrl+KeyJ"));
    }
    InitImeConfig();
    fs::remove_all(root, error);
}
