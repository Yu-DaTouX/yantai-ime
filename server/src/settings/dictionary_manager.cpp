#include "settings/dictionary_manager.h"
#include "settings/dictionary_page.h"
#include <set>

#include "config/ime_config.h"
#include "defines/defines.h"
#include "settings/dictionary_validation.h"
#include "utils/common_utils.h"
#include "utils/hanzi_pinyin.h"
#include "engine/common/string_utils.h"
#include "engine/quanpin/latin_words.h"
#include "engine/quanpin/quanpin_query.h"
#include "engine/quanpin/quanpin_utils.h"
#include "engine/user_dictionary/user_dictionary_journal.h"
#include "engine/english/english_dictionary.h"

#include <cpp-pinyin/G2pglobal.h>
#include <cpp-pinyin/Pinyin.h>

#include <windows.h>
#include <sqlite3.h>
#include <utf8.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <vector>

namespace SettingsDictionary
{
namespace json = boost::json;
namespace
{
struct DbCloser
{
    void operator()(sqlite3 *db) const
    {
        if (db)
            sqlite3_close(db);
    }
};
using Db = std::unique_ptr<sqlite3, DbCloser>;
struct StmtCloser
{
    void operator()(sqlite3_stmt *stmt) const
    {
        if (stmt)
            sqlite3_finalize(stmt);
    }
};
using Stmt = std::unique_ptr<sqlite3_stmt, StmtCloser>;

json::object Result(bool ok, std::string message)
{
    return {{"ok", ok}, {"message", std::move(message)}, {"rows", json::array{}}};
}

// 批量删除专用：`ok` 只说「这一批处理完了」，`failed` 单独回答「有几条没删掉」。
// 合成一个 ok=false 会让面板分不清「一条都没删」和「删了一部分」：前者值得重试，
// 后者重试只会拿到「原词条不存在或已被删除」。不走批量路径的响应不带这个字段。
json::object BatchResult(bool ok, std::string message, size_t failed)
{
    json::object result = Result(ok, std::move(message));
    result["failed"] = static_cast<std::int64_t>(failed);
    return result;
}

// 快捷短语允许首尾空行（模板类短语常以空行结尾），但整条不能只有空白。
bool IsBlankQuickPhrase(const std::string &phrase)
{
    return phrase.find_first_not_of(" \t\r\n") == std::string::npos;
}

void PostDictCacheReset()
{
    if (const HWND hwnd = FindWindowW(L"metasequoiaime_windows", L"metaseuqoiaimecandwnd"))
        PostMessageW(hwnd, WM_CLS_DICT_CACHE, 0, 0);
    else if (const HWND anyClassHwnd = FindWindowW(L"metasequoiaime_windows", nullptr))
        PostMessageW(anyClassHwnd, WM_CLS_DICT_CACHE, 0, 0);
}

// 批量操作里逐条通知会把 ResetInputSessionCache 任务推 N 遍，攒到结尾发一次。
int g_cacheNotifyDepth = 0;
bool g_cacheNotifyPending = false;

void NotifyImeServerClearDictCache()
{
    if (g_cacheNotifyDepth > 0)
    {
        g_cacheNotifyPending = true;
        return;
    }
    PostDictCacheReset();
}

struct DictCacheNotifyBatch
{
    DictCacheNotifyBatch()
    {
        ++g_cacheNotifyDepth;
    }
    ~DictCacheNotifyBatch()
    {
        if (--g_cacheNotifyDepth == 0 && g_cacheNotifyPending)
        {
            g_cacheNotifyPending = false;
            PostDictCacheReset();
        }
    }
    DictCacheNotifyBatch(const DictCacheNotifyBatch &) = delete;
    DictCacheNotifyBatch &operator=(const DictCacheNotifyBatch &) = delete;
};

std::string NormalizeAnnotatedSyllable(std::string syllable)
{
    // cpp-pinyin may emit ü; IME quanpin keys use v.
    const std::string ue = "\xC3\xBC"; // ü
    const std::string UE = "\xC3\x9C"; // Ü
    for (std::string::size_type pos = 0; (pos = syllable.find(ue, pos)) != std::string::npos;)
        syllable.replace(pos, ue.size(), "v");
    for (std::string::size_type pos = 0; (pos = syllable.find(UE, pos)) != std::string::npos;)
        syllable.replace(pos, UE.size(), "v");
    std::transform(syllable.begin(), syllable.end(), syllable.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    syllable.erase(
        std::remove_if(syllable.begin(), syllable.end(), [](unsigned char ch) { return ch < 'a' || ch > 'z'; }),
        syllable.end());
    return syllable;
}

// cpp-pinyin only supports CJK Unified Ideographs in [0x4E00, 0x9FFF].
bool IsPinyinAnnotatableHan(uint32_t codepoint)
{
    return codepoint >= 0x4E00 && codepoint <= 0x9FFF;
}

bool IsPureHanPhrase(const std::string &word, bool (*is_han)(uint32_t) = IsPinyinAnnotatableHan)
{
    if (word.empty())
        return false;
    try
    {
        auto it = word.begin();
        size_t count = 0;
        while (it != word.end())
        {
            const uint32_t codepoint = utf8::next(it, word.end());
            if (!is_han(codepoint))
                return false;
            ++count;
        }
        return count > 0;
    }
    catch (...)
    {
        return false;
    }
}

bool AnnotateHansToPinyin(const std::string &word, std::string &code, std::string &message)
{
    if (word.empty())
    {
        message = "词条不能为空";
        return false;
    }
    if (!IsPureHanPhrase(word))
    {
        message = "仅支持纯汉字词组";
        return false;
    }

    Pinyin::Pinyin *annotator = HanziPinyin::Engine();
    if (annotator == nullptr)
    {
        message = "拼音注音引擎初始化失败";
        return false;
    }
    const auto results =
        annotator->hanziToPinyin(word, Pinyin::ManTone::Style::NORMAL, Pinyin::Error::Default, false, false, false);
    if (results.empty())
    {
        message = "注音失败";
        return false;
    }

    std::string joined;
    for (const auto &item : results)
    {
        if (item.error)
        {
            message = "注音失败：无法识别的汉字";
            return false;
        }
        const std::string syllable = NormalizeAnnotatedSyllable(item.pinyin);
        if (syllable.empty())
        {
            message = "注音失败：拼音为空";
            return false;
        }
        if (!joined.empty())
            joined.push_back('\'');
        joined += syllable;
    }
    code = std::move(joined);
    return true;
}

std::string StringValue(const json::object &obj, const char *key)
{
    const auto *value = obj.if_contains(key);
    return value && value->is_string() ? std::string(value->as_string()) : std::string{};
}

int IntValue(const json::object &obj, const char *key, int fallback)
{
    const auto *value = obj.if_contains(key);
    return value && value->is_int64() ? static_cast<int>(value->as_int64()) : fallback;
}

bool IsAsciiWord(const std::string &value)
{
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '\'';
    });
}

Db OpenDatabase(const std::string &name, std::string &error)
{
    sqlite3 *raw = nullptr;
    const std::string path = CommonUtils::get_ime_data_path() + "\\" + name;
    if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK)
    {
        error = raw ? sqlite3_errmsg(raw) : "无法打开数据库";
        if (raw)
            sqlite3_close(raw);
        return {};
    }
    sqlite3_busy_timeout(raw, 3000);
    return Db(raw);
}

Stmt Prepare(sqlite3 *db, const std::string &sql, std::string &error)
{
    sqlite3_stmt *raw = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &raw, nullptr) != SQLITE_OK)
    {
        error = sqlite3_errmsg(db);
        return {};
    }
    return Stmt(raw);
}

