#include "settings/native/native_page_stickers.h"
#include "settings/native/native_page_skin_common.h"

#include "settings/native/native_page_help_widgets.h"
#include "stickers/sticker_auto_tag.h"

#include "msimeui/DeviceResources.h"
#include "msimeui/Window.h"
#include "utils/common_utils.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

// 「表情包」页：开关、包列表、缩略图网格与单张详情。原来的网页设置页没有这一页，卡片与工具条沿用
// 词库页的样式（native_page_dictionary.cpp），内容按 docs/stickers-design.md 第 2.4 节。
namespace native_settings
{
namespace
{
using stickers::Pack;
using stickers::Sticker;
using stickers::StickerLibrary;
using stickers::Tag;
using stickers::TagSource;

// 网格里一格与它的间隔（DIP）。缩略图解码到 72 像素，画进 68 的框里留一圈边。
constexpr float kCell = 76.0f;
constexpr float kCellGap = 8.0f;
constexpr float kThumbBox = 68.0f;
constexpr UINT kThumbPixels = 72;
constexpr size_t kMaxGridItems = 300;

std::wstring Wide(const std::string &utf8)
{
    return Widen(utf8);
}

std::wstring WidePath(const std::string &utf8)
{
    return std::filesystem::path(std::filesystem::u8path(utf8)).wstring();
}

std::wstring Trim(const std::wstring &text)
{
    const size_t first = text.find_first_not_of(L" \t\r\n　");
    if (first == std::wstring::npos)
        return {};
    const size_t last = text.find_last_not_of(L" \t\r\n　");
    return text.substr(first, last - first + 1);
}

// ---------------------------------------------------------------------------------
// 页签：全部 / 收藏 / 最近 / 待确认（.dict-tab 的样子）
// ---------------------------------------------------------------------------------
class FilterTabs : public msimeui::Visual
{
  public:
    using SelectHandler = std::function<void(stickers_page::GridFilter)>;

    void SetOnSelect(SelectHandler handler)
    {
        onSelect_ = std::move(handler);
    }

    void SetSelected(stickers_page::GridFilter filter)
    {
        if (selected_ == filter)
            return;
        selected_ = filter;
        InvalidateVisual();
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        return {availableSize.width, 9.0f + LineHeight(TabStyle()) + 9.0f + 2.0f + CssBorder()};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const Palette &p = CurrentPalette();
        const float border = CssBorder();
        FillRect(dr, {bounds_.x, bounds_.y + bounds_.height - border, bounds_.width, border}, p.border);
        const auto &filters = stickers_page::Filters();
        for (size_t i = 0; i < filters.size(); ++i)
        {
            const RectF tab = RectFor(i);
            const bool active = filters[i].first == selected_;
            DrawTextInRect(dr, filters[i].second, TabStyle(), tab, active ? p.text : p.textMuted, true);
            if (active)
                FillRect(dr, {tab.x, tab.y + tab.height - 2.0f, tab.width, 2.0f}, p.accent);
        }
    }

    bool OnMouseDown(const POINT &point, WPARAM) override
    {
        pressed_ = HitTab(point);
        return pressed_ != kNone;
    }

    bool OnMouseUp(const POINT &point, WPARAM) override
    {
        const size_t hit = HitTab(point);
        const bool clicked = hit == pressed_ && hit != kNone;
        pressed_ = kNone;
        if (clicked && onSelect_)
        {
            const auto handler = onSelect_;
            handler(stickers_page::Filters()[hit].first);
        }
        return true;
    }

    HCURSOR GetCursor() const override
    {
        return LoadCursor(nullptr, IDC_HAND);
    }

  private:
    static constexpr size_t kNone = static_cast<size_t>(-1);

    static TextStyle TabStyle()
    {
        TextStyle style = ControlStyle();
        style.size = kFontSectionTitle;
        return style;
    }

    RectF RectFor(size_t index) const
    {
        const auto &filters = stickers_page::Filters();
        float x = bounds_.x + 18.0f;
        for (size_t i = 0; i < index && i < filters.size(); ++i)
            x += MeasureTextWidth(filters[i].second, TabStyle()) + 34.0f + 4.0f;
        const float width = MeasureTextWidth(filters[(std::min)(index, filters.size() - 1)].second, TabStyle()) + 34.0f;
        return {x, bounds_.y, width, bounds_.height - CssBorder()};
    }

    size_t HitTab(const POINT &point) const
    {
        if (!window_)
            return kNone;
        const PointF dip = window_->ClientPixelsToDips(point);
        for (size_t i = 0; i < stickers_page::Filters().size(); ++i)
        {
            if (Contains(RectFor(i), dip))
                return i;
        }
        return kNone;
    }

    stickers_page::GridFilter selected_ = stickers_page::GridFilter::All;
    size_t pressed_ = kNone;
    SelectHandler onSelect_;
};

// ---------------------------------------------------------------------------------
// 缩略图缓存：WIC 解到 72 像素的首帧，按 D2D 设备缓存成位图
// ---------------------------------------------------------------------------------
class ThumbnailCache
{
  public:
    static ThumbnailCache &Instance()
    {
        static ThumbnailCache cache;
        return cache;
    }

    // 换了设备（窗口重建、合成目标重建）时旧位图不能再画：设备对不上就重建。
    ID2D1Bitmap *Get(msimeui::DeviceResources &dr, const std::wstring &path)
    {
        ID2D1RenderTarget *target = dr.GetRenderTarget();
        if (!target || path.empty())
            return nullptr;
        const ComPtr<IUnknown> owner = DeviceOwner(target);
        auto found = entries_.find(path);
        if (found != entries_.end() && found->second.bitmap && found->second.owner == owner)
            return found->second.bitmap.Get();

        ComPtr<IWICBitmapSource> source;
        if (found != entries_.end())
            source = found->second.source;
        if (!source && !Decode(path, source.GetAddressOf()))
            return nullptr;
        if (entries_.size() >= 512)
            entries_.clear();
        Entry &entry = entries_[path];
        entry.source = source;
        entry.bitmap.Reset();
        entry.owner = owner;
        if (FAILED(target->CreateBitmapFromWicBitmap(source.Get(), nullptr, entry.bitmap.GetAddressOf())))
        {
            entries_.erase(path);
            return nullptr;
        }
        return entry.bitmap.Get();
    }

