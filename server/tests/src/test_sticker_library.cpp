#include "stickers/sticker_image.h"
#include "stickers/sticker_library.h"
#include "tests/includes/test_framework.h"
#include "tests/includes/test_utf8_path.h"
#include "utils/common_utils.h"

#include <sqlite3.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

// 造图和读图都走 WIC，测试进程里没有别处初始化 COM。
bool EnsureCom()
{
    static const HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    return SUCCEEDED(result) || result == RPC_E_CHANGED_MODE;
}

// 每个用例一个干净的临时数据目录；析构时连库带图一起删。
class Workspace
{
  public:
    explicit Workspace(const char *name)
    {
        root_ = test::TempRoot() / "stickers" / name;
        std::error_code error;
        fs::remove_all(root_, error);
        fs::create_directories(root_, error);
    }
    ~Workspace()
    {
        std::error_code error;
        fs::remove_all(root_, error);
    }
    Workspace(const Workspace &) = delete;
    Workspace &operator=(const Workspace &) = delete;

    const fs::path &root() const
    {
        return root_;
    }
    fs::path file(const std::string &name) const
    {
        return root_ / fs::u8path(name);
    }

  private:
    fs::path root_;
};

// 造一张 PNG：整体填充 background，再把 center 那块涂成 foreground。
// 这就是「手机截图」的最小形态：深色边框 + 中间白底的表情。
void WriteSyntheticPng(const fs::path &path, int width, int height, int border, std::uint8_t background,
                       std::uint8_t foreground)
{
    std::vector<std::uint8_t> bgra(static_cast<size_t>(width) * height * 4);
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            const bool inside = x >= border && x < width - border && y >= border && y < height - border;
            std::uint8_t *pixel = &bgra[(static_cast<size_t>(y) * width + x) * 4];
            const std::uint8_t value = inside ? foreground : background;
            pixel[0] = value;
            pixel[1] = value;
            pixel[2] = value;
            pixel[3] = 255;
        }
    }
    REQUIRE(EnsureCom());
    ComPtr<IWICImagingFactory> factory;
    REQUIRE(
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))));
    ComPtr<IWICStream> stream;
    REQUIRE(SUCCEEDED(factory->CreateStream(&stream)));
    REQUIRE(SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
    ComPtr<IWICBitmapEncoder> encoder;
    REQUIRE(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)));
    REQUIRE(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    REQUIRE(SUCCEEDED(encoder->CreateNewFrame(&frame, &properties)));
    REQUIRE(SUCCEEDED(frame->Initialize(properties.Get())));
    REQUIRE(SUCCEEDED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    REQUIRE(SUCCEEDED(frame->SetPixelFormat(&format)));
    REQUIRE(SUCCEEDED(frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(width) * 4,
                                         static_cast<UINT>(bgra.size()), bgra.data())));
    REQUIRE(SUCCEEDED(frame->Commit()));
    REQUIRE(SUCCEEDED(encoder->Commit()));
}

// 逐字读库，验证外部改动确实落了盘（不经过内存索引）。
std::vector<std::string> QueryColumn(const fs::path &database, const char *sql)
{
    std::vector<std::string> values;
    sqlite3 *connection = nullptr;
    if (sqlite3_open_v2(test::Utf8(database).c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
    {
        if (connection)
            sqlite3_close(connection);
        return values;
    }
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(connection, sql, -1, &statement, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(statement) == SQLITE_ROW)
        {
            const unsigned char *text = sqlite3_column_text(statement, 0);
            values.emplace_back(text ? reinterpret_cast<const char *>(text) : "");
        }
    }
    sqlite3_finalize(statement);
    sqlite3_close(connection);
    return values;
}
} // namespace

