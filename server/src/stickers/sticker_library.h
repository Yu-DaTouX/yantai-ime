#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;

// 本地表情库：纯逻辑，不碰窗口、不碰按键。图片放 <数据目录>/stickers/<包目录>/，元数据在
// <数据目录>/stickers/stickers.db（SQLite，WAL）。设置进程写、Server 读同一条库，Server 在每次
// 查询前用 PRAGMA data_version 发现外部改动并重建内存索引。
//
// 打分照 docs/stickers-design.md 第 5 节：
//   score = max(标签权重 × 命中度) + 0.5 × log2(1 + picks) + 0.1 × recency + 0.05 × favorite − penalty
namespace stickers
{
// 标签来源，对应设计稿第 4 节的表格。存进库时用 TagSourceName 的字符串。
enum class TagSource
{
    Manual,    // 手工标的，最终依据
    Pack,      // 包自带
    Ocr,       // 图中原文
    Emoji,     // 由 emoji 桥接上的同义标签
    AiScene,   // 看图模型推测的「别人说什么时回你」
    AiEmotion, // 看图模型推测的情绪
    Look,      // 外观（粉发、熊猫头），只用于面板搜索
    Learned    // 从使用里学到的
};

const char *TagSourceName(TagSource source); // manual / pack / ocr / emoji / ai_scene / ai_emotion / look / learned
bool ParseTagSource(const std::string &name, TagSource *source);

// 基础权重（设计稿第 4 节）。ai_scene / ai_emotion 确认后抬到 0.9 / 0.6。
double BaseWeight(TagSource source, bool confirmed);

struct Tag
{
    std::string text;
    std::string pinyin;   // 连写、小写、无声调，如 wodene
    std::string initials; // 每字首字母，如 wdn
    TagSource source = TagSource::Manual;
    bool confirmed = false;
    double weight = 1.0;
};

struct Sticker
{
    int64_t id = 0;
    int64_t pack_id = 0;
    std::string pack_name;
    std::string file; // 包目录下的文件名（UTF-8）
    std::string path; // 绝对路径（UTF-8），面板直接拿去解码
    std::string sha256;
    int width = 0;
    int height = 0;
    bool animated = false;
    bool favorite = false;
    int64_t created_at = 0;
    int64_t last_used_at = 0;
    int use_count = 0;
    std::vector<Tag> tags;
};

struct Pack
{
    int64_t id = 0;
    std::string name;
    std::string dir; // stickers/ 下的目录名
    bool enabled = true;
    int sort = 0;
    int sticker_count = 0;
};

// 面板分组栏用：一个包的概况加上它的首图。首图是包里最早导入（id 最小）的一张，
// 新导入的图不会把分组图标换来换去；空包没有封面。
struct PackCover
{
    int64_t pack_id = 0;
    std::string name;
    bool enabled = true;
    std::string cover_path; // 绝对路径（UTF-8）；包里没有图时为空
    int sticker_count = 0;
};

// 查询结果：score 是设计稿第 5 节的合成分；match 与 matched_tag 说明它为什么被召回，
// 面板上可以标一句「因为『绝了』」。
struct ScoredSticker
{
    Sticker sticker;
    double score = 0.0;
    double match = 0.0;
    std::string matched_tag;
};

// 标签保存时算拼音与首字母。纯字母数字的标签按小写处理，认不出的字跳过。
void Annotate(const std::string &text, std::string *pinyin, std::string *initials);

class StickerLibrary
{
  public:
    enum class Filter
    {
        All,         // 全部：按包 sort，再按导入时间倒序
        Favorites,   // 收藏
        Recent,      // 最近使用；还没有使用记录时退化成最新导入
        Unconfirmed, // 待确认：还有未确认的自动标签
    };

    struct ImportResult
    {
        int64_t pack_id = 0;
        int imported = 0;
        int skipped = 0; // 库里已有同样内容的图（sha256 相同）
        int failed = 0;
        std::string error;
    };

    StickerLibrary() = default;
    ~StickerLibrary();
    StickerLibrary(const StickerLibrary &) = delete;
    StickerLibrary &operator=(const StickerLibrary &) = delete;

    // data_dir 是数据根目录（不是 stickers 目录）；others_db_path 用来建 emoji 桥，可以留空。
    // 首次打开会建目录与表；同一进程里可以开多个实例指向同一目录（设置进程与 Server 就是这样）。
    bool Open(const std::filesystem::path &data_dir, const std::filesystem::path &others_db_path);
    void Close();
    bool IsOpen() const;

    // ---- 包 ----
    std::vector<Pack> Packs() const;
    // 按包的 sort 顺序给出每个包的首图（分组栏图标）；不论是否启用都返回，调用方筛 enabled。
    std::vector<PackCover> PackCovers() const;
    // 导入一个文件夹：文件夹名当包名；同一个目录再导一次会并进同一个包（图按 sha256 去重）。
    ImportResult ImportFolder(const std::filesystem::path &folder);
    // 导入一批文件：全进 pack_name 这个包，没有就新建。
    ImportResult ImportFiles(const std::vector<std::filesystem::path> &files, const std::string &pack_name);
    bool SetPackEnabled(int64_t pack_id, bool enabled);
    // 按给定顺序重写 sort；没列出来的包排在后面、相对顺序不变。
    bool ReorderPacks(const std::vector<int64_t> &pack_ids);
    // 连图片文件、标签和使用记录一起删。
    bool DeletePack(int64_t pack_id);