  private:
    struct Entry
    {
        ComPtr<IWICBitmapSource> source;
        ComPtr<ID2D1Bitmap> bitmap;
        ComPtr<IUnknown> owner;
    };

    static ComPtr<IUnknown> DeviceOwner(ID2D1RenderTarget *target)
    {
        ComPtr<IUnknown> owner;
        ComPtr<ID2D1DeviceContext> context;
        ComPtr<ID2D1Device> device;
        if (SUCCEEDED(target->QueryInterface(IID_PPV_ARGS(context.GetAddressOf()))))
            context->GetDevice(device.GetAddressOf());
        if (device)
            device.As(&owner);
        else
            target->QueryInterface(IID_PPV_ARGS(owner.GetAddressOf()));
        return owner;
    }

    // 解码、转成预乘 BGRA，再缩到最长边 72 像素；GIF 取首帧。
    static bool Decode(const std::wstring &path, IWICBitmapSource **out)
    {
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(factory.GetAddressOf()))))
            return false;
        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                      WICDecodeMetadataCacheOnDemand, decoder.GetAddressOf())))
            return false;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.GetAddressOf())))
            return false;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(converter.GetAddressOf())) ||
            FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                         0.0, WICBitmapPaletteTypeMedianCut)))
            return false;
        UINT width = 0;
        UINT height = 0;
        if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0)
            return false;
        const double scale = (std::min)(1.0, static_cast<double>(kThumbPixels) / (std::max)(width, height));
        const UINT targetWidth = (std::max)(1u, static_cast<UINT>(std::lround(width * scale)));
        const UINT targetHeight = (std::max)(1u, static_cast<UINT>(std::lround(height * scale)));
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(factory->CreateBitmapScaler(scaler.GetAddressOf())) ||
            FAILED(scaler->Initialize(converter.Get(), targetWidth, targetHeight, WICBitmapInterpolationModeFant)))
            return false;
        // IWICBitmapScaler 本身也是 IWICBitmapSource，直接交出这一份引用。
        *out = scaler.Detach();
        return true;
    }

    std::map<std::wstring, Entry> entries_;
};

// ---------------------------------------------------------------------------------
// 缩略图网格：点一张图看它的详情
// ---------------------------------------------------------------------------------
class ThumbnailGrid : public msimeui::Visual
{
  public:
    using SelectHandler = std::function<void(int64_t id)>;

    void SetItems(std::vector<Sticker> items, std::optional<int64_t> selected)
    {
        items_ = std::move(items);
        selected_ = selected;
        hovered_ = kNone;
        pressed_ = kNone;
        InvalidateMeasure();
        InvalidateVisual();
    }

    void SetOnSelect(SelectHandler handler)
    {
        onSelect_ = std::move(handler);
    }

    void SetEmptyText(std::wstring text)
    {
        emptyText_ = std::move(text);
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        const size_t columns = Columns(availableSize.width);
        const size_t rows = items_.empty() ? 0 : (items_.size() + columns - 1) / columns;
        const float height =
            rows == 0 ? 0.0f : static_cast<float>(rows) * kCell + static_cast<float>(rows - 1) * kCellGap;
        return {availableSize.width, height};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        if (items_.empty())
        {
            DrawTextInRect(dr, emptyText_, CaptionStyle(), {bounds_.x, bounds_.y + 8.0f, bounds_.width, 24.0f},
                           CurrentPalette().textMuted);
            return;
        }
        const Palette &p = CurrentPalette();
        const size_t columns = Columns(bounds_.width);
        for (size_t i = 0; i < items_.size(); ++i)
        {
            const RectF cell = CellRect(i, columns);
            const bool isSelected = selected_ && *selected_ == items_[i].id;
            const bool isHovered = hovered_ == i;
            if (isSelected || isHovered)
            {
                FillRounded(dr, cell, 8.0f, isSelected ? p.accentSoft : p.surfaceSubtle);
                StrokeRounded(dr, cell, 8.0f, isSelected ? p.accent : p.border, 1.0f);
            }
            DrawThumb(dr, WidePath(items_[i].path), cell);
            if (items_[i].favorite)
                DrawFavoriteDot(dr, cell, p);
        }
    }

    bool OnMouseMove(const POINT &point, WPARAM) override
    {
        const size_t index = HitCell(point);
        if (index != hovered_)
        {
            hovered_ = index;
            InvalidateVisual();
        }
        return index != kNone;
    }

    void OnMouseLeave() override
    {
        if (hovered_ == kNone)
            return;
        hovered_ = kNone;
        InvalidateVisual();
    }

    bool OnMouseDown(const POINT &point, WPARAM) override
    {
        pressed_ = HitCell(point);
        return pressed_ != kNone;
    }

    bool OnMouseUp(const POINT &point, WPARAM) override
    {
        const size_t hit = HitCell(point);
        const size_t pressed = pressed_;
        pressed_ = kNone;
        if (hit == kNone || hit != pressed || hit >= items_.size() || !onSelect_)
            return true;
        // 处理函数会重建网格，自己的成员不能再动。
        const int64_t id = items_[hit].id;
        const auto handler = onSelect_;
        handler(id);
        return true;
    }

    HCURSOR GetCursor() const override
    {
        return LoadCursor(nullptr, IDC_HAND);
    }

  private:
    static constexpr size_t kNone = static_cast<size_t>(-1);
    std::wstring emptyText_ = L"还没有表情，先导入一个表情包。";

    static size_t Columns(float width)
    {
        return static_cast<size_t>((std::max)(1.0f, std::floor((width + kCellGap) / (kCell + kCellGap))));
    }

    RectF CellRect(size_t index, size_t columns) const
    {
        const size_t row = columns == 0 ? 0 : index / columns;
        const size_t column = columns == 0 ? 0 : index % columns;
        return {bounds_.x + static_cast<float>(column) * (kCell + kCellGap),
                bounds_.y + static_cast<float>(row) * (kCell + kCellGap), kCell, kCell};
    }

    size_t HitCell(const POINT &point) const
    {
        if (!window_)
            return kNone;
        const PointF dip = window_->ClientPixelsToDips(point);
        if (!Contains(bounds_, dip))
            return kNone;
        const size_t columns = Columns(bounds_.width);
        for (size_t i = 0; i < items_.size(); ++i)
        {
            if (Contains(CellRect(i, columns), dip))
                return i;
        }
        return kNone;
    }