// 合成图：深色边框围一块浅色内容，裁边后只剩内容块。
TEST_CASE(sticker_crop_box_keeps_inner_content_of_screenshot)
{
    constexpr int kSize = 200;
    constexpr int kBorder = 40;
    std::vector<std::uint8_t> bgra(static_cast<size_t>(kSize) * kSize * 4);
    for (int y = 0; y < kSize; ++y)
    {
        for (int x = 0; x < kSize; ++x)
        {
            const bool inside = x >= kBorder && x < kSize - kBorder && y >= kBorder && y < kSize - kBorder;
            std::uint8_t *pixel = &bgra[(static_cast<size_t>(y) * kSize + x) * 4];
            const std::uint8_t value = inside ? 250 : 24;
            pixel[0] = value;
            pixel[1] = value;
            pixel[2] = value;
            pixel[3] = 255;
        }
    }
    const stickers::image::CropBox box = stickers::image::ComputeCropBox(bgra, kSize, kSize);
    REQUIRE(box.width < kSize);
    REQUIRE(box.height < kSize);
    // 内容块在中间：裁出来的框必须把它整个包住。
    REQUIRE(box.x <= kBorder);
    REQUIRE(box.y <= kBorder);
    REQUIRE(box.x + box.width >= kSize - kBorder);
    REQUIRE(box.y + box.height >= kSize - kBorder);
}

TEST_CASE(sticker_crop_box_keeps_uniform_image_untouched)
{
    constexpr int kSize = 120;
    std::vector<std::uint8_t> bgra(static_cast<size_t>(kSize) * kSize * 4, 128);
    for (size_t index = 3; index < bgra.size(); index += 4)
        bgra[index] = 255;
    const stickers::image::CropBox box = stickers::image::ComputeCropBox(bgra, kSize, kSize);
    REQUIRE_EQ(box.x, 0);
    REQUIRE_EQ(box.y, 0);
    REQUIRE_EQ(box.width, kSize);
    REQUIRE_EQ(box.height, kSize);
}

TEST_CASE(sticker_crop_box_keeps_transparent_image_untouched)
{
    // 自己抠过的表情：透明留白是刻意的，不能裁。
    constexpr int kSize = 120;
    std::vector<std::uint8_t> bgra(static_cast<size_t>(kSize) * kSize * 4, 0);
    for (int y = 40; y < 80; ++y)
        for (int x = 40; x < 80; ++x)
            bgra[(static_cast<size_t>(y) * kSize + x) * 4 + 3] = 255;
    const stickers::image::CropBox box = stickers::image::ComputeCropBox(bgra, kSize, kSize);
    REQUIRE_EQ(box.x, 0);
    REQUIRE_EQ(box.width, kSize);
}

TEST_CASE(sticker_tag_annotation_splits_pinyin_and_initials)
{
    std::string pinyin;
    std::string initials;
    stickers::Annotate("绝了", &pinyin, &initials);
    REQUIRE(!pinyin.empty());
    REQUIRE_EQ(pinyin, std::string("juele"));
    REQUIRE_EQ(initials, std::string("jl"));

    stickers::Annotate("我的呢", &pinyin, &initials);
    REQUIRE_EQ(pinyin, std::string("wodene"));
    REQUIRE_EQ(initials, std::string("wdn"));

    // 纯英文标签没有汉字注音，拼音与首字母都退回小写本身。
    stickers::Annotate("OK", &pinyin, &initials);
    REQUIRE_EQ(pinyin, std::string("ok"));
    REQUIRE_EQ(initials, std::string("ok"));
}

TEST_CASE(sticker_tag_source_weights_match_design_table)
{
    using stickers::BaseWeight;
    using stickers::TagSource;
    REQUIRE_EQ(BaseWeight(TagSource::Manual, false), 1.0);
    REQUIRE_EQ(BaseWeight(TagSource::Ocr, false), 0.8);
    REQUIRE_EQ(BaseWeight(TagSource::Pack, false), 0.8);
    REQUIRE_EQ(BaseWeight(TagSource::Emoji, false), 0.6);
    REQUIRE_EQ(BaseWeight(TagSource::AiScene, false), 0.4);
    REQUIRE_EQ(BaseWeight(TagSource::AiScene, true), 0.9);
    REQUIRE_EQ(BaseWeight(TagSource::AiEmotion, false), 0.25);
    REQUIRE_EQ(BaseWeight(TagSource::AiEmotion, true), 0.6);
    REQUIRE_EQ(BaseWeight(TagSource::Look, true), 0.0);

    // 字符串与枚举一一对应，库里的 source 列靠它往返。
    for (const auto source : {TagSource::Manual, TagSource::Pack, TagSource::Ocr, TagSource::Emoji, TagSource::AiScene,
                              TagSource::AiEmotion, TagSource::Look, TagSource::Learned})
    {
        TagSource parsed = TagSource::Manual;
        REQUIRE(stickers::ParseTagSource(stickers::TagSourceName(source), &parsed));
        REQUIRE(parsed == source);
    }
}