    // ---- 表情 ----
    std::vector<Sticker> List(Filter filter, size_t limit) const;
    std::vector<Sticker> ListByPack(int64_t pack_id, size_t limit) const;
    // 面板分页：按 List 同一套顺序取 [offset, offset+limit) 这一段。库有几万张时，
    // 面板只按页取自己要看的那几张，不把整库复制一遍。pack_id 为 0 表示不限包。
    std::vector<Sticker> Page(Filter filter, int64_t pack_id, size_t offset, size_t limit) const;
    // 面板页码要用：这个范围里一共多少张。只数不复制。
    size_t Count(Filter filter, int64_t pack_id = 0) const;
    bool Get(int64_t sticker_id, Sticker *sticker) const;
    bool SetFavorite(int64_t sticker_id, bool favorite);
    bool DeleteSticker(int64_t sticker_id);

    // ---- 标签 ----
    // 同一个 (图, 文本) 再写一次就是覆盖：来源、确认状态、权重按这次给的算。
    bool AddTag(int64_t sticker_id, const std::string &text, TagSource source, bool confirmed);
    // 改文本：拼音和首字母重算，来源、确认状态、权重不动。
    bool RenameTag(int64_t sticker_id, const std::string &old_text, const std::string &new_text);
    bool SetTagConfirmed(int64_t sticker_id, const std::string &text, bool confirmed);
    bool RemoveTag(int64_t sticker_id, const std::string &text);

    // ---- 查询 ----
    // 打字联想：term 是候选的最后一个词（中文，也接受拼音串）。look 标签不参与，blocked 直接排除。
    std::vector<ScoredSticker> Query(const std::string &term_utf8, size_t limit) const;
    // 面板内搜索：含 look 标签，支持拼音与首字母；不看使用记录，也不看 blocked。
    std::vector<ScoredSticker> Search(const std::string &query, size_t limit) const;
    std::vector<ScoredSticker> Recent(size_t limit) const;
    std::vector<ScoredSticker> Favorites(size_t limit) const;
    // 某个词下被「这个词别再出这张」挡掉的图。Query 已经不返回它们，但「最近使用 / 其余」
    // 那两路是通用列表，面板要用这个集合再剔一遍。
    std::vector<int64_t> BlockedForTerm(const std::string &term_utf8) const;

    // ---- 学习 ----
    // 用户在 term 下选了这张图：picks+1；同词同图连续三次写成 learned 标签；
    // shown_ids 前三位里没被选中的 impressions+1。
    bool RecordPick(const std::string &term_utf8, int64_t sticker_id, const std::vector<int64_t> &shown_ids);
    // 「这个词别再出这张」。
    bool Block(const std::string &term_utf8, int64_t sticker_id);

    // 进程内共用的那个实例（Server 与设置进程各自一个）。Open 由调用方负责。
    static StickerLibrary &Shared();

  private:
    // List / Page 共用的排序与筛选；调用方已持有 mutex_。
    std::vector<size_t> OrderedIndicesLocked(Filter filter) const;
    bool InFilter(const Sticker &sticker, Filter filter) const;
    struct UsageRow
    {
        int picks = 0;
        int impressions = 0;
        bool blocked = false;
        int streak = 0; // 同一个词下连续选中这张的次数
        int64_t last_at = 0;
    };
    // 索引里的标签位置：哪张图、它的第几个标签。
    struct TagRef
    {
        size_t sticker = 0;
        size_t tag = 0;
    };

    // 调用前必须已经持有 mutex_。
    void CloseLocked();
    // 索引缓存：const 的查询也会重建它，所以整体标 mutable。
    void RebuildIndexLocked() const;
    void RefreshIndexIfChangedLocked() const;
    bool ExecuteLocked(const char *sql) const;
    bool WriteUsageLocked(const std::string &term, int64_t sticker_id, const UsageRow &row) const;
    void LoadEmojiBridgeLocked();
    // 一张图被召回的理由：命中的标签、命中度、那一项的权重。
    struct Match
    {
        double match = 0.0;
        double weight = 0.0;
        std::string tag;
    };
    // panel_search 决定 look 标签是否参与召回。
    void CollectMatchesLocked(const std::string &query, bool panel_search, std::map<size_t, Match> *out) const;
    std::vector<ScoredSticker> RankLocked(const std::string &query, size_t limit, bool panel_search) const;
    static int64_t NowSeconds();

    mutable std::mutex mutex_;
    bool open_ = false;
    std::filesystem::path root_; // <data_dir>/stickers
    std::filesystem::path others_db_path_;
    sqlite3 *db_ = nullptr;

    // emoji 桥：others.db 的 emoji_pinyin（key 是拼音、value 是 emoji），只留可查的字母部分当键。
    bool emoji_bridge_loaded_ = false;
    std::map<std::string, std::vector<std::string>> emoji_by_pinyin_;

    mutable std::vector<Pack> packs_;
    mutable std::vector<Sticker> stickers_;
    mutable std::map<int64_t, size_t> index_by_id_;
    mutable std::map<std::string, std::vector<TagRef>> by_text_;
    mutable std::map<std::string, std::vector<TagRef>> by_pinyin_;
    mutable std::map<std::string, std::vector<TagRef>> by_initials_;
    mutable std::map<std::pair<std::string, int64_t>, UsageRow> usage_;
    mutable int64_t data_version_ = -1;
};
} // namespace stickers