    // 按图片自身的长宽比缩进 68 的方框，居中。
    static void DrawThumb(msimeui::DeviceResources &dr, const std::wstring &path, const RectF &cell)
    {
        ID2D1Bitmap *bitmap = ThumbnailCache::Instance().Get(dr, path);
        ID2D1RenderTarget *target = dr.GetRenderTarget();
        if (!bitmap || !target)
            return;
        const D2D1_SIZE_F size = bitmap->GetSize();
        if (size.width <= 0.0f || size.height <= 0.0f)
            return;
        const float scale = (std::min)(kThumbBox / size.width, kThumbBox / size.height);
        const float width = size.width * scale;
        const float height = size.height * scale;
        const D2D1_RECT_F destination =
            D2D1::RectF(cell.x + (cell.width - width) * 0.5f, cell.y + (cell.height - height) * 0.5f,
                        cell.x + (cell.width + width) * 0.5f, cell.y + (cell.height + height) * 0.5f);
        target->DrawBitmap(bitmap, destination, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    static void DrawFavoriteDot(msimeui::DeviceResources &dr, const RectF &cell, const Palette &p)
    {
        ID2D1RenderTarget *target = dr.GetRenderTarget();
        ID2D1SolidColorBrush *brush = target ? dr.GetSolidColorBrush(p.accent) : nullptr;
        if (!brush)
            return;
        // 一颗实心小圆点，不额外引一套图标资源。
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cell.x + cell.width - 12.0f, cell.y + 12.0f), 3.5f, 3.5f),
                            brush);
    }

    std::vector<Sticker> items_;
    std::optional<int64_t> selected_;
    size_t hovered_ = kNone;
    size_t pressed_ = kNone;
    SelectHandler onSelect_;
};

// ---------------------------------------------------------------------------------
// 标签药丸：文字 + 来源（来源不同颜色），未确认的再挂一句「待确认」
// ---------------------------------------------------------------------------------
D2D1_COLOR_F TagSourceColor(TagSource source)
{
    switch (source)
    {
    case TagSource::Manual:
        return CurrentPalette().accent;
    case TagSource::Emoji:
        return Hex(0xE0A030);
    case TagSource::AiScene:
    case TagSource::AiEmotion:
        return Hex(0xB06BD8);
    case TagSource::Learned:
        return Hex(0x3FA76B);
    case TagSource::Pack:
    case TagSource::Ocr:
    case TagSource::Look:
    default:
        return CurrentPalette().textSecondary;
    }
}

class TagPill : public msimeui::Visual
{
  public:
    TagPill(Tag tag, std::wstring extra) : tag_(std::move(tag)), extra_(std::move(extra))
    {
    }

    SizeF Measure(const SizeF &availableSize) override
    {
        const float border = CssBorder();
        const TextStyle style = PillStyle();
        float width = MeasureTextWidth(Text(), style) + 20.0f + border * 2.0f;
        if (!extra_.empty())
            width += MeasureTextWidth(extra_, style) + 8.0f;
        return {(std::min)(width, availableSize.width), LineHeight(style) + 8.0f + border * 2.0f};
    }

    void Arrange(const RectF &finalRect) override
    {
        bounds_ = finalRect;
    }

    void Render(msimeui::DeviceResources &dr) override
    {
        const D2D1_COLOR_F color = TagSourceColor(tag_.source);
        FillRounded(dr, bounds_, bounds_.height * 0.5f, WithAlpha(color, 0.12f));
        StrokeRounded(dr, bounds_, bounds_.height * 0.5f, WithAlpha(color, 0.35f), 1.0f);
        const TextStyle style = PillStyle();
        const float textY = bounds_.y + (bounds_.height - LineHeight(style)) * 0.5f;
        const std::wstring text = Text();
        TextLayout layout;
        layout.Set(text, style);
        layout.Draw(dr, {bounds_.x + 10.0f, textY}, color, bounds_.width);
        if (!extra_.empty())
        {
            const float offset = 10.0f + MeasureTextWidth(text, style) + 8.0f;
            TextLayout extra;
            extra.Set(extra_, style);
            extra.Draw(dr, {bounds_.x + offset, textY}, WithAlpha(color, 0.85f),
                       (std::max)(bounds_.width - offset - 10.0f, 0.0f));
        }
    }

  private:
    static TextStyle PillStyle()
    {
        TextStyle style = ControlStyle();
        style.size = kFontCaption;
        return style;
    }

    std::wstring Text() const
    {
        return Wide(tag_.text) + L" · " + stickers_page::TagSourceLabel(tag_.source);
    }

    Tag tag_;
    std::wstring extra_;
};

// ---------------------------------------------------------------------------------
// 文件选择
// ---------------------------------------------------------------------------------
std::optional<std::filesystem::path> PickFolder(HWND owner)
{
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(
            CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
        return std::nullopt;
    dialog->SetTitle(L"选择要导入的表情文件夹");
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    ComPtr<IShellItem> item;
    if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResult(item.GetAddressOf())))
        return std::nullopt;
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        return std::nullopt;
    const std::filesystem::path result = path;
    CoTaskMemFree(path);
    return result;
}