TEST_CASE(sticker_import_copies_files_and_deduplicates)
{
    Workspace workspace("import");
    const fs::path source = workspace.file("截图.png");
    WriteSyntheticPng(source, 240, 240, 50, 20, 245);

    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const auto first = library.ImportFiles({source}, "截图包");
    REQUIRE_EQ(first.imported, 1);
    REQUIRE_EQ(first.skipped, 0);
    REQUIRE_EQ(first.failed, 0);
    REQUIRE(first.pack_id != 0);

    // 图片落在 <data>/stickers/<包目录>/ 下，尺寸和源图一致：导入不改用户的图（裁边只用在
    // 自动打标签的副本上），否则被裁掉的主体和字幕永远回不来。
    const fs::path pack_directory = workspace.root() / "stickers" / "pack";
    REQUIRE(fs::exists(pack_directory));
    const auto entries = library.ListByPack(first.pack_id, 10);
    REQUIRE_EQ(entries.size(), static_cast<size_t>(1));
    REQUIRE(fs::exists(fs::u8path(entries[0].path)));
    REQUIRE_EQ(entries[0].width, 240);
    REQUIRE_EQ(entries[0].height, 240);

    // 同样内容的图再导一次（换个文件名）被 sha256 挡掉。
    const fs::path duplicate = workspace.file("另一张.png");
    fs::copy_file(source, duplicate);
    const auto second = library.ImportFiles({duplicate}, "截图包");
    REQUIRE_EQ(second.imported, 0);
    REQUIRE_EQ(second.skipped, 1);
    REQUIRE_EQ(library.ListByPack(first.pack_id, 10).size(), static_cast<size_t>(1));
}

// 分页取数：Page 的 offset 和 List 的整表顺序必须完全一致，否则面板翻到第二页会重复或丢图。
TEST_CASE(sticker_page_and_count_follow_the_list_order)
{
    Workspace workspace("pages");
    std::vector<fs::path> files;
    for (int index = 0; index < 5; ++index)
    {
        const fs::path path = workspace.file("p" + std::to_string(index) + ".png");
        WriteSyntheticPng(path, 40 + index, 40 + index, 0, 10, 200);
        files.push_back(path);
    }
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    REQUIRE_EQ(library.ImportFiles(files, "分页").imported, 5);

    const auto all = library.List(stickers::StickerLibrary::Filter::All, 100);
    REQUIRE_EQ(all.size(), static_cast<size_t>(5));
    REQUIRE_EQ(library.Count(stickers::StickerLibrary::Filter::All), static_cast<size_t>(5));

    const auto page = library.Page(stickers::StickerLibrary::Filter::All, 0, 2, 2);
    REQUIRE_EQ(page.size(), static_cast<size_t>(2));
    REQUIRE_EQ(page[0].id, all[2].id);
    REQUIRE_EQ(page[1].id, all[3].id);

    // 越过末尾返回空，不会回绕。
    REQUIRE(library.Page(stickers::StickerLibrary::Filter::All, 0, 5, 4).empty());
    // 收藏筛选同样只数这个范围。
    REQUIRE_EQ(library.Count(stickers::StickerLibrary::Filter::Favorites), static_cast<size_t>(0));
}

TEST_CASE(sticker_import_folder_creates_pack_named_after_directory)
{
    Workspace workspace("folder");
    const fs::path folder = workspace.file("表情包A");
    fs::create_directories(folder);
    WriteSyntheticPng(folder / "a.png", 100, 100, 0, 30, 30);
    WriteSyntheticPng(folder / "b.png", 100, 100, 0, 60, 60);
    std::ofstream(folder / "readme.txt", std::ios::binary) << "not an image";

    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const auto result = library.ImportFolder(folder);
    REQUIRE_EQ(result.imported, 2);
    const auto packs = library.Packs();
    REQUIRE_EQ(packs.size(), static_cast<size_t>(1));
    REQUIRE_EQ(packs[0].name, std::string("表情包A"));
    REQUIRE_EQ(packs[0].sticker_count, 2);

    // 同一个文件夹再导一次：图都在，只是全被跳过。
    const auto again = library.ImportFolder(folder);
    REQUIRE_EQ(again.imported, 0);
    REQUIRE_EQ(again.skipped, 2);
    REQUIRE_EQ(library.Packs().size(), static_cast<size_t>(1));
}

