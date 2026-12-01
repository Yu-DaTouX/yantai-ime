#include "stickers/sticker_library.h"

#include "stickers/sticker_image.h"
#include "engine/core/data_path.h"
#include "utils/common_utils.h"
#include "utils/hanzi_pinyin.h"

#include <cpp-pinyin/Pinyin.h>
#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <set>
#include <utility>

namespace stickers
{
namespace
{
// 学到 learned 标签需要的连续选择次数（设计稿第 5 节：连续三次在同一词下选中同一张）。
constexpr int kLearnedStreak = 3;
// impressions 到这个数还没被选中过就开始扣分。
constexpr int kImpressionPenaltyStart = 5;
constexpr double kImpressionPenaltyStep = 0.15;
constexpr double kImpressionPenaltyCap = 0.6;
// recency 的半衰期：一周前用过的记 0.5。
constexpr double kRecencyHalfLifeSeconds = 7.0 * 24 * 60 * 60;

// 命中度（设计稿第 5 节）。
constexpr double kMatchExact = 1.0;
constexpr double kMatchPinyin = 0.7;
constexpr double kMatchEmoji = 0.7;
constexpr double kMatchPrefix = 0.5;

const char *const kSchemaSql = R"sql(
CREATE TABLE IF NOT EXISTS pack(
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    name TEXT NOT NULL,
    dir TEXT NOT NULL UNIQUE,
    enabled INTEGER NOT NULL DEFAULT 1,
    sort INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS sticker(
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    pack_id INTEGER NOT NULL,
    file TEXT NOT NULL,
    sha256 TEXT NOT NULL UNIQUE,
    w INTEGER NOT NULL DEFAULT 0,
    h INTEGER NOT NULL DEFAULT 0,
    animated INTEGER NOT NULL DEFAULT 0,
    favorite INTEGER NOT NULL DEFAULT 0,
    created_at INTEGER NOT NULL DEFAULT 0,
    last_used_at INTEGER NOT NULL DEFAULT 0,
    use_count INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS tag(
    sticker_id INTEGER NOT NULL,
    text TEXT NOT NULL,
    pinyin TEXT NOT NULL DEFAULT '',
    initials TEXT NOT NULL DEFAULT '',
    source TEXT NOT NULL,
    confirmed INTEGER NOT NULL DEFAULT 0,
    weight REAL NOT NULL DEFAULT 1.0,
    PRIMARY KEY(sticker_id, text));
CREATE TABLE IF NOT EXISTS usage(
    term TEXT NOT NULL,
    sticker_id INTEGER NOT NULL,
    picks INTEGER NOT NULL DEFAULT 0,
    impressions INTEGER NOT NULL DEFAULT 0,
    blocked INTEGER NOT NULL DEFAULT 0,
    streak INTEGER NOT NULL DEFAULT 0,
    last_at INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY(term, sticker_id));
CREATE INDEX IF NOT EXISTS sticker_pack ON sticker(pack_id);
CREATE INDEX IF NOT EXISTS usage_sticker ON usage(sticker_id);
)sql";

// sqlite3_stmt 的 RAII 包装，够用就行。
class Statement
{
  public:
    Statement() = default;
    ~Statement()
    {
        if (statement_)
            sqlite3_finalize(statement_);
    }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    bool Prepare(sqlite3 *database, const char *sql)
    {
        return database != nullptr && sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) == SQLITE_OK &&
               statement_ != nullptr;
    }
    sqlite3_stmt *get() const
    {
        return statement_;
    }
    bool Step()
    {
        return sqlite3_step(statement_) == SQLITE_ROW;
    }
    bool Done()
    {
        return sqlite3_step(statement_) == SQLITE_DONE;
    }
    void Reset()
    {
        sqlite3_reset(statement_);
        sqlite3_clear_bindings(statement_);
    }
    void Bind(int index, const std::string &value)
    {
        sqlite3_bind_text(statement_, index, value.c_str(), -1, SQLITE_TRANSIENT);
    }
    void Bind(int index, int64_t value)
    {
        sqlite3_bind_int64(statement_, index, value);
    }
    void Bind(int index, double value)
    {
        sqlite3_bind_double(statement_, index, value);
    }

  private:
    sqlite3_stmt *statement_ = nullptr;
};

std::string Utf8(const std::filesystem::path &path)
{
    return metasequoia::path_to_utf8(path);
}

std::filesystem::path FromUtf8(const std::string &text)
{
    return metasequoia::path_from_utf8(text.c_str());
}

std::string TextColumn(sqlite3_stmt *statement, int column)
{
    const unsigned char *value = sqlite3_column_text(statement, column);
    return value ? reinterpret_cast<const char *>(value) : std::string();
}

// 查询词与标签文本共用这一份规范化：小写，去掉空白、引号、全角标点和顿号之类，
// 只留字母、数字、汉字和 emoji。
std::string Normalize(const std::string &text)
{
    std::string result;
    result.reserve(text.size());
    const auto *bytes = reinterpret_cast<const unsigned char *>(text.data());
    const std::size_t size = text.size();
    std::size_t index = 0;
    while (index < size)
    {
        const unsigned char byte = bytes[index];
        if (byte < 0x80)
        {
            if (byte >= 'a' && byte <= 'z')
                result.push_back(static_cast<char>(byte));
            else if (byte >= 'A' && byte <= 'Z')
                result.push_back(static_cast<char>(byte - 'A' + 'a'));
            else if (byte >= '0' && byte <= '9')
                result.push_back(static_cast<char>(byte));
            ++index;
            continue;
        }
        const std::size_t length = byte >= 0xF0 ? 4 : byte >= 0xE0 ? 3 : byte >= 0xC0 ? 2 : 1;
        if (index + length > size)
            break;
        const unsigned char second = bytes[index + 1];
        const bool punctuation = (length == 3 && byte == 0xEF && second == 0xBC) || // 全角标点
                                 (length == 3 && byte == 0xEF && second == 0xBD) || // 全角符号
                                 (length == 3 && byte == 0xE3 && second == 0x80);   // 、。〈之类
        if (!punctuation)
            result.append(text, index, length);
        index += length;
    }
    return result;
}

bool IsAscii(const std::string &text)
{
    return std::all_of(text.begin(), text.end(), [](unsigned char byte) { return byte < 0x80; });
}

std::size_t CharacterCount(const std::string &text)
{
    std::size_t count = 0;
    for (const unsigned char byte : text)
    {
        if ((byte & 0xC0) != 0x80)
            ++count;
    }
    return count;
}

std::string LowerAscii(const std::string &text)
{
    std::string lower;
    lower.reserve(text.size());
    for (const char character : text)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));
    return lower;
}