std::vector<std::filesystem::path> PickImages(HWND owner)
{
    std::vector<std::filesystem::path> files;
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(
            CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
        return files;
    const COMDLG_FILTERSPEC filters[] = {
        {L"表情图片 (*.png;*.jpg;*.jpeg;*.gif;*.webp)", L"*.png;*.jpg;*.jpeg;*.gif;*.webp"}, {L"所有文件", L"*.*"}};
    dialog->SetFileTypes(ARRAYSIZE(filters), filters);
    dialog->SetTitle(L"选择要导入的表情");
    DWORD options = 0;
    if (SUCCEEDED(dialog->GetOptions(&options)))
        dialog->SetOptions(options | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
    ComPtr<IShellItemArray> results;
    if (FAILED(dialog->Show(owner)) || FAILED(dialog->GetResults(results.GetAddressOf())))
        return files;
    DWORD count = 0;
    if (FAILED(results->GetCount(&count)))
        return files;
    for (DWORD i = 0; i < count; ++i)
    {
        ComPtr<IShellItem> item;
        if (FAILED(results->GetItemAt(i, item.GetAddressOf())))
            continue;
        PWSTR path = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
            continue;
        files.emplace_back(path);
        CoTaskMemFree(path);
    }
    return files;
}

// ---------------------------------------------------------------------------------
// 页面状态：库只在这里打开，页面被真正显示时（Attach）才碰磁盘
// ---------------------------------------------------------------------------------
class StickerPageState : public std::enable_shared_from_this<StickerPageState>
{
  public:
    explicit StickerPageState(PageContext &context) : context_(context)
    {
    }

    StickerLibrary *Library()
    {
        if (!opened_)
        {
            opened_ = true;
            const std::filesystem::path data_dir(CommonUtils::get_ime_data_path_w());
            open_ok_ = StickerLibrary::Shared().Open(data_dir, data_dir / L"others.db");
        }
        return open_ok_ ? &StickerLibrary::Shared() : nullptr;
    }

    // 页面被索引器提前建好、缓存着，只有真正显示时才 Attach：第一次刷新在这一刻。
    void EnsureLoaded()
    {
        if (loaded_)
            return;
        loaded_ = true;
        RefreshAll();
    }

    void SetPackHost(const std::shared_ptr<msimeui::Container> &host)
    {
        pack_host_ = host;
    }

    void SetGridHost(const std::shared_ptr<msimeui::Container> &host)
    {
        grid_host_ = host;
    }

    void SetDetailHost(const std::shared_ptr<msimeui::Container> &host, const std::shared_ptr<Hideable> &section)
    {
        detail_host_ = host;
        detail_section_ = section;
    }

    void SetPackFilter(const std::shared_ptr<Dropdown> &dropdown)
    {
        pack_filter_ = dropdown;
    }

    void SetStatus(const std::shared_ptr<Label> &label)
    {
        status_ = label;
    }

    void SetFilter(stickers_page::GridFilter filter)
    {
        filter_ = filter;
        selected_.reset();
        Refresh();
    }

    void SetPackFilterId(int64_t pack_id)
    {
        pack_filter_id_ = pack_id;
        selected_.reset();
        Refresh();
    }

    void Select(int64_t sticker_id)
    {
        selected_ = sticker_id;
        Refresh();
    }

    void ClearSelection()
    {
        selected_.reset();
        Refresh();
    }

    // 包或图变了：包列表、筛选下拉、网格、详情一起重来。
    void RefreshAll()
    {
        RefreshPackList();
        Refresh();
    }

    // 只重来网格与详情，包列表不动。
    void Refresh()
    {
        RefreshGrid();
        RefreshDetail();
    }

    void RefreshPackList();
    void RefreshGrid();
    void RefreshDetail();

    void SetStatus(const std::wstring &text, bool error = false)
    {
        if (!status_)
            return;
        status_->SetText(text);
        status_->SetRole(error ? TextRole::Danger : TextRole::Muted);
    }

    void Relayout()
    {
        if (msimeui::Window *window = context_.host.Window())
            window->Relayout();
    }

    PageContext &context_;

  private:
    bool opened_ = false;
    bool open_ok_ = false;
    bool loaded_ = false;
    std::shared_ptr<msimeui::Container> pack_host_;
    std::shared_ptr<msimeui::Container> grid_host_;
    std::shared_ptr<msimeui::Container> detail_host_;
    std::shared_ptr<Hideable> detail_section_;
    std::shared_ptr<Dropdown> pack_filter_;
    std::shared_ptr<Label> status_;
    stickers_page::GridFilter filter_ = stickers_page::GridFilter::All;
    int64_t pack_filter_id_ = 0;
    std::optional<int64_t> selected_;
};

// 导入：后台线程跑，结果用几行文字回传给窗口线程（RunInBackground 只传一个字符串）。
void StartImport(PageContext &context, const std::shared_ptr<StickerPageState> &state, bool folder,
                 const std::filesystem::path &folder_path, std::vector<std::filesystem::path> files)
{
    if (!state->Library())
    {
        state->SetStatus(L"表情库打不开，请检查数据目录是否可写。", true);
        return;
    }
    state->SetStatus(folder ? L"正在导入文件夹…" : L"正在导入图片…");
    RunInBackground(
        context.host.Hwnd(),
        [folder, folder_path, files = std::move(files)]() {
            StickerLibrary &library = StickerLibrary::Shared();
            const StickerLibrary::ImportResult result =
                folder ? library.ImportFolder(folder_path) : library.ImportFiles(files, "我的表情");
            return std::to_string(result.imported) + "\n" + std::to_string(result.skipped) + "\n" +
                   std::to_string(result.failed) + "\n" + result.error;
        },
        [state](const std::string &encoded) {
            std::string fields[4];
            size_t start = 0;
            for (int i = 0; i < 4; ++i)
            {
                const size_t end = encoded.find('\n', start);
                fields[i] = encoded.substr(start, end == std::string::npos ? std::string::npos : end - start);
                start = end == std::string::npos ? encoded.size() : end + 1;
            }
            StickerLibrary::ImportResult result;
            result.imported = std::atoi(fields[0].c_str());
            result.skipped = std::atoi(fields[1].c_str());
            result.failed = std::atoi(fields[2].c_str());
            result.error = fields[3];
            state->RefreshAll();
            const std::wstring text = stickers_page::ImportResultText(result);
            state->SetStatus(text);
            if (result.imported > 0)
                state->context_.host.ShowToast(text, true);
        });
}

// 包列表的一行：名称、张数、启用开关、删除（二次确认）。
VisualPtr PackRow(PageContext &context, const std::shared_ptr<StickerPageState> &state, const Pack &pack)
{
    auto row = std::make_shared<Row>(10.0f);
    row->SetPadding({0.0f, 6.0f, 0.0f, 6.0f});
    row->Add(std::make_shared<Label>(Wide(pack.name), BodyStyle()), 1.0f);
    row->Add(std::make_shared<Label>(std::to_wstring(pack.sticker_count) + L" 张", CaptionStyle(), TextRole::Muted));

    auto enabled = std::make_shared<ToggleSwitch>(pack.enabled);
    enabled->SetOnChanged([state, id = pack.id](bool on) {
        if (StickerLibrary *library = state->Library())
            library->SetPackEnabled(id, on);
        state->Refresh();
    });
    row->Add(enabled);

    auto remove = std::make_shared<Button>(L"删除", ButtonKind::Danger);
    remove->SetOnClick([&context, state, id = pack.id, name = pack.name, count = pack.sticker_count]() {
        context.host.Confirm(L"删除表情包「" + Wide(name) + L"」？其中的 " + std::to_wstring(count) +
                                 L" 张表情和它们的标签会一起删掉。",
                             [state, id](bool confirmed) {
                                 if (!confirmed)
                                     return;
                                 if (StickerLibrary *library = state->Library())
                                     library->DeletePack(id);
                                 // 被删的包可能正是筛选目标，统一回到「全部表情包」。
                                 state->SetPackFilterId(0);
                                 state->ClearSelection();
                                 state->RefreshAll();
                             });
    });
    row->Add(remove);
    return row;
}

class StickerPageHolder : public msimeui::Container
{
  public:
    StickerPageHolder(VisualPtr child, std::shared_ptr<StickerPageState> state)
        : msimeui::Container(std::move(child)), state_(std::move(state))
    {
    }

    void Attach(msimeui::Window *window) override
    {
        msimeui::Container::Attach(window);
        if (state_)
            state_->EnsureLoaded();
    }

  private:
    std::shared_ptr<StickerPageState> state_;
};
} // namespace

namespace stickers_page
{
const std::vector<std::pair<GridFilter, std::wstring>> &Filters()
{
    static const std::vector<std::pair<GridFilter, std::wstring>> filters = {{GridFilter::All, L"全部"},
                                                                             {GridFilter::Favorites, L"收藏"},
                                                                             {GridFilter::Recent, L"最近"},
                                                                             {GridFilter::Unconfirmed, L"待确认"}};
    return filters;
}

std::vector<Sticker> Collect(const StickerLibrary &library, GridFilter filter, int64_t pack_id,
                             const std::string &query, size_t limit)
{
    std::vector<Sticker> items;
    if (!query.empty())
    {
        for (const auto &scored : library.Search(query, limit))
            items.push_back(scored.sticker);
    }
    else if (pack_id != 0)
    {
        items = library.ListByPack(pack_id, limit);
    }
    else
    {
        const StickerLibrary::Filter library_filter =
            filter == GridFilter::Favorites     ? StickerLibrary::Filter::Favorites
            : filter == GridFilter::Recent      ? StickerLibrary::Filter::Recent
            : filter == GridFilter::Unconfirmed ? StickerLibrary::Filter::Unconfirmed
                                                : StickerLibrary::Filter::All;
        items = library.List(library_filter, limit);
    }

    // 包筛选与页签在搜索结果和 ListByPack 那一支上再各收敛一次；List 那一支已经做过，重复做结果一样。
    if (pack_id != 0)
    {
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [pack_id](const Sticker &sticker) { return sticker.pack_id != pack_id; }),
                    items.end());
    }
    if (filter == GridFilter::Favorites)
    {
        items.erase(
            std::remove_if(items.begin(), items.end(), [](const Sticker &sticker) { return !sticker.favorite; }),
            items.end());
    }
    if (filter == GridFilter::Unconfirmed)
    {
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [](const Sticker &sticker) {
                                       return std::none_of(sticker.tags.begin(), sticker.tags.end(),
                                                           [](const Tag &tag) { return !tag.confirmed; });
                                   }),
                    items.end());
    }
    if (filter == GridFilter::Recent)
    {
        std::stable_sort(items.begin(), items.end(), [](const Sticker &left, const Sticker &right) {
            if (left.last_used_at != right.last_used_at)
                return left.last_used_at > right.last_used_at;
            return left.created_at > right.created_at;
        });
    }
    if (items.size() > limit)
        items.resize(limit);
    return items;
}