TEST_CASE(sticker_query_scores_exact_above_pinyin_and_prefix)
{
    Workspace workspace("scoring");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));

    const fs::path exact = workspace.file("exact.png");
    const fs::path pinyin = workspace.file("pinyin.png");
    const fs::path prefix = workspace.file("prefix.png");
    WriteSyntheticPng(exact, 80, 80, 0, 10, 10);
    WriteSyntheticPng(pinyin, 80, 80, 0, 60, 60);
    WriteSyntheticPng(prefix, 80, 80, 0, 120, 120);

    REQUIRE(library.ImportFiles({exact}, "包").imported == 1);
    REQUIRE(library.ImportFiles({pinyin}, "包").imported == 1);
    REQUIRE(library.ImportFiles({prefix}, "包").imported == 1);
    const auto all = library.List(stickers::StickerLibrary::Filter::All, 10);
    REQUIRE_EQ(all.size(), static_cast<size_t>(3));

    // 三个标签：精确「绝了」、同拼音的「觉了」、前缀「绝了呀」。
    const auto pack_id = library.Packs()[0].id;
    const auto stickers = library.ListByPack(pack_id, 10);
    REQUIRE_EQ(stickers.size(), static_cast<size_t>(3));
    REQUIRE(library.AddTag(stickers[0].id, "绝了", stickers::TagSource::Manual, true));
    REQUIRE(library.AddTag(stickers[1].id, "觉了", stickers::TagSource::Manual, true));
    REQUIRE(library.AddTag(stickers[2].id, "绝了呀", stickers::TagSource::Manual, true));

    const auto results = library.Query("绝了", 10);
    REQUIRE_EQ(results.size(), static_cast<size_t>(3));
    REQUIRE_EQ(results[0].sticker.id, stickers[0].id);
    REQUIRE_EQ(results[0].match, 1.0);
    REQUIRE_EQ(results[1].sticker.id, stickers[1].id); // 拼音同音
    REQUIRE_EQ(results[1].match, 0.7);
    REQUIRE_EQ(results[2].sticker.id, stickers[2].id); // 前缀
    REQUIRE_EQ(results[2].match, 0.5);

    // 拼音串查询能命中同音的精确标签。
    const auto by_pinyin = library.Query("juele", 10);
    REQUIRE(!by_pinyin.empty());
    REQUIRE_EQ(by_pinyin[0].sticker.id, stickers[0].id);
}

TEST_CASE(sticker_query_excludes_look_tags_and_blocked_rows)
{
    Workspace workspace("filters");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path source = workspace.file("look.png");
    WriteSyntheticPng(source, 80, 80, 0, 40, 40);
    REQUIRE_EQ(library.ImportFiles({source}, "包").imported, 1);
    const auto sticker = library.ListByPack(library.Packs()[0].id, 1)[0];
    REQUIRE(library.AddTag(sticker.id, "粉发", stickers::TagSource::Look, true));

    // look 标签不参与打字联想，但面板搜索能找到。
    REQUIRE(library.Query("粉发", 10).empty());
    REQUIRE_EQ(library.Search("粉发", 10).size(), static_cast<size_t>(1));
    // 面板搜索也认它的拼音。
    REQUIRE_EQ(library.Search("fenfa", 10).size(), static_cast<size_t>(1));

    // 手工标签照常联想；blocked 之后同一个词下不再出现，别的词不受影响。
    REQUIRE(library.AddTag(sticker.id, "绝了", stickers::TagSource::Manual, true));
    REQUIRE_EQ(library.Query("绝了", 10).size(), static_cast<size_t>(1));
    REQUIRE(library.Block("绝了", sticker.id));
    REQUIRE(library.Query("绝了", 10).empty());
    // 面板要把「最近 / 其余」两路里挡掉的图也剔掉，得能问出这个词下挡住了哪几张。
    const auto blocked = library.BlockedForTerm("绝了");
    REQUIRE_EQ(blocked.size(), static_cast<size_t>(1));
    REQUIRE_EQ(blocked[0], sticker.id);
    REQUIRE(library.BlockedForTerm("别的词").empty());
    REQUIRE(library.BlockedForTerm("").empty());
}