// 严格前缀：value 比 prefix 长，且以它开头。等长的就是「精确命中」，各算各的。
bool IsStrictPrefixOf(const std::string &prefix, const std::string &value)
{
    return value.size() > prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

// 包目录名只用 ASCII 安全字符；中文包名全部被滤掉时退回 "pack"。
std::string DirectoryName(const std::string &name)
{
    std::string safe;
    for (const char character : name)
    {
        const unsigned char byte = static_cast<unsigned char>(character);
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
            byte == '-' || byte == '_')
            safe.push_back(character);
    }
    return safe;
}

void AnnotateWithEngine(const std::string &text, std::string *pinyin, std::string *initials)
{
    // 纯 ASCII 的标签（英文词、缩写）没有汉字可注音，拼音与首字母都按小写文本本身记，
    // xian、x'an 之类的写法都能被同一个键搜到。
    if (IsAscii(text))
    {
        if (pinyin)
            *pinyin = LowerAscii(text);
        if (initials)
            *initials = LowerAscii(text);
        return;
    }
    std::string joined;
    std::string firsts;
    const auto append = [&](const std::string &syllable) {
        std::string letters;
        for (const char character : syllable)
        {
            const unsigned char byte = static_cast<unsigned char>(character);
            if ((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9'))
                letters.push_back(character);
            else if (byte >= 'A' && byte <= 'Z')
                letters.push_back(static_cast<char>(byte - 'A' + 'a'));
        }
        if (letters.empty())
            return;
        joined += letters;
        firsts.push_back(letters.front());
    };
    Pinyin::Pinyin *engine = HanziPinyin::Engine();
    if (engine != nullptr)
    {
        try
        {
            const auto results = engine->hanziToPinyin(text, Pinyin::ManTone::Style::NORMAL, Pinyin::Error::Default,
                                                       false, false, false);
            for (const auto &item : results)
                append(item.pinyin);
        }
        catch (...)
        {
            joined.clear();
            firsts.clear();
        }
    }
    // 词典缺失或全是英文时，拼音与首字母退回小写文本本身，照样能搜到。
    if (joined.empty())
        append(text);
    if (pinyin)
        *pinyin = joined;
    if (initials)
        *initials = firsts;
}
} // namespace

const char *TagSourceName(TagSource source)
{
    switch (source)
    {
    case TagSource::Manual:
        return "manual";
    case TagSource::Pack:
        return "pack";
    case TagSource::Ocr:
        return "ocr";
    case TagSource::Emoji:
        return "emoji";
    case TagSource::AiScene:
        return "ai_scene";
    case TagSource::AiEmotion:
        return "ai_emotion";
    case TagSource::Look:
        return "look";
    case TagSource::Learned:
        return "learned";
    }
    return "manual";
}

bool ParseTagSource(const std::string &name, TagSource *source)
{
    const std::pair<const char *, TagSource> sources[] = {
        {"manual", TagSource::Manual}, {"pack", TagSource::Pack},        {"ocr", TagSource::Ocr},
        {"emoji", TagSource::Emoji},   {"ai_scene", TagSource::AiScene}, {"ai_emotion", TagSource::AiEmotion},
        {"look", TagSource::Look},     {"learned", TagSource::Learned},
    };
    for (const auto &[text, value] : sources)
    {
        if (name == text)
        {
            if (source)
                *source = value;
            return true;
        }
    }
    return false;
}

double BaseWeight(TagSource source, bool confirmed)
{
    switch (source)
    {
    case TagSource::Manual:
        return 1.0;
    case TagSource::Pack:
    case TagSource::Ocr:
        return 0.8;
    case TagSource::Emoji:
        return 0.6;
    case TagSource::AiScene:
        return confirmed ? 0.9 : 0.4;
    case TagSource::AiEmotion:
        return confirmed ? 0.6 : 0.25;
    case TagSource::Look:
        return 0.0; // 只给面板搜索用，不参与联想
    case TagSource::Learned:
        return 0.7;
    }
    return 0.0;
}

void Annotate(const std::string &text, std::string *pinyin, std::string *initials)
{
    if (pinyin)
        pinyin->clear();
    if (initials)
        initials->clear();
    if (text.empty())
        return;
    AnnotateWithEngine(text, pinyin, initials);
}

StickerLibrary &StickerLibrary::Shared()
{
    static StickerLibrary library;
    return library;
}

StickerLibrary::~StickerLibrary()
{
    Close();
}

int64_t StickerLibrary::NowSeconds()
{
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

bool StickerLibrary::ExecuteLocked(const char *sql) const
{
    return db_ != nullptr && sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool StickerLibrary::Open(const std::filesystem::path &data_dir, const std::filesystem::path &others_db_path)
{
    std::lock_guard lock(mutex_);
    // 重新打开时先把上一条连接收拾掉；这里不能用公开的 Close，它自己还要再拿一次锁。
    if (open_ || db_ != nullptr)
        CloseLocked();
    if (data_dir.empty())
        return false;
    root_ = data_dir / L"stickers";
    others_db_path_ = others_db_path;
    std::error_code error;
    std::filesystem::create_directories(root_, error);
    if (error)
        return false;

    const std::string path = Utf8(root_ / L"stickers.db");
    if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK)
    {
        if (db_)
            sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }
    sqlite3_busy_timeout(db_, 3000);
    // WAL：设置进程写、Server 读，读不被写挡住。
    ExecuteLocked("PRAGMA journal_mode=WAL");
    if (!ExecuteLocked(kSchemaSql))
    {
        sqlite3_close(db_);
        db_ = nullptr;
        return false;
    }
    open_ = true;
    data_version_ = -1;
    LoadEmojiBridgeLocked();
    RebuildIndexLocked();
    return true;
}

void StickerLibrary::Close()
{
    std::lock_guard lock(mutex_);
    CloseLocked();
}

void StickerLibrary::CloseLocked()
{
    if (db_)
    {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    open_ = false;
    packs_.clear();
    stickers_.clear();
    index_by_id_.clear();
    by_text_.clear();
    by_pinyin_.clear();
    by_initials_.clear();
    usage_.clear();
    emoji_by_pinyin_.clear();
    emoji_bridge_loaded_ = false;
    data_version_ = -1;
}

bool StickerLibrary::IsOpen() const
{
    std::lock_guard lock(mutex_);
    return open_ && db_ != nullptr;
}

void StickerLibrary::LoadEmojiBridgeLocked()
{
    emoji_by_pinyin_.clear();
    emoji_bridge_loaded_ = true;
    std::error_code error;
    if (others_db_path_.empty() || !std::filesystem::exists(others_db_path_, error))
        return;
    sqlite3 *database = nullptr;
    const std::string path = Utf8(others_db_path_);
    if (sqlite3_open_v2(path.c_str(), &database, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
    {
        if (database)
            sqlite3_close(database);
        return;
    }
    Statement statement;
    // key 可能是 xiaolian / xiao'lian / xl / laugh，去掉引号就是可查的拼音串。
    if (statement.Prepare(database, "SELECT key,emoji FROM emoji_pinyin"))
    {
        while (statement.Step())
        {
            std::string key = Normalize(TextColumn(statement.get(), 0));
            const std::string emoji = TextColumn(statement.get(), 1);
            if (key.empty() || emoji.empty())
                continue;
            auto &entries = emoji_by_pinyin_[key];
            if (std::find(entries.begin(), entries.end(), emoji) == entries.end())
                entries.push_back(emoji);
        }
    }
    sqlite3_close(database);
}

void StickerLibrary::RebuildIndexLocked() const
{
    packs_.clear();
    stickers_.clear();
    index_by_id_.clear();
    by_text_.clear();
    by_pinyin_.clear();
    by_initials_.clear();
    usage_.clear();
    if (db_ == nullptr)
        return;

    Statement pack_statement;
    if (pack_statement.Prepare(db_, "SELECT id,name,dir,enabled,sort FROM pack ORDER BY sort,id"))
    {
        while (pack_statement.Step())
        {
            Pack pack;
            pack.id = sqlite3_column_int64(pack_statement.get(), 0);
            pack.name = TextColumn(pack_statement.get(), 1);
            pack.dir = TextColumn(pack_statement.get(), 2);
            pack.enabled = sqlite3_column_int(pack_statement.get(), 3) != 0;
            pack.sort = sqlite3_column_int(pack_statement.get(), 4);
            packs_.push_back(std::move(pack));
        }
    }

    Statement sticker_statement;
    if (sticker_statement.Prepare(db_, "SELECT id,pack_id,file,sha256,w,h,animated,favorite,created_at,last_used_at,"
                                       "use_count FROM sticker ORDER BY id"))
    {
        while (sticker_statement.Step())
        {
            Sticker sticker;
            sticker.id = sqlite3_column_int64(sticker_statement.get(), 0);
            sticker.pack_id = sqlite3_column_int64(sticker_statement.get(), 1);
            sticker.file = TextColumn(sticker_statement.get(), 2);
            sticker.sha256 = TextColumn(sticker_statement.get(), 3);
            sticker.width = sqlite3_column_int(sticker_statement.get(), 4);
            sticker.height = sqlite3_column_int(sticker_statement.get(), 5);
            sticker.animated = sqlite3_column_int(sticker_statement.get(), 6) != 0;
            sticker.favorite = sqlite3_column_int(sticker_statement.get(), 7) != 0;
            sticker.created_at = sqlite3_column_int64(sticker_statement.get(), 8);
            sticker.last_used_at = sqlite3_column_int64(sticker_statement.get(), 9);
            sticker.use_count = sqlite3_column_int(sticker_statement.get(), 10);
            index_by_id_[sticker.id] = stickers_.size();
            stickers_.push_back(std::move(sticker));
        }
    }
    for (auto &pack : packs_)
    {
        for (auto &sticker : stickers_)
        {
            if (sticker.pack_id != pack.id)
                continue;
            sticker.pack_name = pack.name;
            sticker.path = Utf8(root_ / FromUtf8(pack.dir) / FromUtf8(sticker.file));
            ++pack.sticker_count;
        }
    }

    Statement tag_statement;
    if (tag_statement.Prepare(db_, "SELECT sticker_id,text,pinyin,initials,source,confirmed,weight FROM tag"))
    {
        while (tag_statement.Step())
        {
            const auto found = index_by_id_.find(sqlite3_column_int64(tag_statement.get(), 0));
            if (found == index_by_id_.end())
                continue;
            Tag tag;
            tag.text = TextColumn(tag_statement.get(), 1);
            tag.pinyin = TextColumn(tag_statement.get(), 2);
            tag.initials = TextColumn(tag_statement.get(), 3);
            ParseTagSource(TextColumn(tag_statement.get(), 4), &tag.source);
            tag.confirmed = sqlite3_column_int(tag_statement.get(), 5) != 0;
            tag.weight = sqlite3_column_double(tag_statement.get(), 6);
            const size_t sticker_index = found->second;
            Sticker &sticker = stickers_[sticker_index];
            const TagRef ref{sticker_index, sticker.tags.size()};
            by_text_[Normalize(tag.text)].push_back(ref);
            if (!tag.pinyin.empty())
                by_pinyin_[tag.pinyin].push_back(ref);
            if (!tag.initials.empty())
                by_initials_[tag.initials].push_back(ref);
            sticker.tags.push_back(std::move(tag));
        }
    }

    Statement usage_statement;
    if (usage_statement.Prepare(db_, "SELECT term,sticker_id,picks,impressions,blocked,streak,last_at FROM usage"))
    {
        while (usage_statement.Step())
        {
            UsageRow row;
            const std::string term = TextColumn(usage_statement.get(), 0);
            const int64_t sticker_id = sqlite3_column_int64(usage_statement.get(), 1);
            row.picks = sqlite3_column_int(usage_statement.get(), 2);
            row.impressions = sqlite3_column_int(usage_statement.get(), 3);
            row.blocked = sqlite3_column_int(usage_statement.get(), 4) != 0;
            row.streak = sqlite3_column_int(usage_statement.get(), 5);
            row.last_at = sqlite3_column_int64(usage_statement.get(), 6);
            usage_[{term, sticker_id}] = row;
        }
    }

    Statement version_statement;
    data_version_ = -1;
    if (version_statement.Prepare(db_, "PRAGMA data_version") && version_statement.Step())
        data_version_ = sqlite3_column_int64(version_statement.get(), 0);
}

void StickerLibrary::RefreshIndexIfChangedLocked() const
{
    if (!open_ || db_ == nullptr)
        return;
    // 另一个连接（设置进程、或进程里的另一个实例）提交过事务时 data_version 会变，
    // 这时整体重建内存索引——几千张图的规模重建一次是毫秒级。
    Statement statement;
    int64_t version = data_version_;
    if (statement.Prepare(db_, "PRAGMA data_version") && statement.Step())
        version = sqlite3_column_int64(statement.get(), 0);
    if (version != data_version_)
        RebuildIndexLocked();
}

std::vector<Pack> StickerLibrary::Packs() const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    return packs_;
}

std::vector<PackCover> StickerLibrary::PackCovers() const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    std::vector<PackCover> covers;
    covers.reserve(packs_.size());
    for (const auto &pack : packs_)
    {
        PackCover cover;
        cover.pack_id = pack.id;
        cover.name = pack.name;
        cover.enabled = pack.enabled;
        cover.sticker_count = pack.sticker_count;
        // stickers_ 按 id 升序，第一张命中这个包的就是最早导入的一张。
        for (const auto &sticker : stickers_)
        {
            if (sticker.pack_id == pack.id)
            {
                cover.cover_path = sticker.path;
                break;
            }
        }
        covers.push_back(std::move(cover));
    }
    return covers;
}

bool StickerLibrary::WriteUsageLocked(const std::string &term, int64_t sticker_id, const UsageRow &row) const
{
    Statement statement;
    if (!statement.Prepare(db_, "INSERT INTO usage(term,sticker_id,picks,impressions,blocked,streak,last_at) "
                                "VALUES(?1,?2,?3,?4,?5,?6,?7) ON CONFLICT(term,sticker_id) DO UPDATE SET "
                                "picks=?3,impressions=?4,blocked=?5,streak=?6,last_at=?7"))
        return false;
    statement.Bind(1, term);
    statement.Bind(2, sticker_id);
    statement.Bind(3, static_cast<int64_t>(row.picks));
    statement.Bind(4, static_cast<int64_t>(row.impressions));
    statement.Bind(5, static_cast<int64_t>(row.blocked ? 1 : 0));
    statement.Bind(6, static_cast<int64_t>(row.streak));
    statement.Bind(7, row.last_at);
    return statement.Done();
}

StickerLibrary::ImportResult StickerLibrary::ImportFolder(const std::filesystem::path &folder)
{
    ImportResult result;
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error))
    {
        result.error = "不是文件夹";
        return result;
    }
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(folder, error))
    {
        if (entry.is_regular_file(error) && image::IsSupportedFile(entry.path()))
            files.push_back(entry.path());
    }
    return ImportFiles(files, Utf8(folder.filename()));
}

