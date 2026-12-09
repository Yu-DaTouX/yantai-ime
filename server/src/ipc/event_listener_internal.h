#pragma once

// event_listener*.cpp 之间共享的内部声明：拆分前同在 event_listener.cpp 里、现在跨文件使用的状态、类型与函数。
// 生产代码只给 server/src/ipc/event_listener*.cpp 包含；另允许覆盖任务分级纯策略的
// server/tests/src/test_task_classes.cpp 包含，其余地方不要引用。

#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "ipc.h"
#include "ipc/async_request_origin.h"
#include "ipc/candidate_selection_policy.h"
#include "ipc/candidate_text_policy.h"
#include "ipc/candidate_ui_owner.h"
#include "ipc/english_gloss_policy.h"
#include "ipc/event_listener_task_class.h"
#include "ipc/traditional_variant_expansion_policy.h"
#include "ipc/event_listener.h"
#include "ipc/traditional_variant_choice_policy.h"
#include "engine/contracts/v_mode_input.h"
#include "window/caret_state_indicator_policy.h"

// IPC logging is compiled out. The macros still have to *mention* their arguments, otherwise every
// parameter of the log helpers below is unreferenced (C4100). sizeof keeps the arguments in an
// unevaluated context, so nothing is computed and no side effect runs — only the name is used.
template <typename... Args> int FanyIpcDiscardLogArgs(const Args &...);
#define FANY_IPC_LOG_RAW(message) ((void)sizeof(FanyIpcDiscardLogArgs(message)))
#define FANY_IPC_LOGW(message) ((void)sizeof(FanyIpcDiscardLogArgs(message)))
#define FANY_IPC_LOGF(...) ((void)sizeof(FanyIpcDiscardLogArgs(__VA_ARGS__)))