TEST_CASE(sticker_query_skips_unconfirmed_model_guesses_until_confirmed)
{
    Workspace workspace("unconfirmed");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path source = workspace.file("guess.png");
    WriteSyntheticPng(source, 80, 80, 0, 40, 40);
    REQUIRE_EQ(library.ImportFiles({source}, "包").imported, 1);
    const auto sticker = library.ListByPack(library.Packs()[0].id, 1)[0];
    REQUIRE(library.AddTag(sticker.id, "害羞", stickers::TagSource::AiEmotion, false));
    REQUIRE(library.AddTag(sticker.id, "买东西", stickers::TagSource::AiScene, false));
    REQUIRE(library.AddTag(sticker.id, "早安", stickers::TagSource::Ocr, false));

    // 模型猜的情绪、场景未确认时不进打字联想，面板搜索能搜到；图中原文不受影响。
    REQUIRE(library.Query("害羞", 10).empty());
    REQUIRE(library.Query("买东西", 10).empty());
    REQUIRE_EQ(library.Search("害羞", 10).size(), static_cast<size_t>(1));
    REQUIRE_EQ(library.Query("早安", 10).size(), static_cast<size_t>(1));

    REQUIRE(library.SetTagConfirmed(sticker.id, "害羞", true));
    REQUIRE_EQ(library.Query("害羞", 10).size(), static_cast<size_t>(1));
}

TEST_CASE(sticker_emoji_bridge_links_synonyms_through_others_db)
{
    Workspace workspace("emoji");
    // 造一份最小的 others.db：同一个拼音键下两个 emoji，标签用其中一个就应召回到这张图。
    const fs::path others = workspace.file("others.db");
    sqlite3 *connection = nullptr;
    REQUIRE(sqlite3_open(test::Utf8(others).c_str(), &connection) == SQLITE_OK);
    const char *const sql = "CREATE TABLE emoji_pinyin(key TEXT,emoji TEXT,sort_order INTEGER);"
                            "INSERT INTO emoji_pinyin VALUES('wuyu','\xF0\x9F\x98\x85',10);"
                            "INSERT INTO emoji_pinyin VALUES('wuyu','\xF0\x9F\x98\x93',11);";
    REQUIRE(sqlite3_exec(connection, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(connection);

    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), others));
    const fs::path source = workspace.file("汗.png");
    WriteSyntheticPng(source, 80, 80, 0, 70, 70);
    REQUIRE_EQ(library.ImportFiles({source}, "包").imported, 1);
    const auto sticker = library.ListByPack(library.Packs()[0].id, 1)[0];

    // 图中只标了 😓，查询「无语」经 emoji 桥接上。
    REQUIRE(library.AddTag(sticker.id, "\xF0\x9F\x98\x93", stickers::TagSource::Emoji, true));
    const auto results = library.Query("无语", 10);
    REQUIRE_EQ(results.size(), static_cast<size_t>(1));
    REQUIRE_EQ(results[0].match, 0.7);
    // 拼音键同样能接上（wuyu）。
    REQUIRE_EQ(library.Query("wuyu", 10).size(), static_cast<size_t>(1));
}

TEST_CASE(sticker_record_pick_counts_picks_impressions_and_learns)
{
    Workspace workspace("learning");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path first = workspace.file("a.png");
    const fs::path second = workspace.file("b.png");
    const fs::path third = workspace.file("c.png");
    WriteSyntheticPng(first, 80, 80, 0, 15, 15);
    WriteSyntheticPng(second, 80, 80, 0, 90, 90);
    WriteSyntheticPng(third, 80, 80, 0, 170, 170);
    REQUIRE_EQ(library.ImportFiles({first, second, third}, "包").imported, 3);
    const auto all = library.ListByPack(library.Packs()[0].id, 10);
    REQUIRE_EQ(all.size(), static_cast<size_t>(3));
    const int64_t chosen = all[0].id;
    const std::vector<int64_t> shown{all[0].id, all[1].id, all[2].id};

    // 第一次选中：picks +1，另外两张 impressions +1，还没有 learned 标签。
    REQUIRE(library.RecordPick("绝了", chosen, shown));
    stickers::Sticker updated;
    REQUIRE(library.Get(chosen, &updated));
    REQUIRE_EQ(updated.use_count, 1);
    REQUIRE(updated.last_used_at > 0);
    REQUIRE(std::none_of(updated.tags.begin(), updated.tags.end(),
                         [](const stickers::Tag &tag) { return tag.source == stickers::TagSource::Learned; }));

    // 连续第 3 次：词被写成 learned 标签。
    REQUIRE(library.RecordPick("绝了", chosen, shown));
    REQUIRE(library.RecordPick("绝了", chosen, shown));
    REQUIRE(library.Get(chosen, &updated));
    const bool learned = std::any_of(updated.tags.begin(), updated.tags.end(), [](const stickers::Tag &tag) {
        return tag.source == stickers::TagSource::Learned && tag.text == "绝了";
    });
    REQUIRE(learned);
    REQUIRE_EQ(updated.use_count, 3);

    // 学出来的标签让这张图在没有手工标签时也能被召回。
    REQUIRE(library.Query("绝了", 10).size() == static_cast<size_t>(1));
    REQUIRE_EQ(library.Query("绝了", 10)[0].sticker.id, chosen);

    // 换一张选：连续计数断掉，前三里的第三张记一次 impressions（可以靠扣分间接观察）。
    REQUIRE(library.RecordPick("绝了", all[1].id, shown));
    REQUIRE(library.Get(all[1].id, &updated));
    REQUIRE_EQ(updated.use_count, 1);
}