StickerLibrary::ImportResult StickerLibrary::ImportFiles(const std::vector<std::filesystem::path> &files,
                                                         const std::string &pack_name)
{
    ImportResult result;
    if (files.empty())
        return result;
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
    {
        result.error = "表情库没有打开";
        return result;
    }
    RefreshIndexIfChangedLocked();

    const std::string name = pack_name.empty() ? std::string("导入") : pack_name;
    int64_t pack_id = 0;
    std::string directory;
    for (const auto &pack : packs_)
    {
        if (pack.name == name)
        {
            pack_id = pack.id;
            directory = pack.dir;
            break;
        }
    }
    if (pack_id == 0)
    {
        const std::string base = DirectoryName(name).empty() ? std::string("pack") : DirectoryName(name);
        directory = base;
        for (int suffix = 2;
             std::any_of(packs_.begin(), packs_.end(),
                         [&](const Pack &pack) { return LowerAscii(pack.dir) == LowerAscii(directory); });
             ++suffix)
        {
            directory = base + "-" + std::to_string(suffix);
        }
        Statement statement;
        if (!statement.Prepare(db_, "INSERT INTO pack(name,dir,enabled,sort) VALUES(?1,?2,1,?3)"))
        {
            result.error = sqlite3_errmsg(db_);
            return result;
        }
        statement.Bind(1, name);
        statement.Bind(2, directory);
        statement.Bind(3, static_cast<int64_t>(packs_.empty() ? 0 : packs_.back().sort + 1));
        if (!statement.Done())
        {
            result.error = sqlite3_errmsg(db_);
            return result;
        }
        pack_id = sqlite3_last_insert_rowid(db_);
    }
    result.pack_id = pack_id;

    const std::filesystem::path pack_directory = root_ / FromUtf8(directory);
    std::error_code error;
    std::filesystem::create_directories(pack_directory, error);
    if (error)
    {
        result.error = "无法创建表情包目录";
        return result;
    }

    std::set<std::string> known_hashes;
    std::set<std::string> used_names;
    for (const auto &sticker : stickers_)
    {
        known_hashes.insert(sticker.sha256);
        used_names.insert(LowerAscii(Utf8(FromUtf8(sticker.file).stem())));
    }

    const int64_t now = NowSeconds();
    for (const auto &file : files)
    {
        if (!image::IsSupportedFile(file))
        {
            ++result.failed;
            continue;
        }
        const std::string sha256 = image::Sha256File(file);
        if (sha256.empty())
        {
            ++result.failed;
            continue;
        }
        if (known_hashes.count(sha256) != 0)
        {
            ++result.skipped;
            continue;
        }
        const std::string stem = Utf8(file.stem());
        const std::string base = stem.empty() ? std::string("sticker") : stem;
        std::string candidate = base;
        for (int suffix = 2; used_names.count(LowerAscii(candidate)) != 0; ++suffix)
            candidate = base + "-" + std::to_string(suffix);

        image::Saved saved;
        std::string reason;
        if (!image::SaveImport(file, pack_directory, candidate, &saved, &reason))
        {
            ++result.failed;
            continue;
        }
        Statement statement;
        if (!statement.Prepare(db_, "INSERT INTO sticker(pack_id,file,sha256,w,h,animated,created_at) "
                                    "VALUES(?1,?2,?3,?4,?5,?6,?7)"))
        {
            ++result.failed;
            continue;
        }
        statement.Bind(1, pack_id);
        statement.Bind(2, saved.file);
        statement.Bind(3, sha256);
        statement.Bind(4, static_cast<int64_t>(saved.width));
        statement.Bind(5, static_cast<int64_t>(saved.height));
        statement.Bind(6, static_cast<int64_t>(saved.animated ? 1 : 0));
        statement.Bind(7, now);
        if (!statement.Done())
        {
            // 另一个包已经收过同一张图：把刚复制进来的文件退回。
            std::filesystem::remove(pack_directory / FromUtf8(saved.file), error);
            ++result.skipped;
            continue;
        }
        known_hashes.insert(sha256);
        used_names.insert(LowerAscii(candidate));
        ++result.imported;
    }
    RebuildIndexLocked();
    return result;
}