namespace event_listener_detail
{
using AsyncRequestOrigin = FanyImeIpc::AsyncRequestOrigin;

extern bool g_quick_phrase_triggered;
extern bool g_radical_mode_triggered;
extern bool g_date_time_mode_triggered;
extern bool g_emoji_mode_triggered;
extern bool g_kaomoji_mode_triggered;
extern bool g_symbol_mode_triggered;
extern bool g_y_mode_triggered;
// The other native language's session, parked by a language cycle so switching
// back neither rebuilds the engine nor reopens msime.db on the key path. Worker
// thread only, like g_inputSession; a task that recreates the session from
// config drops it, since a scheme or profile change makes it stale.
extern bool g_english_input_mode;
// English-line glosses are a cache keyed by the candidate's Chinese text, not the current page's
// results: the next keystroke's page mostly repeats the same words, and rebuilding it without
// their glosses first made the line flicker once the lookup answered. Bounded.
constexpr size_t kMaxEnglishGlossCache = 2048;
struct EnglishGlossEntry
{
    std::string text;
    // 随包覆盖表标了「-」：这个词不显示英文行。
    bool hidden = false;
};
extern std::unordered_map<std::string, EnglishGlossEntry> g_english_gloss_cache;
extern std::string g_english_gloss_signature;
// 日期页：选中混输里的「📅日期」入口后，候选框换成整组日期时间格式。不动输入串，
// 和下面的英文词义清单页互斥，共用 g_translation_saved_* 保存的候选与页码，退出时原样放回。
extern bool g_date_time_page_active;
extern std::string g_date_time_page_keyword;
// 英文词义清单页（Ctrl+Shift+Enter）：选中一个候选后把候选框换成它在这个词下的全部英文词义。
// 和日期页一样不动输入串，两者互斥；退出时把进入前那一屏的候选、页码与高亮原样放回。
// 清单页不占 ui.items（那一屏还要留着选词时判断是哪条中文字），只把 senses 画成 page_views。
extern bool g_english_senses_page_active;
extern std::string g_english_senses_page_word;
extern std::vector<FanyImeIpc::EnglishSense> g_english_senses_page_senses;
extern std::vector<WordItem> g_translation_saved_items;
extern int g_translation_saved_page_index;
extern int g_translation_saved_selected_index;
extern bool g_translation_saved_selection_started;
extern bool g_dedicated_english_answer_pending;
extern int g_authoritative_cn_mode;

// 候选词英文上屏（英文行 + 词义清单）是否在用：英文行开着，或两条键位里至少一条绑定了键。
// 关掉时候选页不必去查释义，释义缓存也照旧清掉。
bool EnglishGlossFeatureEnabled();
// 日期页或英文词义清单页正占着候选框：items 不是这次输入的候选，异步结果不能往里合并，也不能按会话扩展。
bool IsCandidateSubPageActive();
// 把界面线程记下的鼠标操作落到 candidate_ui.selection_started。工作线程每取一个任务先调一次，
// 这样排在鼠标操作之前入队的异步结果也看得到它。
void LatchCandidateUiInteraction();
// 异步候选（云、AI、英文、混输、重排）能否改动当前列表：子页占着或用户已开始选词时都不行。
bool CanMergeAsyncCandidates();
bool IsUiLessMode();
void ApplyUiLessFromPacket(const FanyImeNamedpipeData &pipe_data);
void RequestShowCandidateWindow();
void HideCandidateWindowAndDropItems();
bool IsQuickPhraseCompositionActive(const std::string &raw);
// U 模式（部件拆字反查）：u / Shift+U 的唤醒标记仍在，且输入串以 u 或 U 开头。U 之后的字符不看。
bool IsRadicalCompositionActive(const std::string &raw);
bool IsDateTimeCompositionActive(const std::string &raw);
bool IsEmojiCompositionActive(const std::string &raw);
bool IsKaomojiCompositionActive(const std::string &raw);
// S 模式（符号快捷输入）：唤醒键 S 之后是一串字母编码。
bool IsSymbolCompositionActive(const std::string &raw);
bool IsYModeCompositionActive(const std::string &raw);
bool IsYModeInput(const std::string &raw);
// 当前方案下哪个前缀开启 V 模式，和发给 TSF 的 VModeChanged 是同一个值。
FanyImeVModeInput::Trigger CurrentVModeTrigger();
bool IsVModeCompositionActive(const std::string &raw);
void ClearSpecialModeTriggers();
bool IsSpecialModeCompositionActive(const std::string &raw);

void PublishCandidateUiOwner(uint64_t client_id, uint64_t activation_epoch);
FanyImeIpc::CandidateUiOwner SnapshotCandidateUiOwner();
bool CandidateUiOwnerIsCurrent(const FanyImeIpc::CandidateUiOwner &owner);
void PublishStatusSnapshotValue(int packed_state);
void SetEnglishInputMode(bool enabled);
void RememberClientStatusSnapshot(uint64_t client_id, int packed_state);
void ForgetClientStatusSnapshot(uint64_t client_id);
int RecallClientStatusSnapshot(uint64_t client_id);
void PostCaretStateBadge(FanyImeUi::CaretStateBadge badge, int x, int y);

void UpdateCloudInput(const std::string &input, uint64_t client_id = 0, uint64_t activation_epoch = 0);
void UpdateEnglishInput(const std::string &input, uint64_t client_id = 0, uint64_t activation_epoch = 0,
                        bool dedicated_mode = false);
// 混输（英文、emoji、颜文字、日期时间）的查询请求；request.input 为空表示取消。
void UpdateMixedInput(MixedCandidates::Request request, uint64_t client_id = 0, uint64_t activation_epoch = 0);
AsyncRequestOrigin FindCloudRequestOrigin(const std::string &input, uint64_t generation);
AsyncRequestOrigin FindEnglishRequestOrigin(const std::string &input, uint64_t generation);
AsyncRequestOrigin FindMixedRequestOrigin(const std::string &input, uint64_t generation);
// 不属于当前候选列表的文字的输出形式：繁体字符集下做简转繁，日语方案原样输出。这类文字有只有一条译义时
// 直接上屏的那条译义、AI 上下文、按键原串。当前候选列表里的某条候选（含译文页上列出的译义）不要用它，
// 用 CandidateOutputText；造词前缀用 creating_word.prefix_text。
std::string CandidateTextForOutput(const std::string &text);
// 当前候选列表是 U 模式（部件拆字）的结果：唤醒标记仍在、输入串以大写 U 开头，且不在译文页上。
// 组合一旦被 reset_state 或 ClearSpecialModeTriggers 清掉就回 false，要在清之前判。
bool IsRadicalCandidateListActive();
// 当前显示的候选用的字形（"traditional" 或 "simplified"）：主列表是组页时记下的（CandidateListCharacterSet），
// 译文页、日期页是当前配置。显示、上屏以及与显示文字比较的第一写法都按它取。只在任务线程上调用。
// 选词时要在推进组合、为下一段重新组页之前取，之后读到的是下一张列表的字形。
const std::string &ShownCandidateCharacterSet();
// 当前候选列表里一条候选的显示与上屏文字，字形取 ShownCandidateCharacterSet。
// 不做简转繁时（简体、日语方案、U 模式拆字结果）是 word；繁体时是展开填的写法，没展开的候选转成繁体。
// 同一条候选的显示文字与上屏文字都要取自这里，两者才一致。要在 reset_state 之前取，理由同
// IsRadicalCandidateListActive。只在任务线程上调用。
std::string CandidateOutputText(const WordItem &item);
// 按当前候选列表组页时的字形把候选展开成每种写法一项（规则见 FanyImeIpc::ExpandTraditionalVariants）；
// 不做简转繁时原样返回。
std::vector<WordItem> WithTraditionalVariants(std::vector<WordItem> items);
// 同 WithTraditionalVariants，字形取 character_set（"traditional" 或 "simplified"），不读配置。
std::vector<WordItem> WithTraditionalVariantsFor(std::vector<WordItem> items, const std::string &character_set);
// 在每组写法只占一项的列表上做 reorder（apply_fixed_positions、place_quick_phrases 这类按 word 删插的
// 重排），再按组页时的字形重新展开（规则见 FanyImeIpc::ReorderAsOneItemPerWord）。items 可以是已展开的
// ui.items；不做简转繁时等于直接 reorder(items)。
void ReorderCandidatesAsOneItemPerWord(std::vector<WordItem> &items,
                                       const std::function<void(std::vector<WordItem> &)> &reorder);
// 当前候选列表组页时的字形、方案、U 模式拆字列表状态与繁体写法地区，交给 FanyImeIpc 里填写法与判定
// 异步插入的纯函数。
FanyImeIpc::CandidateSpellingSettings CandidateListSpellingSettings();
// 当前候选列表是按繁体组的页时，给一条要插进列表的云或 AI 候选填上排序后的第一写法；否则原样返回
// （规则见 FanyImeIpc::WithFirstTraditionalSpellingOf）。
WordItem WithFirstTraditionalSpelling(WordItem item);
// 一段简体文字整串的第一写法：ShownCandidateCharacterSet 是繁体（非日语方案）时取排序后的第一种写法，
// 否则原样返回。不看 U 模式：造词前缀不来自拆字结果。
std::string FirstSpellingOfText(const std::string &text);
// 一段简体文字整串按当前地区排序（不计写法记录）的第一种繁体写法，不看字形设置；没有写法时原样返回。
std::string RegionalFirstSpellingOfText(const std::string &text);
// 当前造词已选部分（GlobalIme::composition.creating_word）的简体底词、显示文字与第一写法标记。
// ShownCandidateCharacterSet 与第一段选中时不同，第一写法标记为 false，上屏按显示的文字拼接。
FanyImeIpc::ChosenText CreatingWordChosenText();
// 本地神经重排历史，不参与联网请求；焦点会话变化时清空。
void NoteRescoringContextKeySource(uint64_t client_id, uint64_t activation_epoch);
void AppendRescoringContext(const std::string &committed_word);
// 选中 item 这一刻的候选环境，判定要不要读写繁体写法记录（见 FanyImeIpc::RemembersVariantChoices）。
// 要在 reset_state 之前取，理由同 IsRadicalCandidateListActive。
FanyImeIpc::VariantChoiceScope CurrentVariantChoiceScope(const WordItem &item);
// current_output_text 是造词前缀的输出文字（creating_word.prefix_text），原样放进管道。
std::wstring BuildCreateWordPipePayload(const std::string &remaining_raw_input_with_cases,
                                        const std::string &current_output_text);

// event_listener_candidates.cpp
void EnsureCandidatePageReady();
std::wstring BuildUiLessCandidatePageW();
void RefreshCandidatePageUi(bool show_window);

// event_listener_pipes.cpp
void WakeNamedPipeListenersForShutdown();
// event_listener_english_gloss.cpp
// 当前高亮候选的中译英释义原文（没有时为空）。只在任务线程上调用。
std::string HighlightedEnglishGloss();
// 英文行右侧的淡色提示（跟着 [keybindings] commit_english 走），未绑定或写错时为空。
std::wstring EnglishLineHint();
// Ctrl+Enter：上屏英文行显示的那一条词义。没有释义时返回 false（这颗键什么都不做）。
bool CommitEnglishLine(uint64_t client_id, uint64_t activation_epoch);
// Ctrl+Shift+Enter：把候选框换成当前高亮候选的英文词义清单；没有释义时也打开（清单显示「没有英文释义」）。
bool EnterEnglishSensesPage(uint64_t client_id, uint64_t activation_epoch);
// 上屏一段英文：只覆盖部分拼音时把这一段换成英文，剩下的拼音继续组字；不调频、不写用户词库。
// 调用前必须已经退出清单页（它按当前页的高亮候选算组合怎么推进）。
bool CommitEnglishGlossText(const std::string &english, uint64_t client_id, uint64_t activation_epoch);
// 把清单页开关告诉当前候选属主（TSF 只在这条打开时把 Esc / Backspace 交给服务端）。
void NotifyEnglishSensesPage(bool active);

} // namespace event_listener_detail