std::wstring ImportResultText(const StickerLibrary::ImportResult &result)
{
    std::wstring text = L"导入 " + std::to_wstring(result.imported) + L" 张，跳过 " + std::to_wstring(result.skipped) +
                        L" 张（已存在），失败 " + std::to_wstring(result.failed) + L" 张";
    if (!result.error.empty())
        text += L"：" + Widen(result.error);
    return text;
}

std::wstring TagSourceLabel(TagSource source)
{
    switch (source)
    {
    case TagSource::Manual:
        return L"手工";
    case TagSource::Pack:
        return L"包自带";
    case TagSource::Ocr:
        return L"图中原文";
    case TagSource::Emoji:
        return L"emoji";
    case TagSource::AiScene:
        return L"场景推测";
    case TagSource::AiEmotion:
        return L"情绪推测";
    case TagSource::Look:
        return L"外观";
    case TagSource::Learned:
        return L"学到的";
    }
    return L"标签";
}
} // namespace stickers_page

void StickerPageState::RefreshPackList()
{
    StickerLibrary *library = Library();
    if (!library || !pack_host_)
        return;
    const std::vector<Pack> packs = library->Packs();
    auto column = std::make_shared<Column>(0.0f);
    if (packs.empty())
        column->Add(MakeDescription(L"还没有表情包，用上面的按钮导入一个。"));
    for (size_t i = 0; i < packs.size(); ++i)
    {
        if (i > 0)
            column->Add(std::make_shared<Divider>(Divider::Kind::Option));
        column->Add(PackRow(context_, shared_from_this(), packs[i]));
    }
    pack_host_->SetChild(column);

    if (pack_filter_)
    {
        std::vector<DropdownOption> options;
        options.push_back({L"全部表情包", "0", false, {}});
        for (const Pack &pack : packs)
            options.push_back({Wide(pack.name), std::to_string(pack.id), false, {}});
        pack_filter_->SetOptions(std::move(options));
        pack_filter_->SetValue(std::to_string(pack_filter_id_));
    }
    Relayout();
}