bool StickerLibrary::SetPackEnabled(int64_t pack_id, bool enabled)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    Statement statement;
    if (!statement.Prepare(db_, "UPDATE pack SET enabled=?2 WHERE id=?1"))
        return false;
    statement.Bind(1, pack_id);
    statement.Bind(2, static_cast<int64_t>(enabled ? 1 : 0));
    if (!statement.Done())
        return false;
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::ReorderPacks(const std::vector<int64_t> &pack_ids)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    Statement statement;
    if (!statement.Prepare(db_, "UPDATE pack SET sort=?2 WHERE id=?1"))
        return false;
    int sort = 0;
    for (const int64_t pack_id : pack_ids)
    {
        statement.Reset();
        statement.Bind(1, pack_id);
        statement.Bind(2, static_cast<int64_t>(sort++));
        if (!statement.Done())
            return false;
    }
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::DeletePack(int64_t pack_id)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    std::string directory;
    for (const auto &pack : packs_)
    {
        if (pack.id == pack_id)
            directory = pack.dir;
    }
    if (directory.empty())
        return false;

    ExecuteLocked("BEGIN IMMEDIATE");
    const char *const statements[] = {
        "DELETE FROM tag WHERE sticker_id IN (SELECT id FROM sticker WHERE pack_id=?1)",
        "DELETE FROM usage WHERE sticker_id IN (SELECT id FROM sticker WHERE pack_id=?1)",
        "DELETE FROM sticker WHERE pack_id=?1",
        "DELETE FROM pack WHERE id=?1",
    };
    for (const char *sql : statements)
    {
        Statement statement;
        if (!statement.Prepare(db_, sql))
        {
            ExecuteLocked("ROLLBACK");
            return false;
        }
        statement.Bind(1, pack_id);
        if (!statement.Done())
        {
            ExecuteLocked("ROLLBACK");
            return false;
        }
    }
    ExecuteLocked("COMMIT");
    std::error_code error;
    std::filesystem::remove_all(root_ / FromUtf8(directory), error);
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::SetFavorite(int64_t sticker_id, bool favorite)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    Statement statement;
    if (!statement.Prepare(db_, "UPDATE sticker SET favorite=?2 WHERE id=?1"))
        return false;
    statement.Bind(1, sticker_id);
    statement.Bind(2, static_cast<int64_t>(favorite ? 1 : 0));
    if (!statement.Done() || sqlite3_changes(db_) == 0)
        return false;
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::DeleteSticker(int64_t sticker_id)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    std::filesystem::path file;
    for (const auto &sticker : stickers_)
    {
        if (sticker.id == sticker_id)
            file = FromUtf8(sticker.path);
    }
    if (file.empty())
        return false;

    ExecuteLocked("BEGIN IMMEDIATE");
    for (const char *sql : {"DELETE FROM tag WHERE sticker_id=?1", "DELETE FROM usage WHERE sticker_id=?1",
                            "DELETE FROM sticker WHERE id=?1"})
    {
        Statement statement;
        if (!statement.Prepare(db_, sql))
        {
            ExecuteLocked("ROLLBACK");
            return false;
        }
        statement.Bind(1, sticker_id);
        if (!statement.Done())
        {
            ExecuteLocked("ROLLBACK");
            return false;
        }
    }
    ExecuteLocked("COMMIT");
    std::error_code error;
    std::filesystem::remove(file, error);
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::Get(int64_t sticker_id, Sticker *sticker) const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    const auto found = index_by_id_.find(sticker_id);
    if (found == index_by_id_.end())
        return false;
    if (sticker)
        *sticker = stickers_[found->second];
    return true;
}