TEST_CASE(sticker_index_sees_writes_from_another_instance)
{
    Workspace workspace("two-instances");
    stickers::StickerLibrary reader;
    REQUIRE(reader.Open(workspace.root(), {}));
    const fs::path source = workspace.file("x.png");
    WriteSyntheticPng(source, 80, 80, 0, 30, 30);

    // 第二个实例模拟设置进程：它写库，reader 应通过 data_version 看到。
    {
        stickers::StickerLibrary writer;
        REQUIRE(writer.Open(workspace.root(), {}));
        REQUIRE_EQ(writer.ImportFiles({source}, "设置导入").imported, 1);
        const auto sticker = writer.ListByPack(writer.Packs()[0].id, 1)[0];
        REQUIRE(writer.AddTag(sticker.id, "赞", stickers::TagSource::Manual, true));
    }
    REQUIRE_EQ(reader.Packs().size(), static_cast<size_t>(1));
    const auto found = reader.Query("赞", 10);
    REQUIRE_EQ(found.size(), static_cast<size_t>(1));
    REQUIRE_EQ(found[0].match, 1.0);

    // 反向：reader 这边也是同一个库，写进去的内容另一个实例查得到。
    REQUIRE(reader.SetFavorite(found[0].sticker.id, true));
    stickers::StickerLibrary third;
    REQUIRE(third.Open(workspace.root(), {}));
    stickers::Sticker sticker;
    REQUIRE(third.Get(found[0].sticker.id, &sticker));
    REQUIRE(sticker.favorite);
    REQUIRE_EQ(QueryColumn(workspace.root() / "stickers" / "stickers.db", "SELECT source FROM tag").size(),
               static_cast<size_t>(1));
}

TEST_CASE(sticker_reopen_keeps_the_library_usable)
{
    // 同一个实例再 Open 一次要能正常换目录（不能因为重复拿内部互斥而死锁）。
    Workspace workspace("reopen");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path source = workspace.file("again.png");
    WriteSyntheticPng(source, 80, 80, 0, 25, 25);
    REQUIRE_EQ(library.ImportFiles({source}, "包").imported, 1);

    const fs::path other = workspace.file("second");
    REQUIRE(library.Open(other, {}));
    REQUIRE(library.Packs().empty()); // 换到新目录，旧包不再可见
    REQUIRE_EQ(library.ImportFiles({source}, "包").imported, 1);
    REQUIRE_EQ(library.Packs().size(), static_cast<size_t>(1));
    library.Close();
    REQUIRE(!library.IsOpen());
}

TEST_CASE(sticker_pack_delete_removes_files_and_rows)
{
    Workspace workspace("delete");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path source = workspace.file("gone.png");
    WriteSyntheticPng(source, 80, 80, 0, 45, 45);
    REQUIRE_EQ(library.ImportFiles({source}, "临时包").imported, 1);
    const auto pack = library.Packs()[0];
    const auto sticker = library.ListByPack(pack.id, 1)[0];
    REQUIRE(library.AddTag(sticker.id, "删掉", stickers::TagSource::Manual, true));
    REQUIRE(library.RecordPick("删掉", sticker.id, {sticker.id}));
    REQUIRE(fs::exists(fs::u8path(sticker.path)));

    REQUIRE(library.DeletePack(pack.id));
    REQUIRE(library.Packs().empty());
    REQUIRE(!fs::exists(fs::u8path(sticker.path)));
    REQUIRE(!fs::exists(workspace.root() / "stickers" / "pack"));
    REQUIRE(QueryColumn(workspace.root() / "stickers" / "stickers.db", "SELECT id FROM sticker").empty());
    REQUIRE(QueryColumn(workspace.root() / "stickers" / "stickers.db", "SELECT text FROM tag").empty());
}