bool BindText(sqlite3_stmt *stmt, int index, const std::string &value)
{
    return sqlite3_bind_text(stmt, index, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

int64_t CountRows(sqlite3 *db, const std::string &from_where, const std::vector<std::string> &bindings,
                  std::string &error)
{
    Stmt stmt = Prepare(db, "SELECT COUNT(*) " + from_where, error);
    if (!stmt)
        return -1;
    for (size_t index = 0; index < bindings.size(); ++index)
    {
        if (!BindText(stmt.get(), static_cast<int>(index + 1), bindings[index]))
        {
            error = sqlite3_errmsg(db);
            return -1;
        }
    }
    if (sqlite3_step(stmt.get()) != SQLITE_ROW)
    {
        error = sqlite3_errmsg(db);
        return -1;
    }
    return sqlite3_column_int64(stmt.get(), 0);
}

// 数据查询保持 ORDER BY … LIMIT，总数用相同 FROM/WHERE 单独 COUNT；
// 且只在新搜索的第一页统计，后续翻页由设置页缓存第一页的 total。
// 之前的 COUNT(*) OVER() 会让 SQLite 每次翻页都先取出并排好全部匹配行。
std::optional<int64_t> PageTotal(sqlite3 *db, const std::string &from_where, const std::vector<std::string> &bindings,
                                 const json::object &request, std::string &error, bool &ok)
{
    ok = true;
    if (!Paging::WantsTotal(request))
        return std::nullopt;
    const int64_t total = CountRows(db, from_where, bindings, error);
    if (total < 0)
    {
        ok = false;
        return std::nullopt;
    }
    return total;
}

std::string SanitizeExportField(std::string value)
{
    std::replace(value.begin(), value.end(), '\t', ' ');
    std::replace(value.begin(), value.end(), '\r', ' ');
    std::replace(value.begin(), value.end(), '\n', ' ');
    return value;
}

// 日志里 `dictionary` 列的取值。未知词库返回 nullptr。
const char *JournalKind(const std::string &dictionary)
{
    if (dictionary == "quanpin")
        return "pinyin";
    if (dictionary == "english")
        return "english";
    if (dictionary == "quick")
        return "quick";
    return nullptr;
}

// 用户词库的只读连接；调用方先确认文件存在，schema 升级由 ensure_user_database 负责。
Db OpenUserDatabaseReadOnly(const std::string &path, std::string &error)
{
    sqlite3 *raw = nullptr;
    if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK)
    {
        error = raw ? sqlite3_errmsg(raw) : "无法打开用户词库";
        if (raw)
            sqlite3_close(raw);
        return nullptr;
    }
    Db db(raw);
    sqlite3_busy_timeout(db.get(), 3000);
    return db;
}

json::object ExportUserDictionary(const std::string &dictionary)
{
    const char *journal_kind = JournalKind(dictionary);
    if (journal_kind == nullptr)
        return Result(false, "未知词库");
    const std::string filename = dictionary == "quanpin"   ? "水杉IME-拼音用户词库.txt"
                                 : dictionary == "english" ? "水杉IME-英文用户词库.txt"
                                                           : "水杉IME-快捷短语用户词库.txt";

    const std::string path = user_dictionary::default_user_db_path();
    if (!std::filesystem::exists(path))
        return Result(false, "当前没有可导出的用户新增词条");
    if (!user_dictionary::ensure_user_database(path))
        return Result(false, "升级用户词库格式失败");

    std::string error;
    Db db = OpenUserDatabaseReadOnly(path, error);
    if (!db)
        return Result(false, "打开用户词库失败：" + error);

    const std::string export_filter = dictionary == "quanpin"
                                          ? "WHERE dictionary=?1 AND operation='upsert' "
                                          : "WHERE dictionary=?1 AND operation='upsert' AND user_inserted=1 ";
    Stmt stmt = Prepare(db.get(),
                        "SELECT key,value,weight,display FROM user_dictionary_operations " + export_filter +
                            "ORDER BY key,value",
                        error);
    if (!stmt || !BindText(stmt.get(), 1, journal_kind))
        return Result(false, "读取用户词库失败：" + error);

    std::ostringstream content;
    int count = 0;
    while (sqlite3_step(stmt.get()) == SQLITE_ROW)
    {
        const auto text = [&](int column) {
            const unsigned char *value = sqlite3_column_text(stmt.get(), column);
            const std::string raw = value ? reinterpret_cast<const char *>(value) : "";
            // 快捷短语的换行和 Tab 交给 EscapeQuickPhraseField 转义，先压成空格就再也救不回来了。
            return dictionary == "quick" ? raw : SanitizeExportField(raw);
        };
        const std::string key = text(0);
        const std::string value = text(1);
        const auto weight = sqlite3_column_int64(stmt.get(), 2);
        const std::string display = text(3);

        if (dictionary == "quanpin" && CommonUtils::count_utf8_chars(value) <= 1)
            continue;
        if (dictionary == "quanpin")
            content << value << '\t' << key << '\t' << weight << '\n';
        else if (dictionary == "quick")
            content << key << '\t' << Validation::EscapeQuickPhraseField(value) << '\t' << weight << '\n';
        else
            content << key << '\t' << display << '\t' << weight << '\n';
        ++count;
    }
    if (count == 0)
        return Result(false, dictionary == "quanpin" ? "当前没有可导出的多字拼音词条" : "当前没有可导出的用户新增词条");

    json::object result = Result(true, "已导出 " + std::to_string(count) + " 条用户词条");
    result["content"] = content.str();
    result["filename"] = std::move(filename);
    result["entryCount"] = count;
    return result;
}

// 词库页的默认视图：只列用户新增或亲手改过权重的条目，最近修改在前。
// 自动调频的行 user_inserted 和 weight_edited 都是 0，那不是用户编辑，不进列表。
json::object QueryUserEntries(const std::string &dictionary, const json::object &request)
{
    const bool latin = dictionary == "latin";
    const char *journal_kind = latin ? nullptr : JournalKind(dictionary);
    if (!latin && journal_kind == nullptr)
        return Result(false, "未知词库");

    const std::string path = user_dictionary::default_user_db_path();
    if (!std::filesystem::exists(path))
    {
        json::object empty = Result(true, "没有找到词条");
        empty["hasMore"] = false;
        empty["offset"] = Paging::Integer(request, "offset", 0, 2147483647);
        empty["total"] = 0;
        return empty;
    }
    if (!user_dictionary::ensure_user_database(path))
        return Result(false, "升级用户词库格式失败");

    std::string error;
    Db db = OpenUserDatabaseReadOnly(path, error);
    if (!db)
        return Result(false, "打开用户词库失败：" + error);

    Stmt stmt;
    const std::string from_where =
        latin ? "FROM user_latin_words"
              : "FROM user_dictionary_operations WHERE dictionary=?1 AND operation='upsert' AND "
                "(user_inserted=1 OR weight_edited=1)";
    const std::vector<std::string> bindings =
        latin ? std::vector<std::string>{} : std::vector<std::string>{journal_kind};
    bool total_ok = true;
    const std::optional<int64_t> total = PageTotal(db.get(), from_where, bindings, request, error, total_ok);
    if (!total_ok)
        return Result(false, "查询用户词库失败：" + error);
    stmt = Prepare(
        db.get(),
        "SELECT key,value,weight " + from_where + " ORDER BY updated_at DESC,key,value" + Paging::Sql(request), error);
    if (!stmt || (!latin && !BindText(stmt.get(), 1, journal_kind)))
        return Result(false, "查询用户词库失败：" + error);
    return Paging::Read(stmt.get(), request, dictionary == "english", total);
}

bool NormalizePinyin(const std::string &mode, const std::string &input, quanpin::Segments &segments,
                     std::string &normalized, std::string &message)
{
    (void)mode;
    if (!Validation::NormalizeFullPinyin(input, segments, normalized))
    {
        message = "全拼必须由拼音表中的完整音节组成，不能使用简拼";
        return false;
    }
    return true;
}

bool ValidateChineseEntry(const std::string &mode, const std::string &code, const std::string &word,
                          quanpin::Segments &segments, std::string &normalized, std::string &message)
{
    (void)mode;
    if (word.empty())
    {
        message = "词条不能为空";
        return false;
    }
    const size_t han_count = CommonUtils::count_han_chars(word);
    if (!Validation::NormalizeFullPinyin(code, segments, normalized, han_count))
    {
        message = "全拼必须由拼音表中的完整音节组成，不能使用简拼";
        return false;
    }
    if (han_count != segments.size())
    {
        message = "拼音音节数量必须与汉字数量一致（词 " + std::to_string(han_count) + " 字，拼音 " +
                  std::to_string(segments.size()) + " 音节）";
        return false;
    }
    return true;
}

bool EnsureEnglishSchema()
{
    // Installed dictionaries keep their schema for the lifetime of Settings.
    // Do not open a write transaction for every read-only search.
    static std::mutex mutex;
    static std::set<std::string> initialized;
    std::lock_guard<std::mutex> lock(mutex);
    const auto path = CommonUtils::get_ime_data_path() + "\\english.db";
    if (initialized.count(path))
        return true;
    if (!EnglishDictionary::ensure_schema(path))
        return false;
    initialized.insert(path);
    return true;
}

json::object QueryChinese(const std::string &mode, const std::string &search, const json::object &request)
{
    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开拼音词库失败：" + error);
    quanpin::Segments segments;
    std::string normalized;
    if (!search.empty() && !NormalizePinyin(mode, search, segments, normalized, error))
        return Result(false, error);

    json::array rows;
    if (!normalized.empty())
    {
        const std::string table = quanpin::build_table_name(segments);
        const std::string from_where = "FROM \"" + table + "\" WHERE key=?1";
        bool total_ok = true;
        const std::optional<int64_t> total = PageTotal(db.get(), from_where, {normalized}, request, error, total_ok);
        if (!total_ok)
            return Result(false, "查询失败：" + error);
        Stmt stmt = Prepare(
            db.get(), "SELECT key,value,weight " + from_where + " ORDER BY weight DESC,value" + Paging::Sql(request),
            error);
        if (!stmt || !BindText(stmt.get(), 1, normalized))
            return Result(false, "查询失败：" + error);
        return Paging::Read(stmt.get(), request, false, total);
    }
    json::object result = Result(true, rows.empty() ? "没有找到词条" : "查询成功");
    result["rows"] = std::move(rows);
    return result;
}

bool ChineseExists(sqlite3 *db, const quanpin::Segments &segments, const std::string &key, const std::string &word)
{
    std::string error;
    Stmt stmt = Prepare(
        db, "SELECT 1 FROM \"" + quanpin::build_table_name(segments) + "\" WHERE key=?1 AND value=?2 LIMIT 1", error);
    if (!stmt || !BindText(stmt.get(), 1, key) || !BindText(stmt.get(), 2, word))
        return false;
    return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

bool InsertChineseWord(sqlite3 *db, const quanpin::Segments &segments, const std::string &key, const std::string &word,
                       int weight, std::string &error)
{
    const std::string table = quanpin::build_table_name(segments);
    Stmt stmt = Prepare(db, "INSERT INTO \"" + table + "\"(key,jp,value,weight) VALUES(?1,?2,?3,?4)", error);
    if (!stmt || !BindText(stmt.get(), 1, key) || !BindText(stmt.get(), 2, quanpin::segments_to_jianpin(segments)) ||
        !BindText(stmt.get(), 3, word) || sqlite3_bind_int(stmt.get(), 4, weight) != SQLITE_OK ||
        sqlite3_step(stmt.get()) != SQLITE_DONE)
    {
        error = sqlite3_errmsg(db);
        return false;
    }
    (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                              user_dictionary::DictionaryKind::Pinyin, key, word, weight);
    return true;
}

// 拼音带码、纯汉字、英文几条导入路径此前各存一份逐字相同的 40 行汇总块，收口到这里。
// ImportQuickPhrase 刻意留在外面：它那份副本不调 NotifyImeServerClearDictCache，
// 收编进来会凭空给快捷短语导入加上清缓存通知。改它要先确认这个差异是有意还是漏的。
json::object SummarizeImport(int inserted, int skipped, int failed, const std::vector<std::string> &error_details)
{
    if (inserted == 0 && skipped == 0 && failed == 0)
        return Result(false, "文件中没有可导入的词条");

    std::string message;
    if (inserted > 0)
        message += "成功导入 " + std::to_string(inserted) + " 条";
    if (skipped > 0)
    {
        if (!message.empty())
            message += "，";
        message += "跳过 " + std::to_string(skipped) + " 条（已存在）";
    }
    if (failed > 0)
    {
        if (!message.empty())
            message += "，";
        message += "失败 " + std::to_string(failed) + " 条";
        if (!error_details.empty())
        {
            message += "。";
            for (size_t i = 0; i < error_details.size(); ++i)
            {
                if (i)
                    message += "；";
                message += error_details[i];
            }
            if (static_cast<int>(error_details.size()) < failed)
                message += "等";
        }
    }
    if (inserted > 0)
        NotifyImeServerClearDictCache();
    return Result(inserted > 0 || (failed == 0 && skipped > 0), message);
}

bool ParseImportLine(const std::string &line, std::string &word, std::string &code, int &weight, std::string &message)
{
    return Validation::ParseCodedImportLine(line, word, code, weight, message);
}

// ---- 字母词（T恤、卡拉OK，dictionary == "latin"）----
// 生效的行写在 msime.db 的 latin_words，另记进用户日志的 user_latin_words，换词库时回放写回；
// 两边一个事务，见 user_dictionary::add_user_latin_words。出厂字母词只能查，不能改删。

std::string MainDictionaryPath()
{
    return CommonUtils::get_ime_data_path() + "\\msime.db";
}

// 词里的汉字自动注音（按连续汉字分段注，字母不参与，免得打断上下文），字母照抄。
std::optional<quanpin::LatinEntry> AnnotateLatinEntry(const std::string &word, std::string &message)
{
    message = quanpin::latin_word_problem(word);
    if (!message.empty())
        return std::nullopt;
    std::vector<std::string> syllables;
    for (const auto &run : quanpin::latin_word_han_runs(word))
    {
        if (!IsPureHanPhrase(run))
        {
            message = "词里有无法自动注音的汉字，请在第二列写出读音（例如 T恤<Tab>t'xu）";
            return std::nullopt;
        }
        std::string code;
        if (!AnnotateHansToPinyin(run, code, message))
            return std::nullopt;
        for (const auto &syllable : quanpin::split_segments(code))
            syllables.push_back(syllable);
    }
    return quanpin::make_latin_entry(word, syllables, message);
}

// 读音留空时自动注音。
std::optional<quanpin::LatinEntry> ResolveLatinEntry(const std::string &word, const std::string &reading,
                                                     std::string &message)
{
    if (reading.find_first_not_of(" \t") == std::string::npos)
        return AnnotateLatinEntry(word, message);
    return quanpin::parse_latin_entry(word, reading, message);
}

struct LatinImportLine
{
    int line_no = 0;
    std::string word;
    std::string reading; // 空：自动注音
    int weight = Validation::kDefaultPinyinImportWeight;
};

// 一行：词语[<Tab>读音[<Tab>权重]]。只有一列时自动注音。
bool ParseLatinImportLine(const std::string &line, LatinImportLine &parsed, std::string &message)
{
    if (line.find('\t') == std::string::npos)
    {
        const auto begin = line.find_first_not_of(' ');
        const auto end = line.find_last_not_of(' ');
        parsed.word = begin == std::string::npos ? std::string{} : line.substr(begin, end - begin + 1);
        parsed.reading.clear();
        parsed.weight = Validation::kDefaultPinyinImportWeight;
        if (parsed.word.empty())
        {
            message = "词语不能为空";
            return false;
        }
        return true;
    }
    return Validation::ParseCodedImportLine(line, parsed.word, parsed.reading, parsed.weight, message);
}

// 规范、校验后整批写进词库和日志（一个事务）。结果计进三个计数。
void ImportLatinLines(const std::vector<LatinImportLine> &lines, int &inserted, int &skipped,
                      const std::function<void(int, const std::string &)> &append_error)
{
    std::vector<user_dictionary::UserLatinWord> words;
    std::vector<int> line_numbers;
    for (const auto &line : lines)
    {
        std::string message;
        const auto entry = ResolveLatinEntry(line.word, line.reading, message);
        if (!entry)
        {
            append_error(line.line_no, message);
            continue;
        }
        words.push_back({entry->key, entry->value, (std::max)(0, line.weight), entry->exact_only});
        line_numbers.push_back(line.line_no);
    }
    if (words.empty())
        return;
    const auto results =
        user_dictionary::add_user_latin_words(MainDictionaryPath(), user_dictionary::default_user_db_path(), words);
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        switch (results[i])
        {
        case user_dictionary::LatinWordWrite::Written:
            ++inserted;
            break;
        case user_dictionary::LatinWordWrite::Exists:
            ++skipped;
            break;
        default:
            append_error(line_numbers[i], "写入失败");
            break;
        }
    }
}

json::object ImportLatin(const json::object &request)
{
    std::string content = StringValue(request, "content");
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
        content.erase(0, 3);
    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result(false, "文件内容为空");

    int inserted = 0;
    int skipped = 0;
    int failed = 0;
    std::vector<std::string> error_details;
    const auto append_error = [&](int line_no, const std::string &detail) {
        ++failed;
        if (error_details.size() < 5)
            error_details.push_back("第 " + std::to_string(line_no) + " 行：" + detail);
    };

    std::vector<LatinImportLine> lines;
    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    bool in_yaml_header = false;
    while (std::getline(stream, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (Validation::ShouldSkipImportLine(line, in_yaml_header))
            continue;
        LatinImportLine parsed;
        parsed.line_no = line_no;
        std::string message;
        if (!ParseLatinImportLine(line, parsed, message))
        {
            append_error(line_no, message);
            continue;
        }
        lines.push_back(std::move(parsed));
    }
    ImportLatinLines(lines, inserted, skipped, append_error);
    return SummarizeImport(inserted, skipped, failed, error_details);
}

json::object QueryLatin(const json::object &request)
{
    std::string code;
    for (const unsigned char ch : StringValue(request, "code"))
    {
        if (ch == '\'' || ch == ' ')
            continue;
        if (!std::isalpha(ch))
            return Result(false, "请输入字母词的编码，只能是英文字母（例如 txu）");
        code.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (code.empty())
        return Result(false, "请输入字母词的编码，只能是英文字母（例如 txu）");

    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开拼音词库失败：" + error);
    // 还没有这张表的旧词库：没有字母词，不是错误。
    Stmt exists = Prepare(db.get(), "SELECT 1 FROM sqlite_master WHERE type='table' AND name='latin_words'", error);
    if (!exists)
        return Result(false, "查询失败：" + error);
    if (sqlite3_step(exists.get()) != SQLITE_ROW)
    {
        json::object result = Result(true, "没有找到词条");
        result["hasMore"] = false;
        result["offset"] = 0;
        result["total"] = 0;
        return result;
    }
    exists.reset();
    std::string upper = code;
    ++upper.back(); // 只有 a-z，加一就是前缀的上界
    const std::string from_where = "FROM latin_words WHERE replace(\"key\",'''','')>=?1 AND "
                                   "replace(\"key\",'''','')<?2";
    bool total_ok = true;
    const std::optional<int64_t> total = PageTotal(db.get(), from_where, {code, upper}, request, error, total_ok);
    if (!total_ok)
        return Result(false, "查询失败：" + error);
    Stmt stmt = Prepare(db.get(),
                        "SELECT \"key\",\"value\",\"weight\" " + from_where +
                            " ORDER BY CASE WHEN replace(\"key\",'''','')=?1 THEN 0 ELSE 1 END,\"weight\" DESC,\"key\","
                            "\"value\"" +
                            Paging::Sql(request),
                        error);
    if (!stmt || !BindText(stmt.get(), 1, code) || !BindText(stmt.get(), 2, upper))
        return Result(false, "查询失败：" + error);
    return Paging::Read(stmt.get(), request, false, total);
}

json::object MutateLatin(const json::object &request)
{
    const std::string action = StringValue(request, "action");
    const std::string journal = user_dictionary::default_user_db_path();
    const auto old_key = [&]() {
        // 表格里显示的就是规范好的键；仍按词重新规范一遍，旧版导出、手改过的写法也认。
        const std::string old_code = StringValue(request, "oldCode");
        std::string message;
        const auto entry = quanpin::parse_latin_entry(StringValue(request, "oldWord"), old_code, message);
        return entry ? entry->key : old_code;
    };
    if (action == "delete")
    {
        switch (user_dictionary::delete_user_latin_word(MainDictionaryPath(), journal, old_key(),
                                                        StringValue(request, "oldWord")))
        {
        case user_dictionary::LatinWordWrite::Written:
            NotifyImeServerClearDictCache();
            return Result(true, "词条删除成功");
        case user_dictionary::LatinWordWrite::Missing:
            return Result(false, "内置字母词不能删除，只能删除自己加的字母词");
        default:
            return Result(false, "删除失败");
        }
    }
    if (action != "create" && action != "update")
        return Result(false, "未知操作");

    std::string message;
    const auto entry = ResolveLatinEntry(StringValue(request, "word"), StringValue(request, "code"), message);
    if (!entry)
        return Result(false, message);
    const user_dictionary::UserLatinWord word{entry->key, entry->value, (std::max)(0, IntValue(request, "weight", 10)),
                                              entry->exact_only};
    if (action == "create")
    {
        switch (user_dictionary::add_user_latin_words(MainDictionaryPath(), journal, {word}).front())
        {
        case user_dictionary::LatinWordWrite::Written:
            NotifyImeServerClearDictCache();
            return Result(true, "词条新增成功");
        case user_dictionary::LatinWordWrite::Exists:
            return Result(false, "词条已经存在");
        default:
            return Result(false, "新增失败");
        }
    }
    switch (user_dictionary::update_user_latin_word(MainDictionaryPath(), journal, old_key(),
                                                    StringValue(request, "oldWord"), word))
    {
    case user_dictionary::LatinWordWrite::Written:
        NotifyImeServerClearDictCache();
        return Result(true, "词条修改成功");
    case user_dictionary::LatinWordWrite::Exists:
        return Result(false, "修改后的词条已经存在");
    case user_dictionary::LatinWordWrite::Missing:
        return Result(false, "内置字母词不能修改，只能修改自己加的字母词");
    default:
        return Result(false, "修改失败");
    }
}

json::object ExportLatin()
{
    const auto words = user_dictionary::user_latin_words(user_dictionary::default_user_db_path());
    if (words.empty())
        return Result(false, "当前没有可导出的用户字母词");
    std::ostringstream content;
    for (const auto &word : words)
        content << SanitizeExportField(word.value) << '\t' << SanitizeExportField(word.key) << '\t' << word.weight
                << '\n';
    json::object result = Result(true, "已导出 " + std::to_string(words.size()) + " 条用户字母词");
    result["content"] = content.str();
    result["filename"] = "水杉IME-字母词用户词库.txt";
    result["entryCount"] = words.size();
    return result;
}

json::object HandleLatin(const json::object &request)
{
    const std::string action = StringValue(request, "action");
    if (action == "query")
        return QueryLatin(request);
    // 字母词页的「批量导入」与下方「按词导入（自动注音）」走同一条路：一列的行自动注音。
    if (action == "import" || action == "importHans")
        return ImportLatin(request);
    if (action == "export")
        return ExportLatin();
    return MutateLatin(request);
}

json::object ImportChinese(const json::object &request)
{
    std::string content = StringValue(request, "content");
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
        content.erase(0, 3);

    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result(false, "文件内容为空");

    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开拼音词库失败：" + error);

    int inserted = 0;
    int skipped = 0;
    int failed = 0;
    std::vector<std::string> error_details;
    const auto append_error = [&](int line_no, const std::string &detail) {
        ++failed;
        if (error_details.size() < 5)
            error_details.push_back("第 " + std::to_string(line_no) + " 行：" + detail);
    };

    // 含英文字母的词（Rime 词库里混着的 T恤、卡拉OK）按字母词导入：它们不是拼音表的词，拼音表也
    // 存不下（T 不是音节；写成 te'xu 硬塞进去，txu 反而打不出来）。拼音这批提交之后再写：字母词另开
    // 连接和事务，不能等在这批的写锁后面。
    std::vector<LatinImportLine> latin_lines;
    sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    bool in_yaml_header = false;
    while (std::getline(stream, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (Validation::ShouldSkipImportLine(line, in_yaml_header))
            continue;

        std::string word, code;
        int weight = 0;
        std::string message;
        if (!ParseImportLine(line, word, code, weight, message))
        {
            append_error(line_no, message);
            continue;
        }
        if (quanpin::contains_latin_letter(word))
        {
            latin_lines.push_back({line_no, word, code, weight});
            continue;
        }

        quanpin::Segments segments;
        std::string key;
        if (!ValidateChineseEntry("quanpin", code, word, segments, key, message))
        {
            append_error(line_no, message);
            continue;
        }
        if (ChineseExists(db.get(), segments, key, word))
        {
            ++skipped;
            continue;
        }
        if (!InsertChineseWord(db.get(), segments, key, word, weight, message))
        {
            append_error(line_no, "写入失败：" + message);
            continue;
        }
        ++inserted;
    }
    sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr);
    ImportLatinLines(latin_lines, inserted, skipped, append_error);

    return SummarizeImport(inserted, skipped, failed, error_details);
}

json::object ImportHans(const json::object &request)
{
    std::string content = StringValue(request, "content");
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
        content.erase(0, 3);

    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result(false, "文件内容为空");

    Pinyin::Pinyin *annotator = HanziPinyin::Engine();
    if (annotator == nullptr)
        return Result(false, "拼音注音引擎初始化失败");
    if (!annotator->initialized())
        return Result(false, "拼音词典未就绪，请确认 dict 目录与设置程序同级");

    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开拼音词库失败：" + error);

    constexpr int kDefaultWeight = Validation::kDefaultPinyinImportWeight;
    int inserted = 0;
    int skipped = 0;
    int failed = 0;
    std::vector<std::string> error_details;
    const auto append_error = [&](int line_no, const std::string &detail) {
        ++failed;
        if (error_details.size() < 5)
            error_details.push_back("第 " + std::to_string(line_no) + " 行：" + detail);
    };

    sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    while (std::getline(stream, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto begin = line.find_first_not_of(" \t");
        if (begin == std::string::npos)
            continue;
        const auto end = line.find_last_not_of(" \t");
        const std::string word = line.substr(begin, end - begin + 1);

        std::string code;
        std::string message;
        if (!AnnotateHansToPinyin(word, code, message))
        {
            append_error(line_no, message);
            continue;
        }

        quanpin::Segments segments;
        std::string key;
        if (!ValidateChineseEntry("quanpin", code, word, segments, key, message))
        {
            append_error(line_no, message);
            continue;
        }
        if (ChineseExists(db.get(), segments, key, word))
        {
            ++skipped;
            continue;
        }
        if (!InsertChineseWord(db.get(), segments, key, word, kDefaultWeight, message))
        {
            append_error(line_no, "写入失败：" + message);
            continue;
        }
        ++inserted;
    }
    sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr);

    return SummarizeImport(inserted, skipped, failed, error_details);
}

json::object MutateChinese(const json::object &request)
{
    const std::string mode = StringValue(request, "dictionary");
    const std::string action = StringValue(request, "action");
    const std::string code = StringValue(request, "code");
    const std::string word = StringValue(request, "word");
    const int weight = (std::max)(0, IntValue(request, "weight", 10));
    // 在拼音页新增含英文字母的词，按字母词加（见 ImportChinese）。改、删仍走拼音表：以前这样硬塞进
    // 拼音表的旧词条还得能删掉。
    if (action == "create" && quanpin::contains_latin_letter(word))
        return MutateLatin(request);
    quanpin::Segments segments;
    std::string key, error;
    if (!ValidateChineseEntry(mode, code, word, segments, key, error))
        return Result(false, error);
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开拼音词库失败：" + error);

    if (action == "create")
    {
        if (ChineseExists(db.get(), segments, key, word))
            return Result(false, "词条已经存在");
        if (!InsertChineseWord(db.get(), segments, key, word, weight, error))
            return Result(false, "新增失败：" + error);
        NotifyImeServerClearDictCache();
        return Result(true, "词条新增成功");
    }

    const std::string old_code = StringValue(request, "oldCode");
    const std::string old_word = StringValue(request, "oldWord");
    quanpin::Segments old_segments;
    std::string old_key;
    if (!ValidateChineseEntry(mode, old_code, old_word, old_segments, old_key, error))
        return Result(false, "原词条无效：" + error);
    const std::string old_table = quanpin::build_table_name(old_segments);
    if (!ChineseExists(db.get(), old_segments, old_key, old_word))
        return Result(false, "原词条不存在或已被删除");

    if (action == "delete")
    {
        Stmt stmt = Prepare(db.get(), "DELETE FROM \"" + old_table + "\" WHERE key=?1 AND value=?2", error);
        if (!stmt || !BindText(stmt.get(), 1, old_key) || !BindText(stmt.get(), 2, old_word) ||
            sqlite3_step(stmt.get()) != SQLITE_DONE)
            return Result(false, "删除失败：" + std::string(sqlite3_errmsg(db.get())));
        (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                             user_dictionary::DictionaryKind::Pinyin, old_key, old_word);
        NotifyImeServerClearDictCache();
        return Result(true, "词条删除成功");
    }

    if (action != "update")
        return Result(false, "未知操作");
    if ((old_key != key || old_word != word) && ChineseExists(db.get(), segments, key, word))
        return Result(false, "修改后的词条已经存在");
    const std::string table = quanpin::build_table_name(segments);
    sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    Stmt remove = Prepare(db.get(), "DELETE FROM \"" + old_table + "\" WHERE key=?1 AND value=?2", error);
    Stmt insert = Prepare(db.get(), "INSERT INTO \"" + table + "\"(key,jp,value,weight) VALUES(?1,?2,?3,?4)", error);
    const bool ok = remove && insert && BindText(remove.get(), 1, old_key) && BindText(remove.get(), 2, old_word) &&
                    sqlite3_step(remove.get()) == SQLITE_DONE && BindText(insert.get(), 1, key) &&
                    BindText(insert.get(), 2, quanpin::segments_to_jianpin(segments)) &&
                    BindText(insert.get(), 3, word) && sqlite3_bind_int(insert.get(), 4, weight) == SQLITE_OK &&
                    sqlite3_step(insert.get()) == SQLITE_DONE;
    sqlite3_exec(db.get(), ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    if (ok)
    {
        const bool user_inserted = user_dictionary::is_user_inserted(
            user_dictionary::default_user_db_path(), user_dictionary::DictionaryKind::Pinyin, old_key, old_word);
        if (old_key != key || old_word != word)
            (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                                 user_dictionary::DictionaryKind::Pinyin, old_key, old_word);
        if (user_inserted)
            (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                                      user_dictionary::DictionaryKind::Pinyin, key, word, weight);
        else
            (void)user_dictionary::record_weight_edit(user_dictionary::default_user_db_path(),
                                                      user_dictionary::DictionaryKind::Pinyin, key, word, weight);
        NotifyImeServerClearDictCache();
    }
    return Result(ok, ok ? "词条修改成功" : "修改失败：" + std::string(sqlite3_errmsg(db.get())));
}

json::object ImportEnglish(const json::object &request)
{
    std::string content = StringValue(request, "content");
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
        content.erase(0, 3);
    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result(false, "文件内容为空");

    std::string error;
    if (!EnsureEnglishSchema())
        return Result(false, "英文词库初始化失败");
    Db db = OpenDatabase("english.db", error);
    if (!db)
        return Result(false, "打开英文词库失败：" + error);
    Stmt insert = Prepare(db.get(), "INSERT OR IGNORE INTO english_words(word,display,weight) VALUES(?1,?2,?3)", error);
    if (!insert)
        return Result(false, "准备导入失败：" + error);

    const auto trim = [](std::string value) {
        const auto begin = value.find_first_not_of(" \t");
        if (begin == std::string::npos)
            return std::string{};
        const auto end = value.find_last_not_of(" \t");
        return value.substr(begin, end - begin + 1);
    };
    int inserted = 0;
    int skipped = 0;
    int failed = 0;
    std::vector<std::string> error_details;
    const auto append_error = [&](int line_no, const std::string &detail) {
        ++failed;
        if (error_details.size() < 5)
            error_details.push_back("第 " + std::to_string(line_no) + " 行：" + detail);
    };

    sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    while (std::getline(stream, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (trim(line).empty())
            continue;

        std::vector<std::string> fields;
        std::string::size_type start = 0;
        for (;;)
        {
            const auto separator = line.find('\t', start);
            fields.push_back(trim(line.substr(start, separator == std::string::npos ? separator : separator - start)));
            if (separator == std::string::npos)
                break;
            start = separator + 1;
        }
        if (fields.size() != 2 && fields.size() != 3)
        {
            append_error(line_no, "格式错误，应为：单词<Tab>显示内容<Tab>权重");
            continue;
        }

        std::string word = fields[0];
        const std::string display = fields[1];
        std::transform(word.begin(), word.end(), word.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (!IsAsciiWord(word) || display.empty())
        {
            append_error(line_no, "英文单词仅支持英文字母、连字符和撇号，显示内容不能为空");
            continue;
        }
        int weight = 0;
        if (fields.size() == 3)
        {
            const std::string &weight_text = fields[2];
            if (weight_text.empty() ||
                !std::all_of(weight_text.begin(), weight_text.end(), [](unsigned char ch) { return std::isdigit(ch); }))
            {
                append_error(line_no, "权重必须是非负整数");
                continue;
            }
            try
            {
                weight = std::stoi(weight_text);
            }
            catch (...)
            {
                append_error(line_no, "权重数值无效");
                continue;
            }
        }

        sqlite3_reset(insert.get());
        sqlite3_clear_bindings(insert.get());
        const bool ok = BindText(insert.get(), 1, word) && BindText(insert.get(), 2, display) &&
                        sqlite3_bind_int(insert.get(), 3, weight) == SQLITE_OK &&
                        sqlite3_step(insert.get()) == SQLITE_DONE;
        if (!ok)
        {
            append_error(line_no, "写入失败：" + std::string(sqlite3_errmsg(db.get())));
            continue;
        }
        if (sqlite3_changes(db.get()) == 0)
        {
            ++skipped;
            continue;
        }
        (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                                  user_dictionary::DictionaryKind::English, word, display, weight,
                                                  display);
        ++inserted;
    }
    sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr);

    return SummarizeImport(inserted, skipped, failed, error_details);
}

json::object HandleEnglish(const json::object &request)
{
    const std::string action = StringValue(request, "action");
    if (action == "import")
        return ImportEnglish(request);
    std::string word = StringValue(request, "word");
    const std::string display = StringValue(request, "display");
    const int weight = (std::max)(0, IntValue(request, "weight", 10));
    std::transform(word.begin(), word.end(), word.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::string error;
    if (!EnsureEnglishSchema())
        return Result(false, "英文词库初始化失败");
    Db db = OpenDatabase("english.db", error);
    if (!db)
        return Result(false, "打开英文词库失败：" + error);
    if (action == "query")
    {
        if (!IsAsciiWord(word))
            return Result(false, "请输入英文单词前缀");
        std::string upper = word;
        ++upper.back(); // ASCII prefix upper bound, compatible with the BINARY primary key.
        const std::string from_where = "FROM english_words WHERE word>=?1 AND word<?3";
        bool total_ok = true;
        const std::optional<int64_t> total =
            PageTotal(db.get(), from_where, {word, word, upper}, request, error, total_ok);
        if (!total_ok)
            return Result(false, "查询失败：" + error);
        Stmt stmt = Prepare(db.get(),
                            "SELECT word,display,weight " + from_where +
                                " ORDER BY CASE WHEN word=?2 THEN 0 ELSE 1 END,weight DESC,length(word),word,display" +
                                Paging::Sql(request),
                            error);
        if (!stmt || !BindText(stmt.get(), 1, word) || !BindText(stmt.get(), 2, word) ||
            !BindText(stmt.get(), 3, upper))
            return Result(false, "查询失败：" + error);
        return Paging::Read(stmt.get(), request, true, total);
    }

    if (!IsAsciiWord(word) || display.empty())
        return Result(false, "英文单词仅支持英文字母、连字符和撇号，显示内容不能为空");
    std::string old_word = StringValue(request, "oldWord");
    const std::string old_display = StringValue(request, "oldDisplay");
    std::transform(old_word.begin(), old_word.end(), old_word.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::string sql;
    if (action == "create")
        sql = "INSERT INTO english_words(word,display,weight) VALUES(?1,?2,?3)";
    else if (action == "update")
        sql = "UPDATE english_words SET word=?1,display=?2,weight=?3 WHERE word=?4 AND display=?5";
    else if (action == "delete")
        sql = "DELETE FROM english_words WHERE word=?1 AND display=?2";
    else
        return Result(false, "未知操作");
    Stmt stmt = Prepare(db.get(), sql, error);
    bool ok = stmt != nullptr;
    if (ok && action == "delete")
        ok = BindText(stmt.get(), 1, old_word) && BindText(stmt.get(), 2, old_display);
    else if (ok)
    {
        ok = BindText(stmt.get(), 1, word) && BindText(stmt.get(), 2, display) &&
             sqlite3_bind_int(stmt.get(), 3, weight) == SQLITE_OK;
        if (ok && action == "update")
            ok = BindText(stmt.get(), 4, old_word) && BindText(stmt.get(), 5, old_display);
    }
    ok = ok && sqlite3_step(stmt.get()) == SQLITE_DONE && sqlite3_changes(db.get()) > 0;
    if (ok)
    {
        const bool user_inserted =
            action == "create" ||
            user_dictionary::is_user_inserted(user_dictionary::default_user_db_path(),
                                              user_dictionary::DictionaryKind::English, old_word, old_display);
        if (action == "delete")
            (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                                 user_dictionary::DictionaryKind::English, old_word, old_display);
        else
        {
            if (action == "update" && (old_word != word || old_display != display))
                (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                                     user_dictionary::DictionaryKind::English, old_word, old_display);
            if (user_inserted)
                (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                                          user_dictionary::DictionaryKind::English, word, display,
                                                          weight, display);
            else
                (void)user_dictionary::record_weight_edit(user_dictionary::default_user_db_path(),
                                                          user_dictionary::DictionaryKind::English, word, display,
                                                          weight, display);
        }
    }
    const char *label = action == "create" ? "新增" : action == "update" ? "修改" : "删除";
    return Result(ok, ok ? std::string("英文词条") + label + "成功"
                         : std::string(label) + "失败：" + sqlite3_errmsg(db.get()));
}

json::object ImportQuickPhrase(const json::object &request)
{
    std::string content = StringValue(request, "content");
    if (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB && static_cast<unsigned char>(content[2]) == 0xBF)
        content.erase(0, 3);
    if (content.find_first_not_of(" \t\r\n") == std::string::npos)
        return Result(false, "文件内容为空");

    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开快捷短语表失败：" + error);
    Stmt insert = Prepare(db.get(), "INSERT OR IGNORE INTO quick_parases(key,value,weight) VALUES(?1,?2,?3)", error);
    if (!insert)
        return Result(false, "准备导入失败：" + error);

    const auto trim = [](std::string value) {
        const auto begin = value.find_first_not_of(" \t");
        if (begin == std::string::npos)
            return std::string{};
        const auto end = value.find_last_not_of(" \t");
        return value.substr(begin, end - begin + 1);
    };
    const auto valid_code = [](const std::string &value) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z'; });
    };
    int inserted = 0;
    int skipped = 0;
    int failed = 0;
    std::vector<std::string> error_details;
    const auto append_error = [&](int line_no, const std::string &detail) {
        ++failed;
        if (error_details.size() < 5)
            error_details.push_back("第 " + std::to_string(line_no) + " 行：" + detail);
    };

    sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    std::istringstream stream(content);
    std::string line;
    int line_no = 0;
    while (std::getline(stream, line))
    {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (trim(line).empty())
            continue;

        std::vector<std::string> fields;
        std::string::size_type start = 0;
        for (;;)
        {
            const auto separator = line.find('\t', start);
            fields.push_back(trim(line.substr(start, separator == std::string::npos ? separator : separator - start)));
            if (separator == std::string::npos)
                break;
            start = separator + 1;
        }
        if (fields.size() != 2 && fields.size() != 3)
        {
            append_error(line_no, "格式错误，应为：编码<Tab>短语<Tab>权重；短语内的换行请写成 \\n");
            continue;
        }

        std::string code = fields[0];
        const std::string phrase =
            Validation::NormalizeQuickPhraseText(Validation::UnescapeQuickPhraseField(fields[1]));
        std::transform(code.begin(), code.end(), code.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (!valid_code(code) || IsBlankQuickPhrase(phrase))
        {
            append_error(line_no, "编码只能包含英文字母，短语不能为空");
            continue;
        }
        if (!Validation::QuickPhraseFitsNamedPipe(phrase))
        {
            append_error(line_no, "快捷短语不能超过 199 个 wchar 字符");
            continue;
        }
        int weight = 10;
        if (fields.size() == 3)
        {
            const std::string &weight_text = fields[2];
            if (weight_text.empty() ||
                !std::all_of(weight_text.begin(), weight_text.end(), [](unsigned char ch) { return std::isdigit(ch); }))
            {
                append_error(line_no, "权重必须是非负整数");
                continue;
            }
            try
            {
                weight = std::stoi(weight_text);
            }
            catch (...)
            {
                append_error(line_no, "权重数值无效");
                continue;
            }
        }

        sqlite3_reset(insert.get());
        sqlite3_clear_bindings(insert.get());
        const bool ok = BindText(insert.get(), 1, code) && BindText(insert.get(), 2, phrase) &&
                        sqlite3_bind_int(insert.get(), 3, weight) == SQLITE_OK &&
                        sqlite3_step(insert.get()) == SQLITE_DONE;
        if (!ok)
        {
            append_error(line_no, "写入失败：" + std::string(sqlite3_errmsg(db.get())));
            continue;
        }
        if (sqlite3_changes(db.get()) == 0)
        {
            ++skipped;
            continue;
        }
        (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                                  user_dictionary::DictionaryKind::QuickPhrase, code, phrase, weight);
        ++inserted;
    }
    sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr);

    if (inserted == 0 && skipped == 0 && failed == 0)
        return Result(false, "文件中没有可导入的词条");
    std::string message;
    if (inserted > 0)
        message += "成功导入 " + std::to_string(inserted) + " 条";
    if (skipped > 0)
    {
        if (!message.empty())
            message += "，";
        message += "跳过 " + std::to_string(skipped) + " 条（已存在）";
    }
    if (failed > 0)
    {
        if (!message.empty())
            message += "，";
        message += "失败 " + std::to_string(failed) + " 条";
        if (!error_details.empty())
        {
            message += "。";
            for (size_t i = 0; i < error_details.size(); ++i)
            {
                if (i)
                    message += "；";
                message += error_details[i];
            }
            if (static_cast<int>(error_details.size()) < failed)
                message += "等";
        }
    }
    return Result(inserted > 0 || (failed == 0 && skipped > 0), message);
}

json::object HandleQuickPhrase(const json::object &request)
{
    const std::string action = StringValue(request, "action");
    if (action == "import")
        return ImportQuickPhrase(request);
    std::string code = StringValue(request, "code");
    std::string phrase = StringValue(request, "word");
    const int weight = (std::max)(0, IntValue(request, "weight", 10));
    std::transform(code.begin(), code.end(), code.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const auto valid_code = [](const std::string &value) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [](unsigned char ch) { return ch >= 'a' && ch <= 'z'; });
    };
    std::string error;
    Db db = OpenDatabase("msime.db", error);
    if (!db)
        return Result(false, "打开快捷短语表失败：" + error);

    if (action == "query")
    {
        if (!code.empty() && !valid_code(code))
            return Result(false, "编码只能包含英文字母");
        // 默认按编码前缀查；精确匹配只认编码完全相同的行。编码留空时两种方式都列出全部。
        const bool exact = !code.empty() && StringValue(request, "match") == "exact";
        const std::string from_where = std::string("FROM quick_parases WHERE ") + (exact ? "key = ?1" : "key LIKE ?1");
        bool total_ok = true;
        const std::optional<int64_t> total =
            PageTotal(db.get(), from_where, {exact ? code : code + "%"}, request, error, total_ok);
        if (!total_ok)
            return Result(false, "查询失败：" + error);
        Stmt stmt = Prepare(
            db.get(),
            "SELECT key,value,weight " + from_where + " ORDER BY weight DESC,key,value" + Paging::Sql(request), error);
        if (!stmt || !BindText(stmt.get(), 1, exact ? code : code + "%"))
            return Result(false, "查询失败：" + error);
        return Paging::Read(stmt.get(), request, false, total);
    }

    if (action == "create" || action == "update")
        phrase = Validation::NormalizeQuickPhraseText(phrase);
    if (!valid_code(code) || IsBlankQuickPhrase(phrase))
        return Result(false, "编码只能包含英文字母，短语不能为空");
    if ((action == "create" || action == "update") && !Validation::QuickPhraseFitsNamedPipe(phrase))
        return Result(false, "快捷短语不能超过 199 个 wchar 字符");
    const std::string old_code = StringValue(request, "oldCode");
    const std::string old_phrase = StringValue(request, "oldWord");
    std::string sql;
    if (action == "create")
        sql = "INSERT INTO quick_parases(key,value,weight) VALUES(?1,?2,?3)";
    else if (action == "update")
        sql = "UPDATE quick_parases SET key=?1,value=?2,weight=?3 WHERE key=?4 AND value=?5";
    else if (action == "delete")
        sql = "DELETE FROM quick_parases WHERE key=?1 AND value=?2";
    else
        return Result(false, "未知操作");

    Stmt stmt = Prepare(db.get(), sql, error);
    bool ok = stmt != nullptr;
    if (ok && action == "delete")
        ok = BindText(stmt.get(), 1, old_code) && BindText(stmt.get(), 2, old_phrase);
    else if (ok)
    {
        ok = BindText(stmt.get(), 1, code) && BindText(stmt.get(), 2, phrase) &&
             sqlite3_bind_int(stmt.get(), 3, weight) == SQLITE_OK;
        if (ok && action == "update")
            ok = BindText(stmt.get(), 4, old_code) && BindText(stmt.get(), 5, old_phrase);
    }
    ok = ok && sqlite3_step(stmt.get()) == SQLITE_DONE && sqlite3_changes(db.get()) > 0;
    if (!ok && sqlite3_extended_errcode(db.get()) == SQLITE_CONSTRAINT_UNIQUE)
        return Result(false, "相同编码和内容的快捷短语已存在");
    if (ok)
    {
        const bool user_inserted =
            action == "create" ||
            user_dictionary::is_user_inserted(user_dictionary::default_user_db_path(),
                                              user_dictionary::DictionaryKind::QuickPhrase, old_code, old_phrase);
        if (action == "delete")
            (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                                 user_dictionary::DictionaryKind::QuickPhrase, old_code, old_phrase);
        else
        {
            if (action == "update" && (old_code != code || old_phrase != phrase))
                (void)user_dictionary::record_delete(user_dictionary::default_user_db_path(),
                                                     user_dictionary::DictionaryKind::QuickPhrase, old_code,
                                                     old_phrase);
            if (user_inserted)
                (void)user_dictionary::record_user_insert(user_dictionary::default_user_db_path(),
                                                          user_dictionary::DictionaryKind::QuickPhrase, code, phrase,
                                                          weight);
            else
                (void)user_dictionary::record_weight_edit(user_dictionary::default_user_db_path(),
                                                          user_dictionary::DictionaryKind::QuickPhrase, code, phrase,
                                                          weight);
        }
    }
    const char *label = action == "create" ? "新增" : action == "update" ? "修改" : "删除";
    return Result(ok, ok ? std::string("快捷短语") + label + "成功"
                         : std::string(label) + "失败：" + sqlite3_errmsg(db.get()));
}
} // namespace

namespace
{
// 批量删除：每一条都走目标词库自己的删除路径（日志、内置词不能删之类的规则都在那里），
// 只把 action 换成 delete 再按原请求分发一遍。
json::object DeleteMany(const json::object &request)
{
    const auto *entries = request.if_contains("entries");
    if (entries == nullptr || !entries->is_array() || entries->as_array().empty())
        return BatchResult(false, "没有选中要删除的条目", 0);

    const json::string dictionary = StringValue(request, "dictionary");
    size_t deleted = 0;
    size_t failed = 0;
    std::string first_error;
    {
        DictCacheNotifyBatch batch;
        for (const auto &item : entries->as_array())
        {
            if (!item.is_object())
            {
                ++failed;
                if (first_error.empty())
                    first_error = "条目格式错误";
                continue;
            }
            const auto &entry = item.as_object();
            const std::string word = StringValue(entry, "word");
            const std::string code = StringValue(entry, "code");
            const std::string display = StringValue(entry, "display");
            json::object single = request;
            single.erase("entries");
            single["action"] = "delete";
            single["code"] = code;
            single["word"] = word;
            single["oldCode"] = code;
            single["oldWord"] = word;
            if (!display.empty())
            {
                single["display"] = display;
                single["oldDisplay"] = display;
            }
            // 单条抛异常不能把整批拖下水：已经删掉的要算数，这条记进 failed 和首个原因里。
            try
            {
                const json::object response = HandleRequest(single);
                if (response.at("ok").as_bool())
                {
                    ++deleted;
                    continue;
                }
                if (first_error.empty())
                    first_error = std::string(response.at("message").as_string());
            }
            catch (const std::exception &error)
            {
                if (first_error.empty())
                    first_error = std::string("删除失败：") + error.what();
            }
            ++failed;
        }
    }

    const std::string what = dictionary == "quick" ? "快捷短语" : "词条";
    if (failed == 0)
        return BatchResult(true, "已删除 " + std::to_string(deleted) + " 条" + what, 0);
    if (deleted == 0)
        return BatchResult(false, first_error, failed);
    // 删掉一部分也算成功，列表要刷新；没删掉的原因一并在提示里说出来。
    return BatchResult(true,
                       "已删除 " + std::to_string(deleted) + " 条" + what + "，" + std::to_string(failed) +
                           " 条未删除：" + first_error,
                       failed);
}
} // namespace

json::object HandleRequest(const json::object &request)
{
    const std::string dictionary = StringValue(request, "dictionary");
    const std::string action = StringValue(request, "action");
    if (action == "deleteMany")
        return DeleteMany(request);
    if (action == "query" && StringValue(request, "scope") == "user")
        return QueryUserEntries(dictionary, request);
    if (dictionary == "latin")
        return HandleLatin(request);
    if (action == "export")
        return ExportUserDictionary(dictionary);
    // 纯汉字导入由注音引擎出码；收不了的词库明确报错，不静默写进拼音表。
    if (action == "importHans")
    {
        if (dictionary == "english" || dictionary == "quick")
            return Result(false, "该词库不支持纯汉字导入");
        return ImportHans(request);
    }
    if (dictionary == "english")
        return HandleEnglish(request);
    if (dictionary == "quick")
        return HandleQuickPhrase(request);
    if (dictionary != "quanpin")
        return Result(false, "未知词库");
    if (action == "query")
        return QueryChinese(dictionary, StringValue(request, "code"), request);
    if (action == "import")
        return ImportChinese(request);
    return MutateChinese(request);
}
} // namespace SettingsDictionary