bool StickerLibrary::AddTag(int64_t sticker_id, const std::string &text, TagSource source, bool confirmed)
{
    if (Normalize(text).empty())
        return false;
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    RefreshIndexIfChangedLocked();
    if (index_by_id_.find(sticker_id) == index_by_id_.end())
        return false;
    std::string pinyin;
    std::string initials;
    Annotate(text, &pinyin, &initials);
    // 同一个 (图, 文本) 只留一条：再次标注就是更新来源与权重。
    Statement statement;
    if (!statement.Prepare(db_, "INSERT INTO tag(sticker_id,text,pinyin,initials,source,confirmed,weight) "
                                "VALUES(?1,?2,?3,?4,?5,?6,?7) ON CONFLICT(sticker_id,text) DO UPDATE SET "
                                "source=?5,confirmed=?6,weight=?7,pinyin=?3,initials=?4"))
        return false;
    statement.Bind(1, sticker_id);
    statement.Bind(2, text);
    statement.Bind(3, pinyin);
    statement.Bind(4, initials);
    statement.Bind(5, std::string(TagSourceName(source)));
    statement.Bind(6, static_cast<int64_t>(confirmed ? 1 : 0));
    statement.Bind(7, BaseWeight(source, confirmed));
    if (!statement.Done())
        return false;
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::RenameTag(int64_t sticker_id, const std::string &old_text, const std::string &new_text)
{
    if (Normalize(new_text).empty())
        return false;
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    std::string pinyin;
    std::string initials;
    Annotate(new_text, &pinyin, &initials);
    Statement statement;
    if (!statement.Prepare(db_, "UPDATE tag SET text=?3,pinyin=?4,initials=?5 WHERE sticker_id=?1 AND text=?2"))
        return false;
    statement.Bind(1, sticker_id);
    statement.Bind(2, old_text);
    statement.Bind(3, new_text);
    statement.Bind(4, pinyin);
    statement.Bind(5, initials);
    if (!statement.Done() || sqlite3_changes(db_) == 0)
        return false;
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::SetTagConfirmed(int64_t sticker_id, const std::string &text, bool confirmed)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    RefreshIndexIfChangedLocked();
    const auto found = index_by_id_.find(sticker_id);
    if (found == index_by_id_.end())
        return false;
    TagSource source = TagSource::Manual;
    bool matched = false;
    for (const auto &tag : stickers_[found->second].tags)
    {
        if (tag.text == text)
        {
            source = tag.source;
            matched = true;
        }
    }
    if (!matched)
        return false;
    // 确认后按设计稿第 4 节抬权重（ai_scene 0.4 → 0.9，ai_emotion 0.25 → 0.6），取消确认再落回原值。
    Statement statement;
    if (!statement.Prepare(db_, "UPDATE tag SET confirmed=?3,weight=?4 WHERE sticker_id=?1 AND text=?2"))
        return false;
    statement.Bind(1, sticker_id);
    statement.Bind(2, text);
    statement.Bind(3, static_cast<int64_t>(confirmed ? 1 : 0));
    statement.Bind(4, BaseWeight(source, confirmed));
    if (!statement.Done())
        return false;
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::RemoveTag(int64_t sticker_id, const std::string &text)
{
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    Statement statement;
    if (!statement.Prepare(db_, "DELETE FROM tag WHERE sticker_id=?1 AND text=?2"))
        return false;
    statement.Bind(1, sticker_id);
    statement.Bind(2, text);
    if (!statement.Done() || sqlite3_changes(db_) == 0)
        return false;
    RebuildIndexLocked();
    return true;
}

// 库里的排序：包 sort → 导入时间倒序 → id 倒序；Recent 先按最后使用时间。
// List / Page 共用这一份，分页才和整表顺序完全一致。
std::vector<size_t> StickerLibrary::OrderedIndicesLocked(Filter filter) const
{
    const auto pack_sort = [this](int64_t pack_id) {
        for (const auto &pack : packs_)
            if (pack.id == pack_id)
                return pack.sort;
        return 0;
    };
    std::vector<size_t> order(stickers_.size());
    for (size_t index = 0; index < stickers_.size(); ++index)
        order[index] = index;

    std::stable_sort(order.begin(), order.end(), [&](size_t left, size_t right) {
        const Sticker &a = stickers_[left];
        const Sticker &b = stickers_[right];
        if (filter == Filter::Recent && a.last_used_at != b.last_used_at)
            return a.last_used_at > b.last_used_at;
        const int sort_a = pack_sort(a.pack_id);
        const int sort_b = pack_sort(b.pack_id);
        if (sort_a != sort_b)
            return sort_a < sort_b;
        if (a.created_at != b.created_at)
            return a.created_at > b.created_at;
        return a.id > b.id;
    });
    return order;
}

bool StickerLibrary::InFilter(const Sticker &sticker, Filter filter) const
{
    if (filter == Filter::Favorites)
        return sticker.favorite;
    if (filter == Filter::Unconfirmed)
        return std::any_of(sticker.tags.begin(), sticker.tags.end(), [](const Tag &tag) { return !tag.confirmed; });
    return true;
}

std::vector<Sticker> StickerLibrary::List(Filter filter, size_t limit) const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    const std::vector<size_t> order = OrderedIndicesLocked(filter);

    std::vector<Sticker> result;
    result.reserve(std::min(limit, stickers_.size()));
    for (const size_t index : order)
    {
        if (result.size() >= limit)
            break;
        const Sticker &sticker = stickers_[index];
        if (!InFilter(sticker, filter))
            continue;
        result.push_back(sticker);
    }
    return result;
}

std::vector<Sticker> StickerLibrary::Page(Filter filter, int64_t pack_id, size_t offset, size_t limit) const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    std::vector<Sticker> result;
    if (limit == 0)
        return result;
    const std::vector<size_t> order = OrderedIndicesLocked(filter);
    result.reserve(std::min(limit, stickers_.size()));
    size_t skipped = 0;
    for (const size_t index : order)
    {
        const Sticker &sticker = stickers_[index];
        if (pack_id != 0 && sticker.pack_id != pack_id)
            continue;
        if (!InFilter(sticker, filter))
            continue;
        if (skipped < offset)
        {
            ++skipped;
            continue;
        }
        result.push_back(sticker);
        if (result.size() >= limit)
            break;
    }
    return result;
}