void StickerPageState::RefreshGrid()
{
    StickerLibrary *library = Library();
    if (!library || !grid_host_)
        return;
    if (selected_)
    {
        Sticker sticker;
        if (!library->Get(*selected_, &sticker))
            selected_.reset();
    }
    auto grid = std::make_shared<ThumbnailGrid>();
    if (!library->Packs().empty())
    {
        switch (filter_)
        {
        case stickers_page::GridFilter::Favorites:
            grid->SetEmptyText(L"还没有收藏的表情。");
            break;
        case stickers_page::GridFilter::Recent:
            grid->SetEmptyText(L"最近没有用过表情。");
            break;
        case stickers_page::GridFilter::Unconfirmed:
            grid->SetEmptyText(L"没有待确认的标签。");
            break;
        default:
            grid->SetEmptyText(L"这里没有表情。");
            break;
        }
    }
    grid->SetItems(stickers_page::Collect(*library, filter_, pack_filter_id_, std::string(), kMaxGridItems), selected_);
    StickerPageState *raw = this;
    grid->SetOnSelect([raw](int64_t id) { raw->Select(id); });
    grid_host_->SetChild(grid);
    Relayout();
}

void StickerPageState::RefreshDetail()
{
    StickerLibrary *library = Library();
    if (!library || !detail_host_)
        return;
    Sticker sticker;
    if (!selected_ || !library->Get(*selected_, &sticker))
    {
        detail_host_->SetChild(nullptr);
        if (detail_section_)
            detail_section_->SetVisible(false);
        Relayout();
        return;
    }
    if (detail_section_)
        detail_section_->SetVisible(true);

    StickerPageState *raw = this;
    auto column = std::make_shared<Column>(0.0f);

    auto header = std::make_shared<Row>(12.0f);
    header->Add(MakeTitle(L"表情详情"), 1.0f);
    auto close = std::make_shared<Button>(L"收起", ButtonKind::Soft);
    close->SetOnClick([raw]() { raw->ClearSelection(); });
    header->Add(close);
    column->Add(header);

    auto preview = std::make_shared<msimeui::Image>(WidePath(sticker.path));
    preview->SetStretch(msimeui::ImageStretch::Uniform);
    preview->SetWidth(200.0f);
    preview->SetHeight(200.0f);
    auto previewRow = std::make_shared<Row>(16.0f);
    previewRow->SetAlign(Row::Align::Start);
    previewRow->Add(preview);

    auto info = std::make_shared<Column>(6.0f);
    info->Add(std::make_shared<Label>(Wide(sticker.file), BodyStyle()));
    info->Add(std::make_shared<Label>(std::to_wstring(sticker.width) + L" × " + std::to_wstring(sticker.height) +
                                          (sticker.animated ? L"（动图）" : L""),
                                      CaptionStyle(), TextRole::Muted));
    info->Add(std::make_shared<Label>(L"来自 " + Wide(sticker.pack_name), CaptionStyle(), TextRole::Muted));

    auto favorite = std::make_shared<Button>(sticker.favorite ? L"取消收藏" : L"收藏", ButtonKind::Soft);
    favorite->SetActive(sticker.favorite);
    favorite->SetOnClick([raw, id = sticker.id, on = !sticker.favorite]() {
        if (StickerLibrary *library = raw->Library())
            library->SetFavorite(id, on);
        raw->Refresh();
    });
    info->Add(favorite);

    auto remove = std::make_shared<Button>(L"删除表情", ButtonKind::Danger);
    remove->SetOnClick([raw, id = sticker.id]() {
        raw->context_.host.Confirm(L"删除这张表情？标签和收藏记录会一起删掉。", [raw, id](bool confirmed) {
            if (!confirmed)
                return;
            if (StickerLibrary *library = raw->Library())
                library->DeleteSticker(id);
            raw->ClearSelection();
            raw->RefreshAll();
        });
    });
    info->Add(remove);
    previewRow->Add(info, 1.0f);
    column->Add(previewRow);

    // 标签：每个标签一个药丸，来源用不同颜色；未确认的还有「确认」。
    auto tags = std::make_shared<Column>(6.0f);
    tags->Add(MakeSubTitle(L"标签"));
    if (sticker.tags.empty())
        tags->Add(MakeDescription(L"还没有标签。加一个词，面板里打这个词就能找到这张图。"));
    for (const Tag &tag : sticker.tags)
    {
        auto row = std::make_shared<Row>(6.0f);
        row->SetWrap(true, 6.0f);
        row->SetAlign(Row::Align::Center);
        row->Add(std::make_shared<TagPill>(tag, tag.confirmed ? std::wstring() : L"待确认"));
        if (!tag.confirmed)
        {
            auto confirm = std::make_shared<Button>(L"确认", ButtonKind::Soft);
            confirm->SetOnClick([raw, id = sticker.id, text = tag.text]() {
                if (StickerLibrary *library = raw->Library())
                    library->SetTagConfirmed(id, text, true);
                raw->Refresh();
            });
            row->Add(confirm);
        }
        auto remove_tag = std::make_shared<Button>(L"删除标签", ButtonKind::Soft);
        remove_tag->SetOnClick([raw, id = sticker.id, text = tag.text]() {
            if (StickerLibrary *library = raw->Library())
                library->RemoveTag(id, text);
            raw->Refresh();
        });
        row->Add(remove_tag);
        tags->Add(row);
    }
    column->Add(tags);

    // 添加标签（来源 manual）。
    auto addRow = std::make_shared<Row>(8.0f);
    TextField::Options inputOptions;
    inputOptions.placeholder = L"添加标签，如「离谱」";
    auto input = std::make_shared<TextField>(inputOptions);
    addRow->Add(input, 1.0f);
    auto addButton = std::make_shared<Button>(L"添加", ButtonKind::Primary);
    addButton->SetOnClick([raw, input, id = sticker.id]() {
        const std::wstring text = input->GetText();
        if (text.empty())
            return;
        if (StickerLibrary *library = raw->Library())
            library->AddTag(id, Narrow(text), TagSource::Manual, true);
        raw->Refresh();
    });
    addRow->Add(addButton);
    column->Add(addRow);

    // emoji 标签：直接输入 emoji 字符，来源记 emoji。
    auto emojiRow = std::make_shared<Row>(8.0f);
    TextField::Options emojiOptions;
    emojiOptions.placeholder = L"添加 emoji 标签，如 😅";
    auto emojiInput = std::make_shared<TextField>(emojiOptions);
    emojiRow->Add(emojiInput, 1.0f);
    auto emojiButton = std::make_shared<Button>(L"添加 emoji", ButtonKind::Neutral);
    emojiButton->SetOnClick([raw, emojiInput, id = sticker.id]() {
        const std::wstring text = emojiInput->GetText();
        if (text.empty())
            return;
        if (StickerLibrary *library = raw->Library())
            library->AddTag(id, Narrow(text), TagSource::Emoji, true);
        raw->Refresh();
    });
    emojiRow->Add(emojiButton);
    column->Add(emojiRow);

    detail_host_->SetChild(column);
    Relayout();
}