namespace FanyNamedPipe
{
enum class PageMoveResult
{
    Unchanged,
    // An expansion filled out the current page; the page index did not move.
    CurrentPageRefilled,
    Moved,
};

// event_listener_candidates.cpp
// 当前候选列表按哪种字形显示（"traditional" 或 "simplified"），PrepareCandidateList 每次组页、
// RespellCandidatesForCharacterSetChange 切换字形时记下；还没组过页时是空串。只在任务线程上调用。
const std::string &CandidateListCharacterSet();
std::string CurrentRankingContextKey();
std::string EnglishRankingContextKey();
// 混输英文槽位：按小写输入记（Y 模式去掉前缀），是英文在候选列表里的下标，上限是首页末位。
std::string EnglishInputKey();
int EnglishSlotMaximum();
FanyImeIpc::EnglishPlacement CurrentEnglishPlacement(const std::vector<WordItem> &items);
// 只判断 ExpandCandidatesKeepingPagePosition 还有没有可能展开出新候选，不改任何状态。
bool CanExpandCandidatesKeepingPagePosition();
bool ExpandCandidatesKeepingPagePosition();
PageMoveResult MoveCandidatePage(int offset);
// 把当前页挪到卷轴展开面板里点中的那个候选所在的页，返回它在页内的下标；核对不上返回 -1。
int MoveToExpandedCandidate(int absolute_index, const std::wstring &expected_text);
std::pair<std::string, std::string> RankingKeysForCandidate(const WordItem &item);

// event_listener_worker.cpp
void NoteTopCommitPushed(uint64_t client_id, uint64_t activation_epoch);
void EnqueueTask(TaskType type, const FanyImeNamedpipeData &pipeData, uint64_t activation_epoch);
// ranking_candidates 为空时按当前候选页排位。
void EnqueueAdjustCandidateRankingTask(bool english, const std::string &context_key, const std::string &entry_key,
                                       const std::string &word, uint64_t client_id, uint64_t activation_epoch,
                                       const std::vector<WordItem> *ranking_candidates = nullptr);
// 长词前缀补全（#1343）选中后的调频：只把它在自己的完整读音 key 下升到组内首位，不按排位挪位置。
void EnqueueBumpPinyinWeightTask(const std::string &key, const std::string &word, uint64_t client_id,
                                 uint64_t activation_epoch);
void EnqueueLearnEnteredEnglishWordTask(const std::string &word);
// 快捷短语组的调频。word 非空：选中了组里的这一条，first_in_group 表示它本来就排在组首；
// word 为空：越过整组选了普通候选，ordinary_rank 是它在普通候选里的名次。
void EnqueueLearnQuickPhraseOrderTask(const std::string &code, const std::string &word, bool first_in_group,
                                      int ordinary_rank, uint64_t client_id, uint64_t activation_epoch);
// 混输英文槽位的调频。selected_index 为空：选中了占槽位的英文（english_index），按名次前移；
// 否则越过了英文选了 selected_index 处的候选，英文后退一位。
void EnqueueLearnEnglishSlotTask(const std::string &code, int english_index, std::optional<int> selected_index,
                                 uint64_t client_id, uint64_t activation_epoch);
// 日期时间格式的调频：选中了 format_id（WordItem::pinyin）那种格式。
void EnqueueLearnDateTimeOrderTask(const std::string &format_id, uint64_t client_id, uint64_t activation_epoch);
// 从用户日志库查繁体写法记录的查询函数。每次调用都在调用线程上查日志库。
const FanyImeIpc::RememberedSpellingLookup &RememberedSpellingFromUserJournal();
// 下面四个函数的 scope 都由调用方在 reset_state 之前取（见 CurrentVariantChoiceScope）。
// 选中 item 之后，按 FanyImeIpc::VariantChoiceForSelection 记下或删掉写法记录。要改时在调用线程上算好改动，
// 交给后台写线程，不等写完就返回：写完之前查到旧记录。写入失败时重试，都失败时记一条诊断日志。没有改动时不入队。
// 只在任务线程上调用。
void EnqueueRememberOrForgetSelectedTraditionalVariant(const FanyImeIpc::VariantChoiceScope &scope,
                                                       const WordItem &item);
// 造好的词（键 key、简体词 word）以 committed_text 上屏之后，按 FanyImeIpc::VariantChoiceForComposedWord
// 记下或删掉写法记录。写入方式与线程要求同上一个函数：写完之前查到旧记录。
void EnqueueRememberOrForgetComposedTraditionalVariant(const FanyImeIpc::VariantChoiceScope &scope,
                                                       const FanyImeIpc::ComposedWordSegments &segments,
                                                       const std::string &key, const std::string &word,
                                                       const std::string &committed_text);
// 置顶或固定 item 之后，按 FanyImeIpc::VariantChoiceForSelection 记下或删掉写法记录。在调用线程上直接写日志库，
// 返回之后再查记录读到的就是改过的样子。
void RememberOrForgetSelectedTraditionalVariant(const FanyImeIpc::VariantChoiceScope &scope, const WordItem &item);
// 删除候选 item 之后，按 FanyImeIpc::VariantChoiceWordToForgetOnDelete 删掉它的底词在所有键下的写法记录。
// 在调用线程上直接写日志库，返回之后再查记录读到的就是改过的样子。
void ForgetTraditionalVariantsOfDeletedCandidate(const FanyImeIpc::VariantChoiceScope &scope, const WordItem &item);

// event_listener_keys.cpp
// 把译文页或日期页换回进入之前的那一屏，进入之后切过字形时按当前字形换写法；都没打开时什么都不做。
void ExitCandidateSubPage();
// 选中「📅日期」入口：候选框换成 keyword 这组的全部格式。查不到格式时返回 false，候选框不动。
bool EnterDateTimeCandidatePage(const std::string &keyword);
// 日期页上置顶、固定位置之后按新顺序重查，页码和高亮位留在原处。
void RebuildDateTimeCandidatePage();
// 工具栏语言按钮：开了中日英循环时和循环热键走同一步，否则仍是中英二态切换。
void HandleToolbarLanguageToggle(bool from_ime_enabled);

// event_listener.cpp
bool SendUiLessCompositionToClient(uint64_t client_id, uint64_t activation_epoch, uint64_t request_id);
// UI-less only: tell the candidate owner that its page changed outside a key reply, so the host redraws the list
// that digits and Space now commit from. A no-op for clients that draw nothing themselves.
void PushUiLessCandidatesToOwner();

// 拆分前 event_listener.cpp 里的前置声明，定义分布在各个 event_listener*.cpp。
void PrepareCandidateList(uint64_t client_id, uint64_t activation_epoch);
// 当前候选列表记下的字形与配置不同（组字途中切换了简繁）时，记下当前字形。这张列表组页时按字形展开过写法的，
// 在它上面按当前字形换写法：候选的先后顺序不变；写法全归列表里别的底词的候选（「余」「馀」同在列表时的「馀」）
// 切到繁体时不出现，切回简体也找不回来，要到下一次组页；高亮移到原来那个底词的写法组组首，新列表里没有它时
// 移到第一页第一项。没展开过写法的列表（V 模式、日期时间等）连同页码与高亮原样不动。然后刷新本页、
// 显示并推给 UI-less 宿主，返回 true；列表为空、在译文页或日期页上、列表不随字形变（见
// FanyImeIpc::CandidateListFollowsCharacterSet）、属主已失效时什么都不做，返回 false。
// 只在任务线程上调用。
bool RespellCandidatesForCharacterSetChange();
void HandleImeKey(uint64_t client_id, uint64_t activation_epoch, uint64_t request_id);
void ClearState();
void EditTranslationBackspace();
void ProcessSelectionKey(UINT keycode, uint64_t client_id, uint64_t activation_epoch, int forced_index_in_page = -1);
void WaitForCandidateRenderSync(UINT keycode);
void ApplyRescoredOrder();
// 用当前会话状态重查一次候选；候选没变就不动 UI。
// 调用方负责前置守卫（选词中/造词/子页、owner 有效性）。返回是否重发了候选页。
bool RequeryCandidatesAfterAsyncMerge(const FanyImeIpc::CandidateUiOwner &owner);
void ApplyEnglishCandidates(std::vector<WordItem> candidates, const std::string &input, uint64_t generation);
void ApplyCandidateTranslations(std::vector<EnglishIme::TranslationResult> results, uint64_t generation);
void ApplyMixedCandidates(MixedCandidates::Result result, const std::string &input, uint64_t generation);
void EnqueueStoreUserPhraseTask(const std::string &pinyin, const std::string &word, bool pinyin_is_canonical = false);
bool ResolveCandidateItem(int one_based_index, WordItem &item);
// 表情面板（event_listener_stickers.cpp）：状态、开关、按键与选中上屏。
bool IsStickerPanelActive();
// 有候选窗时打开面板，已打开则关闭；配置关掉或库没打开时什么都不做。
void ToggleStickerPanel();
void CloseStickerPanel();
// 面板打开时按 1–8：index 从 0 起，对应本页第几张。
void CommitStickerPanelItem(int index);
// 面板打开时的按键。返回 true 表示这颗键归面板并已处理（调用方回 NavigationIgnored）。
bool HandleStickerPanelKey(unsigned keycode, wchar_t wch);
// 翻页（点击页码两侧箭头或滚轮）：+1 上一页，-1 下一页。
void StepStickerPanelPage(int delta);
// 快速回复：把当前首选候选命中的第一张表情直接上屏（记 pick、清空组合）。没有命中时什么都不做。
void SendFirstStickerForCurrentCandidate();
// 缩略图右键菜单：「这个词别再出这张」与收藏/取消收藏。菜单本身是 Direct2D 的 popup，
// 面板窗口过程只把点击结果传回到这里。
void BlockStickerPanelItem(int index);
void ToggleStickerPanelFavorite(int index);
bool SendCurrentDataToClient(uint64_t client_id, uint64_t activation_epoch, uint64_t request_id);
} // namespace FanyNamedPipe