size_t StickerLibrary::Count(Filter filter, int64_t pack_id) const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    size_t count = 0;
    for (const auto &sticker : stickers_)
    {
        if (pack_id != 0 && sticker.pack_id != pack_id)
            continue;
        if (InFilter(sticker, filter))
            ++count;
    }
    return count;
}

std::vector<Sticker> StickerLibrary::ListByPack(int64_t pack_id, size_t limit) const
{
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    std::vector<Sticker> result;
    for (const auto &sticker : stickers_)
    {
        if (result.size() >= limit)
            break;
        if (sticker.pack_id == pack_id)
            result.push_back(sticker);
    }
    return result;
}

void StickerLibrary::CollectMatchesLocked(const std::string &query, bool panel_search,
                                          std::map<size_t, Match> *out) const
{
    // 一张图可能被多个标签命中，取「权重 × 命中度」最高的那个作为它的分数来源。
    const auto consider = [&](const TagRef &ref, double match) {
        const Tag &tag = stickers_[ref.sticker].tags[ref.tag];
        double weight = tag.weight;
        if (tag.source == TagSource::Look)
        {
            // look 标签只给面板搜索用（设计稿第 4 节）：联想里完全不参与，
            // 搜索时按 1.0 算——它的基础权重 0 只是为了把自己挡在联想之外。
            if (!panel_search)
                return;
            weight = 1.0;
        }
        else if (!panel_search && !tag.confirmed &&
                 (tag.source == TagSource::AiEmotion || tag.source == TagSource::AiScene))
        {
            // 模型推测的情绪、场景没经过用户确认前不参与打字联想：2B 小模型给大半图片都打上
            // 「害羞」「期待」，直接参与会让这些常用词一打就冒出一堆不相干的图。面板搜索仍能搜到。
            return;
        }
        const double value = weight * match;
        if (value <= 0.0)
            return;
        Match &entry = (*out)[ref.sticker];
        if (value > entry.weight * entry.match || entry.match == 0.0)
            entry = {match, weight, tag.text};
    };
    const auto consider_table = [&](const std::map<std::string, std::vector<TagRef>> &table, const std::string &key,
                                    double match) {
        if (key.empty())
            return;
        const auto hit = table.find(key);
        if (hit == table.end())
            return;
        for (const auto &ref : hit->second)
            consider(ref, match);
    };

    // 精确命中：标签规范化后与查询词完全相同。
    consider_table(by_text_, query, kMatchExact);

    // 拼音与首字母命中。查询词本身可能就是拼音串（用户直接打全拼），这时直接查拼音表；
    // 是中文时先算它的拼音，再撞标签的拼音。
    std::string query_pinyin;
    std::string query_initials;
    if (!IsAscii(query))
        Annotate(query, &query_pinyin, &query_initials);
    consider_table(by_pinyin_, query_pinyin, kMatchPinyin);
    consider_table(by_initials_, query_initials, kMatchPinyin);
    if (IsAscii(query))
    {
        // 拼音串直接查（xiangle）。首字母在打字联想里太宽（xl 会命中一大片），只给面板搜索。
        consider_table(by_pinyin_, query, kMatchPinyin);
        if (panel_search)
            consider_table(by_initials_, query, kMatchPinyin);
    }

    // emoji 桥：others.db 的 emoji_pinyin 把同一组近义词接在同一个拼音键上，
    // 标签正好是这些 emoji 的图被召回。
    for (const std::string &key : {query, query_pinyin, query_initials})
    {
        if (key.empty())
            continue;
        const auto bridge = emoji_by_pinyin_.find(key);
        if (bridge == emoji_by_pinyin_.end())
            continue;
        for (const std::string &emoji : bridge->second)
            consider_table(by_text_, Normalize(emoji), kMatchEmoji);
    }

    // 前缀命中：至少两个字。文本按汉字前缀，拼音按拼音前缀。
    if (CharacterCount(query) >= 2)
    {
        // 用 upper_bound 跳过「恰好等于查询词」的那条（那是精确命中，已经算过了），
        // 否则循环会在它身上判成非前缀而立刻结束。
        for (auto it = by_text_.upper_bound(query); it != by_text_.end() && IsStrictPrefixOf(query, it->first); ++it)
            for (const auto &ref : it->second)
                consider(ref, kMatchPrefix);
    }
    if (query_pinyin.size() >= 2)
    {
        for (auto it = by_pinyin_.upper_bound(query_pinyin);
             it != by_pinyin_.end() && IsStrictPrefixOf(query_pinyin, it->first); ++it)
            for (const auto &ref : it->second)
                consider(ref, kMatchPrefix);
    }
}