VisualPtr BuildStickersPage(PageContext &context)
{
    auto state = std::make_shared<StickerPageState>(context);
    PageBuilder page(L"表情包");

    // ---- 开关 ----
    // 与其它设置页的开关行一致：每行上下各留 12px，否则标题、说明和分隔线会挤在一起。
    const auto padded = [](VisualPtr row) {
        return std::make_shared<skinpreview::Band>(std::move(row), Thickness{0.0f, 12.0f, 0.0f, 12.0f});
    };
    auto switches = std::make_shared<Column>(0.0f);
    switches->Add(padded(MakeRow(L"启用表情包", L"关闭后不显示面板", BindToggle(context, "stickers.enabled"))));
    switches->Add(std::make_shared<Divider>(Divider::Kind::Option));
    switches->Add(padded(MakeRow(L"上屏后恢复剪贴板", L"粘贴表情后还原原来的剪贴板内容",
                                 BindToggle(context, "stickers.restore_clipboard"))));
    switches->Add(padded(MakeRow(L"铸币大头模式", L"按原图像素贴出去；关掉时缩到表情大小，不撑开聊天气泡",
                                 BindToggle(context, "stickers.big_head_mode"))));

    page.AddSection(switches);

    // ---- 快捷键 ----
    {
        auto shortcutBody = std::make_shared<Column>(0.0f);
        shortcutBody->Add(MakeTitle(L"快捷键"));
        const std::vector<ShortcutEditorRow> rows = {
            {"stickerPanelHotkey", L"打开表情面板", L"Ctrl + Shift + B"},
            {"stickerQuickSendHotkey", L"快速发送第一张", L"Ctrl + Shift + Q"}};
        shortcutBody->Add(BuildInputStateShortcutEditorList(context, rows));
        shortcutBody->Add(MakeDescription(L"快速发送只在候选窗出现笑脸时生效"));
        page.AddSection(shortcutBody);
    }

    // ---- 表情包 ----
    auto packBody = std::make_shared<Column>(0.0f);
    auto packHeader = std::make_shared<Row>(10.0f);
    packHeader->Add(MakeTitle(L"表情包"), 1.0f);
    auto importFolder = std::make_shared<Button>(L"导入文件夹", ButtonKind::Neutral);
    importFolder->SetOnClick([state, &context]() {
        const auto folder = PickFolder(context.host.Hwnd());
        if (folder)
            StartImport(context, state, true, *folder, {});
    });
    packHeader->Add(importFolder);
    auto importImages = std::make_shared<Button>(L"导入图片", ButtonKind::Primary);
    importImages->SetOnClick([state, &context]() {
        auto files = PickImages(context.host.Hwnd());
        if (!files.empty())
            StartImport(context, state, false, {}, std::move(files));
    });
    packHeader->Add(importImages);
    packBody->Add(packHeader);
    auto status = std::make_shared<Label>(L"", CaptionStyle(), TextRole::Muted);
    packBody->Add(std::make_shared<Hideable>(status));
    state->SetStatus(status);

    auto packList = std::make_shared<msimeui::Container>();
    packBody->Add(packList);
    state->SetPackHost(packList);
    page.AddSection(packBody);

    // ---- 自动打标签 ----
    {
        auto body = std::make_shared<Column>(0.0f);
        body->Add(MakeTitle(L"自动打标签"));

        TextField::Options endpoint_options;
        endpoint_options.placeholder = L"http://127.0.0.1:8080/v1";
        auto endpoint = BindText(context, "stickers.auto_tag_endpoint", endpoint_options);

        TextField::Options model_options;
        model_options.placeholder = L"本地 llama-server 可留空";
        auto model = BindText(context, "stickers.auto_tag_model", model_options);

        TextField::Options key_options;
        key_options.password = true;
        key_options.revealButton = true;
        key_options.placeholder = L"留空表示不带 Authorization";
        auto api_key = std::make_shared<TextField>(key_options);
        if (std::string stored; stickers::autotag::ReadApiKey(&stored))
            api_key->SetText(Widen(stored));
        api_key->SetOnCommit([](const std::wstring &text) { stickers::autotag::SaveApiKey(Narrow(text)); });

        // 文本框占满一行的剩余宽度即可，不跟标志行右对齐：页宽变窄时右对齐的定宽控件会伸出卡片。
        const auto field_block = [](std::wstring label, std::shared_ptr<TextField> field) {
            field->SetMaxWidth(420.0f);
            auto block = std::make_shared<Column>(6.0f);
            block->Add(MakeLabel(std::move(label), DocStyle(12.0f, DWRITE_FONT_WEIGHT_MEDIUM), TextRole::Secondary));
            block->Add(field);
            block->SetMaxWidth(420.0f);
            return block;
        };
        auto fields = std::make_shared<Column>(12.0f);
        fields->Add(field_block(L"接口地址（留空关闭）", endpoint));
        fields->Add(field_block(L"模型名（本地 llama-server 可留空）", model));
        fields->Add(field_block(L"API Key（留空不带 Authorization）", api_key));
        fields->SetMargin({0.0f, 10.0f, 0.0f, 0.0f});
        body->Add(fields);
        body->Add(MakeDescription(
            L"模型猜的情绪标签在「待确认」里确认后才参与打字联想；\n建议用本地 llama-server + Qwen3-VL-2B"));

        auto button = std::make_shared<Button>(L"为未标注的图生成标签", ButtonKind::Primary);
        auto status = std::make_shared<Label>(L"", CaptionStyle(), TextRole::Muted);
        auto action = std::make_shared<Row>(12.0f);
        action->SetMargin({0.0f, 6.0f, 0.0f, 0.0f});
        action->SetAlign(Row::Align::Center);
        action->Add(button);
        action->Add(status, 1.0f);
        body->Add(action);
        page.AddSection(body);

        // 任务在后台线程跑，这里每 400ms 读一次进度；结束后自毁计时器。
        auto timer = std::make_shared<std::unique_ptr<UiTimer>>();
        std::weak_ptr<std::unique_ptr<UiTimer>> weak_timer = timer;
        std::weak_ptr<StickerPageState> weak_state = state;
        auto was_running = std::make_shared<bool>(false);
        auto refresh = [weak_state, weak_button = std::weak_ptr<Button>(button),
                        weak_status = std::weak_ptr<Label>(status), was_running]() -> bool {
            const std::shared_ptr<StickerPageState> page_state = weak_state.lock();
            const std::shared_ptr<Button> action_button = weak_button.lock();
            const std::shared_ptr<Label> progress_label = weak_status.lock();
            if (!page_state || !action_button || !progress_label)
                return false;
            const stickers::autotag::Progress progress = stickers::autotag::Job::Shared().Snapshot();
            if (progress.running)
            {
                *was_running = true;
                action_button->SetText(L"停止");
                std::wstring text = progress.total > 0 ? L"已完成 " + std::to_wstring(progress.done) + L" / " +
                                                             std::to_wstring(progress.total)
                                                       : std::wstring(L"准备中…");
                if (progress.failed > 0)
                    text += L"，失败 " + std::to_wstring(progress.failed) + L" 张";
                progress_label->SetText(text);
                progress_label->SetRole(TextRole::Muted);
                return true;
            }
            action_button->SetText(L"为未标注的图生成标签");
            if (!*was_running)
                return false;
            *was_running = false;
            std::wstring text;
            if (progress.cancel_requested)
                text = L"已停止：已完成 " + std::to_wstring(progress.done) + L" / " + std::to_wstring(progress.total);
            else if (progress.total == 0)
                text = L"没有需要标注的图";
            else
                text = L"完成：共 " + std::to_wstring(progress.total) + L" 张，" + std::to_wstring(progress.tagged) +
                       L" 张生成了标签";
            if (progress.failed > 0)
                text += L"，" + std::to_wstring(progress.failed) + L" 张请求失败";
            if (!progress.cancel_requested && progress.failed > 0 && !progress.last_error.empty())
                text += L"（" + Widen(progress.last_error) + L"）";
            progress_label->SetText(text);
            progress_label->SetRole(progress.failed > 0 && progress.tagged == 0 ? TextRole::Danger : TextRole::Muted);
            page_state->RefreshAll();
            return false;
        };
        button->SetOnClick(
            [&context, state, endpoint, model, api_key, button, status, refresh, timer, weak_timer, was_running]() {
                if (stickers::autotag::Job::Shared().Snapshot().running)
                {
                    stickers::autotag::Job::Shared().Cancel();
                    status->SetText(L"正在停止…");
                    return;
                }
                stickers::autotag::Settings settings;
                settings.endpoint = Narrow(Trim(endpoint->GetText()));
                settings.model = Narrow(Trim(model->GetText()));
                settings.api_key = Narrow(Trim(api_key->GetText()));
                if (settings.endpoint.empty())
                {
                    status->SetText(L"请先填写接口地址");
                    status->SetRole(TextRole::Danger);
                    return;
                }
                // 文本输入框失焦才提交；直接点按钮时先把当前值落到配置与凭据里。
                context.model.Update("stickers.auto_tag_endpoint", settings.endpoint);
                context.model.Update("stickers.auto_tag_model", settings.model);
                if (!stickers::autotag::SaveApiKey(settings.api_key))
                {
                    status->SetText(L"无法保存 API Key");
                    status->SetRole(TextRole::Danger);
                    return;
                }
                StickerLibrary *library = state->Library();
                if (!library)
                {
                    status->SetText(L"表情库打不开，请检查数据目录是否可写。");
                    status->SetRole(TextRole::Danger);
                    return;
                }
                if (!stickers::autotag::Job::Shared().Start(settings, *library))
                {
                    status->SetText(L"无法启动自动标注");
                    status->SetRole(TextRole::Danger);
                    return;
                }
                *was_running = true;
                status->SetText(L"准备中…");
                status->SetRole(TextRole::Muted);
                button->SetText(L"停止");
                if (!*timer)
                {
                    *timer = std::make_unique<UiTimer>(context.host.Hwnd(), 400, [refresh, weak_timer]() {
                        if (refresh())
                            return;
                        if (const auto held = weak_timer.lock())
                            held->reset();
                    });
                }
            });
    }

    // ---- 浏览 ----
    auto browseBody = std::make_shared<Column>(0.0f);
    auto tabs = std::make_shared<FilterTabs>();
    browseBody->Add(tabs);
    auto filterRow = std::make_shared<Row>(10.0f);
    filterRow->SetPadding({18.0f, 12.0f, 18.0f, 8.0f});
    auto packFilter = std::make_shared<Dropdown>(std::vector<DropdownOption>{{L"全部表情包", "0", false, {}}});
    packFilter->SetMinWidth(160.0f);
    packFilter->SetOnChanged(
        [state](size_t, const DropdownOption &option) { state->SetPackFilterId(std::atoll(option.value.c_str())); });
    filterRow->Add(MakeDescription(L"按表情包筛选"), 1.0f);
    filterRow->Add(packFilter);
    browseBody->Add(filterRow);
    state->SetPackFilter(packFilter);

    auto gridHost = std::make_shared<msimeui::Container>();
    gridHost->SetMargin({18.0f, 8.0f, 18.0f, 18.0f});
    browseBody->Add(gridHost);
    state->SetGridHost(gridHost);
    tabs->SetOnSelect([state, weak_tabs = std::weak_ptr<FilterTabs>(tabs)](stickers_page::GridFilter filter) {
        if (const auto held = weak_tabs.lock())
            held->SetSelected(filter);
        state->SetFilter(filter);
    });
    page.AddSection(browseBody);

    // ---- 详情 ----
    auto detailHost = std::make_shared<msimeui::Container>();
    auto detailSection = std::make_shared<Section>(detailHost);
    auto detailHideable = std::make_shared<Hideable>(detailSection, false);
    state->SetDetailHost(detailHost, detailHideable);
    page.AddRaw(detailHideable, 0.0f);

    auto content = page.Build();
    return std::make_shared<StickerPageHolder>(content, state);
}
} // namespace native_settings