TEST_CASE(sticker_pack_sort_and_enabled_filter_recall)
{
    Workspace workspace("packs");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path a = workspace.file("a.png");
    const fs::path b = workspace.file("b.png");
    WriteSyntheticPng(a, 80, 80, 0, 20, 20);
    WriteSyntheticPng(b, 80, 80, 0, 200, 200);
    REQUIRE_EQ(library.ImportFiles({a}, "第一个").imported, 1);
    REQUIRE_EQ(library.ImportFiles({b}, "第二个").imported, 1);
    auto packs = library.Packs();
    REQUIRE_EQ(packs.size(), static_cast<size_t>(2));
    REQUIRE_EQ(packs[0].name, std::string("第一个"));

    // 倒序排：第一个包不再是第一个。
    REQUIRE(library.ReorderPacks({packs[1].id, packs[0].id}));
    packs = library.Packs();
    REQUIRE_EQ(packs[0].name, std::string("第二个"));

    // 停用的包里的图不再出现在联想里。
    const auto sticker = library.ListByPack(packs[0].id, 1)[0];
    REQUIRE(library.AddTag(sticker.id, "第一个", stickers::TagSource::Manual, true));
    REQUIRE_EQ(library.Query("第一个", 10).size(), static_cast<size_t>(1));
    REQUIRE(library.SetPackEnabled(packs[0].id, false));
    REQUIRE(library.Query("第一个", 10).empty());
}

// 分组栏要的包概况：每个包的首图取最早导入的那张，新导入不换图标；空包没有封面。
TEST_CASE(sticker_pack_covers_pick_the_first_image)
{
    Workspace workspace("pack_covers");
    stickers::StickerLibrary library;
    REQUIRE(library.Open(workspace.root(), {}));
    const fs::path first = workspace.file("first.png");
    const fs::path second = workspace.file("second.png");
    const fs::path other = workspace.file("other.png");
    WriteSyntheticPng(first, 80, 80, 0, 20, 20);
    WriteSyntheticPng(second, 60, 60, 0, 120, 120);
    WriteSyntheticPng(other, 40, 40, 0, 220, 220);
    REQUIRE_EQ(library.ImportFiles({first}, "第一个").imported, 1);
    REQUIRE_EQ(library.ImportFiles({second}, "第一个").imported, 1);
    REQUIRE_EQ(library.ImportFiles({other}, "第二个").imported, 1);

    const auto covers = library.PackCovers();
    REQUIRE_EQ(covers.size(), static_cast<size_t>(2));
    REQUIRE_EQ(covers[0].name, std::string("第一个"));
    REQUIRE_EQ(covers[0].sticker_count, 2);
    // REQUIRE_EQ 绑的是引用，ListByPack 的返回值要先用局部变量接住，否则比较的是已经销毁的临时量。
    const auto first_sticker = library.ListByPack(covers[0].pack_id, 1);
    REQUIRE_EQ(first_sticker.size(), static_cast<size_t>(1));
    REQUIRE_EQ(covers[0].cover_path, first_sticker[0].path);
    // 封面是包里最早导入的那张，后导入的图不会把它换掉。
    const auto both_stickers = library.ListByPack(covers[0].pack_id, 2);
    REQUIRE_EQ(both_stickers.size(), static_cast<size_t>(2));
    REQUIRE(covers[0].cover_path != both_stickers[1].path);
    REQUIRE(!covers[0].cover_path.empty());
    REQUIRE(covers[0].enabled);

    // 停用的包照样返回（面板自己筛），但要带上 enabled 状态。
    REQUIRE(library.SetPackEnabled(covers[1].pack_id, false));
    const auto after = library.PackCovers();
    REQUIRE_EQ(after.size(), static_cast<size_t>(2));
    REQUIRE(!after[1].enabled);
    REQUIRE_EQ(after[1].sticker_count, 1);
}