std::vector<ScoredSticker> StickerLibrary::RankLocked(const std::string &query, size_t limit, bool panel_search) const
{
    std::vector<ScoredSticker> results;
    if (query.empty() || limit == 0)
        return results;

    std::map<size_t, Match> matches;
    CollectMatchesLocked(query, panel_search, &matches);
    const double now = static_cast<double>(NowSeconds());

    for (const auto &[index, match] : matches)
    {
        const Sticker &sticker = stickers_[index];
        bool enabled = true;
        for (const auto &pack : packs_)
        {
            if (pack.id == sticker.pack_id)
            {
                enabled = pack.enabled;
                break;
            }
        }
        if (!enabled)
            continue;

        ScoredSticker scored;
        scored.match = match.match;
        scored.matched_tag = match.tag;
        scored.score = match.weight * match.match;
        if (!panel_search)
        {
            const auto usage = usage_.find({query, sticker.id});
            const UsageRow row = usage == usage_.end() ? UsageRow{} : usage->second;
            if (row.blocked)
                continue;
            scored.score += 0.5 * std::log2(1.0 + static_cast<double>(row.picks));
            if (sticker.last_used_at > 0)
            {
                const double age = std::max(0.0, now - static_cast<double>(sticker.last_used_at));
                scored.score += 0.1 * std::pow(0.5, age / kRecencyHalfLifeSeconds);
            }
            if (sticker.favorite)
                scored.score += 0.05;
            // impressions 够多却一次没被选中：逐步扣分。
            if (row.impressions >= kImpressionPenaltyStart && row.picks == 0)
            {
                scored.score -= std::min(kImpressionPenaltyCap,
                                         kImpressionPenaltyStep * (row.impressions - kImpressionPenaltyStart + 1));
            }
        }
        scored.sticker = sticker;
        results.push_back(std::move(scored));
    }
    std::stable_sort(results.begin(), results.end(), [](const ScoredSticker &left, const ScoredSticker &right) {
        if (left.score != right.score)
            return left.score > right.score;
        return left.sticker.id < right.sticker.id;
    });
    if (results.size() > limit)
        results.resize(limit);
    return results;
}

std::vector<ScoredSticker> StickerLibrary::Query(const std::string &term_utf8, size_t limit) const
{
    const std::string query = Normalize(term_utf8);
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    return RankLocked(query, limit, false);
}

std::vector<ScoredSticker> StickerLibrary::Search(const std::string &query, size_t limit) const
{
    const std::string normalized = Normalize(query);
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    return RankLocked(normalized, limit, true);
}

std::vector<ScoredSticker> StickerLibrary::Recent(size_t limit) const
{
    std::vector<ScoredSticker> result;
    for (auto &sticker : List(Filter::Recent, limit))
    {
        ScoredSticker scored;
        scored.score = static_cast<double>(sticker.last_used_at);
        scored.sticker = std::move(sticker);
        result.push_back(std::move(scored));
    }
    return result;
}

std::vector<ScoredSticker> StickerLibrary::Favorites(size_t limit) const
{
    std::vector<ScoredSticker> result;
    for (auto &sticker : List(Filter::Favorites, limit))
    {
        ScoredSticker scored;
        scored.score = 0.05; // 排序里的 favorite 加成
        scored.sticker = std::move(sticker);
        result.push_back(std::move(scored));
    }
    return result;
}

std::vector<int64_t> StickerLibrary::BlockedForTerm(const std::string &term_utf8) const
{
    const std::string term = Normalize(term_utf8);
    std::vector<int64_t> blocked;
    if (term.empty())
        return blocked;
    std::lock_guard lock(mutex_);
    RefreshIndexIfChangedLocked();
    for (const auto &[key, row] : usage_)
    {
        if (row.blocked && key.first == term)
            blocked.push_back(key.second);
    }
    return blocked;
}

bool StickerLibrary::RecordPick(const std::string &term_utf8, int64_t sticker_id, const std::vector<int64_t> &shown_ids)
{
    const std::string term = Normalize(term_utf8);
    if (term.empty())
        return false;
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    RefreshIndexIfChangedLocked();
    if (index_by_id_.find(sticker_id) == index_by_id_.end())
        return false;
    const int64_t now = NowSeconds();

    UsageRow row = usage_[{term, sticker_id}];
    ++row.picks;
    ++row.streak;
    row.last_at = now;
    if (!WriteUsageLocked(term, sticker_id, row))
        return false;

    // 前三里没被选中的：展示过，但用户没采用。
    for (size_t index = 0; index < shown_ids.size() && index < 3; ++index)
    {
        const int64_t shown = shown_ids[index];
        if (shown == sticker_id || index_by_id_.find(shown) == index_by_id_.end())
            continue;
        UsageRow other = usage_[{term, shown}];
        ++other.impressions;
        other.last_at = now;
        WriteUsageLocked(term, shown, other);
    }
    // 这个词下选了别的图：其它图的连续计数断掉。
    {
        Statement statement;
        if (statement.Prepare(db_, "UPDATE usage SET streak=0 WHERE term=?1 AND sticker_id<>?2"))
        {
            statement.Bind(1, term);
            statement.Bind(2, sticker_id);
            statement.Done();
        }
    }
    {
        Statement statement;
        if (statement.Prepare(db_, "UPDATE sticker SET use_count=use_count+1,last_used_at=?2 WHERE id=?1"))
        {
            statement.Bind(1, sticker_id);
            statement.Bind(2, now);
            statement.Done();
        }
    }
    if (row.streak >= kLearnedStreak)
    {
        // 连续三次在同一词下选中它：把词写成 learned 标签（重复写入是幂等的）。
        // 原词用规范化之后的形态，免得「绝了」和「绝了！」学成两条。
        std::string pinyin;
        std::string initials;
        Annotate(term, &pinyin, &initials);
        Statement statement;
        if (statement.Prepare(db_, "INSERT INTO tag(sticker_id,text,pinyin,initials,source,confirmed,weight) "
                                   "VALUES(?1,?2,?3,?4,'learned',0,?5) ON CONFLICT(sticker_id,text) DO NOTHING"))
        {
            statement.Bind(1, sticker_id);
            statement.Bind(2, term);
            statement.Bind(3, pinyin);
            statement.Bind(4, initials);
            statement.Bind(5, BaseWeight(TagSource::Learned, false));
            statement.Done();
        }
    }
    RebuildIndexLocked();
    return true;
}

bool StickerLibrary::Block(const std::string &term_utf8, int64_t sticker_id)
{
    const std::string term = Normalize(term_utf8);
    if (term.empty())
        return false;
    std::lock_guard lock(mutex_);
    if (!open_ || db_ == nullptr)
        return false;
    RefreshIndexIfChangedLocked();
    if (index_by_id_.find(sticker_id) == index_by_id_.end())
        return false;
    UsageRow row = usage_[{term, sticker_id}];
    row.blocked = true;
    row.last_at = NowSeconds();
    if (!WriteUsageLocked(term, sticker_id, row))
        return false;
    RebuildIndexLocked();
    return true;
}
} // namespace stickers
