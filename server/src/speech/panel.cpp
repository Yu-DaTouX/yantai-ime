#define NOMINMAX
#include "recognition.h"
#include "activity.h"
#include "options.h"
#include "utils/common_utils.h"
#include <fstream>
#include "layered_surface.h"
#include <windows.h>
#include <mmsystem.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <future>
#include <memory>

namespace
{
using Microsoft::WRL::ComPtr;
using namespace D2D1;
constexpr int compactWidth = 164, previewWidth = 392, height = 48, edge = 40;
constexpr int white = 0xEFF2F8;
enum class State
{
    Listening,
    Working,
    Preview,
    Error
};
struct Recorder
{
    HWAVEIN device{};
    std::array<std::array<short, 640>, 12> buffers{};
    std::array<WAVEHDR, 12> headers{};
    std::vector<float> pcm;
    std::array<float, 5> levels{};
    size_t next{};
    bool Start()
    {
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 1, speech::rate, 2 * speech::rate, 2, 16, 0};
        if (waveInOpen(&device, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
            return false;
        for (size_t i = 0; i < headers.size(); ++i)
        {
            auto &h = headers[i];
            h.lpData = reinterpret_cast<char *>(buffers[i].data());
            h.dwBufferLength = sizeof(buffers[i]);
            if (waveInPrepareHeader(device, &h, sizeof(h)) || waveInAddBuffer(device, &h, sizeof(h)))
                return false;
        }
        return !waveInStart(device);
    }
    bool Drain(bool requeue)
    {
        for (size_t n = 0; n < headers.size(); ++n)
        {
            auto &h = headers[next];
            if (!(h.dwFlags & WHDR_DONE))
                break;
            float sum = 0;
            for (size_t i = 0; i < h.dwBytesRecorded / 2; ++i)
            {
                float sample = buffers[next][i] / 32768.f;
                pcm.push_back(sample);
                sum += sample * sample;
            }
            float rms = std::sqrt(sum / 640.f);
            std::move(levels.begin() + 1, levels.end(), levels.begin());
            levels.back() = std::max(0.f, rms - 0.003f);
            next = (next + 1) % headers.size();
            if (requeue && waveInAddBuffer(device, &h, sizeof(h)))
                return false;
        }
        return true;
    }
    void Stop()
    {
        if (!device)
            return;
        waveInReset(device);
        Drain(false);
        for (auto &h : headers)
            if (h.dwFlags & WHDR_PREPARED)
                waveInUnprepareHeader(device, &h, sizeof(h));
        waveInClose(device);
        device = nullptr;
    }
    ~Recorder()
    {
        Stop();
    }
};
HWND Focus(HWND top)
{
    GUITHREADINFO info{sizeof(info)};
    if (!top || top != GetForegroundWindow() || !GetGUIThreadInfo(GetWindowThreadProcessId(top, nullptr), &info))
        return nullptr;
    return info.hwndFocus;
}
struct Panel
{
    HWND hwnd{}, top{}, focus{};
    Recorder mic;
    State state = State::Listening;
    bool qwen{}, escape{}, switchable{};
    float scale = 1, scroll = 0, maxScroll = 0;
    int width = compactWidth;
    RECT work{};
    std::array<float, 5> bars{};
    float peak = 0.016f;
    ULONGLONG modelUntil{};
    bool hover{};
    std::wstring message;
    speech::Decoder decoder; // Must outlive the worker.
    std::future<speech::Result> job;
    std::filesystem::path runtime;
    size_t submitted{};
    speech::Activity activity;
    speech::Options options;
    size_t submittedVoice{};
    bool enterBound{}, commitOnReady{};
    bool finalJob{}, jobQwen{}, pressed{}, dragging{};
    POINT anchor{}, down{}, original{};
    void Submit(bool final)
    {
        submitted = mic.pcm.size();
        submittedVoice = activity.LastVoice();
        finalJob = final;
        jobQwen = qwen;
        job = std::async(std::launch::async, &speech::Decoder::Update, &decoder, activity.Snapshot(mic.pcm), qwen,
                         runtime, final);
    }
    void Poll()
    {
        if (job.valid() && job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
        {
            auto result = job.get();
            if (jobQwen == qwen && (finalJob || state == State::Listening))
            {
                if (!result.error.empty() && (finalJob || submitted == 0))
                    return Error(result.error);
                if (!result.text.empty())
                {
                    message = std::move(result.text);
                    if (width != previewWidth)
                        Place(previewWidth);
                }
                if (finalJob)
                {
                    if (options.trimPeriod && message.size() > 1 && (message.back() == L'。' || message.back() == L'.'))
                        message.pop_back();
                    state = State::Preview;
                    scroll = 0;
                    return;
                }
            }
        }
        // Never enqueue a backlog. After a slow inference take the newest snapshot.
        if (job.valid())
            return;
        if (state == State::Working)
            Submit(true);
        else if (options.preview && state == State::Listening && activity.LastVoice() &&
                 activity.LastVoice() != submittedVoice &&
                 mic.pcm.size() >= submitted + speech::rate * (qwen ? 80 : 48) / 100)
            Submit(false);
    }
    ComPtr<ID2D1Factory> factory;
    LayeredSurface surface;
    ComPtr<IDWriteFactory> fonts;
    ComPtr<IDWriteTextFormat> font;
    void Place(int dipWidth)
    {
        width = dipWidth;
        int w = std::lround(width * scale), h = std::lround(height * scale);
        surface.Reset();
        int x = std::clamp<int>(anchor.x - w / 2, work.left, (std::max)(work.left, work.right - w));
        int y = std::clamp<int>(anchor.y - h / 2, work.top, (std::max)(work.top, work.bottom - h));
        SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void Move(POINT cursor)
    {
        int dx = cursor.x - down.x, dy = cursor.y - down.y;
        if (!dragging && std::abs(dx) < GetSystemMetrics(SM_CXDRAG) && std::abs(dy) < GetSystemMetrics(SM_CYDRAG))
            return;
        dragging = true;
        RECT r{};
        GetWindowRect(hwnd, &r);
        auto w = r.right - r.left, h = r.bottom - r.top;
        auto x = std::clamp<LONG>(original.x + dx - w / 2, work.left, (std::max)(work.left, work.right - w));
        auto y = std::clamp<LONG>(original.y + dy - h / 2, work.top, (std::max)(work.top, work.bottom - h));
        anchor = {x + w / 2, y + h / 2};
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    void Error(std::wstring why)
    {
        mic.Stop();
        if (escape)
        {
            UnregisterHotKey(hwnd, 1);
            escape = false;
        }
        if (enterBound)
        {
            UnregisterHotKey(hwnd, 2);
            enterBound = false;
        }
        commitOnReady = false;
        state = State::Error;
        message = std::move(why);
        scroll = maxScroll = 0;
        Place(previewWidth);
        SetTimer(hwnd, 2, 7000, nullptr);
    }
    void Start()
    {
        escape = RegisterHotKey(hwnd, 1, MOD_NOREPEAT, VK_ESCAPE) != FALSE;
        if (!focus || Focus(top) != focus)
            return Error(L"请先将光标放到输入框");
        auto senseError = speech::ModelError(false);
        auto qwenError = speech::ModelError(true);
        if (!senseError.empty() && !qwenError.empty())
            return Error(senseError);
        try
        {
            std::ifstream input(std::filesystem::path(CommonUtils::get_ime_config_dir_w()) / L"config.toml",
                                std::ios::binary);
            if (input)
                options = speech::Options::Read(toml::parse(input));
        }
        catch (const toml::parse_error &)
        { /* Same defaults as a fresh install. */
        }
        qwen = !senseError.empty() || (qwenError.empty() && options.model == "qwen3-asr-0.6b");
        switchable = senseError.empty() && qwenError.empty();
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        runtime = std::filesystem::path(exe).parent_path();
        if (!activity.Start(runtime, options.sensitivity))
            return Error(L"人声检测组件加载失败");
        if (!mic.Start())
            return Error(L"麦克风不可用，请检查设备与权限");
        enterBound = options.enterCommit && RegisterHotKey(hwnd, 2, MOD_NOREPEAT, VK_RETURN) != FALSE;
        Submit(false); // Load and verify while the first audio buffers fill.
    }
    void Finish()
    {
        mic.Stop();
        if (!activity.Feed(mic.pcm, true))
            return Error(L"人声检测失败");
        if (!activity.LastVoice())
            return Error(L"没有听到说话声，请靠近麦克风重试");
        state = State::Working;
        Poll();
    }
    void Action()
    {
        if (state == State::Listening)
            return Finish();
        if (state == State::Working)
            return;
        if (state == State::Preview)
        {
            if (Focus(top) != focus)
                return Error(L"焦点已改变，未输入文字");
            for (int key : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN})
                if (GetAsyncKeyState(key) & 0x8000)
                    return;
            std::vector<INPUT> keys;
            for (wchar_t ch : message)
            {
                INPUT event{};
                event.type = INPUT_KEYBOARD;
                event.ki.wScan = ch;
                event.ki.dwFlags = KEYEVENTF_UNICODE;
                keys.push_back(event);
                event.ki.dwFlags |= KEYEVENTF_KEYUP;
                keys.push_back(event);
            }
            if (SendInput(static_cast<UINT>(keys.size()), keys.data(), sizeof(INPUT)) != keys.size())
                return Error(L"目标窗口未能接收全部文字");
        }
        DestroyWindow(hwnd);
    }
    void Tick()
    {
        // Non-activating windows may stop receiving mouse moves outside the client area.
        if (pressed)
        {
            POINT pt{};
            GetCursorPos(&pt);
            Move(pt);
            if (dragging && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000))
            {
                pressed = false;
                if (GetCapture() == hwnd)
                    ReleaseCapture();
            }
        }
        if (state == State::Error)
        {
            InvalidateRect(hwnd, nullptr, FALSE);
            KillTimer(hwnd, 1);
            return;
        }
        if (Focus(top) != focus)
        {
            DestroyWindow(hwnd);
            return;
        }
        if (state == State::Listening)
        {
            if (!mic.Drain(true))
                Error(L"录音中断，请检查麦克风");
            else if (!activity.Feed(mic.pcm))
                Error(L"人声检测失败");
            else if (!activity.LastVoice() && mic.pcm.size() >= speech::rate * 10)
                Error(L"未检测到说话声");
            else if (activity.Stopped(options.pauseMs))
            {
                commitOnReady = options.autoCommit;
                Finish();
            }
            else if (mic.pcm.size() >= speech::rate * 120)
                Finish();
        }
        if (state == State::Listening)
        {
            // Smooth the last five 40 ms energy samples, with a slower release back to dots.
            peak = std::max({0.012f, peak * 0.985f, *std::max_element(mic.levels.begin(), mic.levels.end())});
            for (size_t i = 0; i < bars.size(); ++i)
            {
                float target = std::sqrt(mic.levels[i] / peak);
                bars[i] += (target - bars[i]) * (target > bars[i] ? 0.6f : 0.32f);
            }
        }
        if (state == State::Listening || state == State::Working)
            Poll();
        if (state == State::Preview && commitOnReady)
        {
            commitOnReady = false;
            return Action();
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    void Paint()
    {
        auto canvas = surface.Get(hwnd, factory.Get(), scale);
        if (!canvas)
            return;
        ComPtr<ID2D1SolidColorBrush> brush;
        if (FAILED(canvas->CreateSolidColorBrush(ColorF(white), &brush)))
            return;
        canvas->BeginDraw();
        canvas->Clear(ColorF(0.f, 0.f, 0.f, 0.f));
        auto capsule =
            RoundedRect(RectF(0.5f, 0.5f, width - 0.5f, height - 0.5f), height / 2.f - 0.5f, height / 2.f - 0.5f);
        const auto mid = width / 2.f, cy = height / 2.f;
        const bool listening = state == State::Listening, working = state == State::Working;
        const auto now = GetTickCount64();
        bool live = (listening || working) && !message.empty() && !(listening && now < modelUntil);
        if (listening || working)
        {
            D2D1_GRADIENT_STOP stops[] = {{0, ColorF(0x1D2C45)}, {1, ColorF(0x0E1013)}};
            ComPtr<ID2D1GradientStopCollection> colors;
            ComPtr<ID2D1RadialGradientBrush> glow;
            if (SUCCEEDED(canvas->CreateGradientStopCollection(stops, 2, &colors)) &&
                SUCCEEDED(canvas->CreateRadialGradientBrush(
                    RadialGradientBrushProperties(Point2F(mid, cy - 6), Point2F(), mid, 43), colors.Get(), &glow)))
                canvas->FillRoundedRectangle(capsule, glow.Get());
            else
            {
                brush->SetColor(ColorF(0x0E1013));
                canvas->FillRoundedRectangle(capsule, brush.Get());
            }
            brush->SetColor(ColorF(white));
            if (listening && now < modelUntil)
            {
                const std::wstring name = qwen ? L"Qwen3" : L"SenseVoice";
                font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                canvas->DrawText(name.data(), static_cast<UINT32>(name.size()), font.Get(),
                                 RectF(edge, 0, width - edge, height), brush.Get());
            }
            else
            {
                for (int i = 0; i < 5; ++i)
                {
                    float pulse = 0.5f + 0.5f * std::sin((now % 1200) * 0.005235988f - i * 0.92f);
                    float x = live ? edge + 4.f + i * 5.5f : mid + (i - 2) * 10.f;
                    float half = 3.f + (working ? 0.f : 12.f * bars[i]);
                    brush->SetColor(ColorF(white, working ? 0.35f + 0.65f * pulse : 0.79f + 0.21f * bars[i]));
                    float radius = live ? 1.75f : 3.f;
                    if (live)
                        half *= 0.63f;
                    canvas->FillRoundedRectangle(
                        RoundedRect(RectF(x - radius, cy - half, x + radius, cy + half), radius, radius), brush.Get());
                }
            }
        }
        else
        {
            brush->SetColor(ColorF(0x0E1013));
            canvas->FillRoundedRectangle(capsule, brush.Get());
        }
        if (live || (!listening && !working))
        {
            font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            auto line = message;
            std::replace_if(line.begin(), line.end(), [](wchar_t ch) { return ch == L'\\r' || ch == L'\\n'; }, L' ');
            const float leftEdge = live ? edge + 39.f : edge;
            const float available = width - edge - leftEdge;
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(fonts->CreateTextLayout(line.data(), static_cast<UINT32>(line.size()), font.Get(), available,
                                                  height, &layout)))
            {
                DWRITE_TEXT_METRICS metrics{};
                layout->GetMetrics(&metrics);
                maxScroll = std::max(0.f, metrics.width - available);
                if (live)
                    scroll = maxScroll;
                canvas->PushAxisAlignedClip(RectF(leftEdge, 0, width - edge, height), D2D1_ANTIALIAS_MODE_ALIASED);
                const auto colour = state == State::Error ? 0xFFBAAA : white;
                brush->SetColor(ColorF(colour));
                ComPtr<ID2D1LinearGradientBrush> fade;
                const bool clippedLeft = scroll > 0.5f, clippedRight = scroll + 0.5f < maxScroll;
                if (clippedLeft || clippedRight)
                {
                    constexpr float fadeWidth = 28.f;
                    const float ramp = fadeWidth / available;
                    D2D1_GRADIENT_STOP stops[] = {{0, ColorF(colour, clippedLeft ? 0.f : 1.f)},
                                                  {ramp, ColorF(colour)},
                                                  {1 - ramp, ColorF(colour)},
                                                  {1, ColorF(colour, clippedRight ? 0.f : 1.f)}};
                    ComPtr<ID2D1GradientStopCollection> colors;
                    if (SUCCEEDED(canvas->CreateGradientStopCollection(stops, 4, &colors)))
                        canvas->CreateLinearGradientBrush(
                            LinearGradientBrushProperties(Point2F(leftEdge, 0), Point2F(leftEdge + available, 0)),
                            colors.Get(), &fade);
                    surface.BlurEdges(clippedLeft ? leftEdge : 0, clippedRight ? leftEdge + available : 0, scale);
                }
                canvas->DrawTextLayout(
                    Point2F(leftEdge + (live ? 0.f : std::max(0.f, (available - metrics.width) / 2)) - scroll, 0),
                    layout.Get(), fade ? static_cast<ID2D1Brush *>(fade.Get()) : brush.Get());
                canvas->PopAxisAlignedClip();
                if (!live && maxScroll > 0)
                {
                    float thumb = std::max(20.f, available * available / metrics.width);
                    float left = edge + (available - thumb) * scroll / maxScroll;
                    brush->SetColor(ColorF(white, 0.4f));
                    canvas->FillRoundedRectangle(RoundedRect(RectF(left, height - 6, left + thumb, height - 4), 1, 1),
                                                 brush.Get());
                }
            }
        }
        if (hover || state == State::Preview || state == State::Error)
        {
            brush->SetColor(ColorF(white, 0.68f));
            canvas->DrawLine(Point2F(18, cy - 4.5f), Point2F(27, cy + 4.5f), brush.Get(), 1.7f);
            canvas->DrawLine(Point2F(18, cy + 4.5f), Point2F(27, cy - 4.5f), brush.Get(), 1.7f);
            const float x = width - 22.f;
            brush->SetColor(ColorF(white));
            if (listening)
                canvas->FillRoundedRectangle(RoundedRect(RectF(x - 5, cy - 5, x + 5, cy + 5), 2, 2), brush.Get());
            else if (state == State::Preview)
            {
                canvas->DrawLine(Point2F(x - 7, cy), Point2F(x - 2, cy + 5), brush.Get(), 2);
                canvas->DrawLine(Point2F(x - 3, cy + 5), Point2F(x + 7, cy - 5), brush.Get(), 2);
            }
        }
        surface.Present(hwnd);
    }
};
LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    auto p = reinterpret_cast<Panel *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!p)
        return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg)
    {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_HOTKEY:
        if (wp == 2 && p->enterBound)
        {
            if (Focus(p->top) != p->focus)
            {
                DestroyWindow(hwnd);
                return 0;
            }
            if (p->state == State::Preview)
                p->Action();
            else
            {
                p->commitOnReady = true;
                if (p->state == State::Listening)
                    p->Finish();
            }
        }
        else if (wp == 1)
            DestroyWindow(hwnd);
        return 0;
    case WM_APP + 1:
        if (p->state == State::Listening)
            p->Finish();
        return 0;
    case WM_LBUTTONDOWN: {
        GetCursorPos(&p->down);
        RECT r{};
        GetWindowRect(hwnd, &r);
        p->original = {(r.left + r.right) / 2, (r.top + r.bottom) / 2};
        p->pressed = true;
        p->dragging = false;
        SetCapture(hwnd);
        return 0;
    }
    case WM_CAPTURECHANGED:
        p->pressed = false;
        return 0;
    case WM_MOUSEMOVE:
        if (p->pressed && (wp & MK_LBUTTON))
        {
            POINT pt{};
            GetCursorPos(&pt);
            p->Move(pt);
            if (p->dragging)
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        }
        if (!p->hover)
        {
            TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
            p->hover = TrackMouseEvent(&tracking) != FALSE;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_MOUSELEAVE:
        p->hover = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL:
        p->scroll = std::clamp(p->scroll - GET_WHEEL_DELTA_WPARAM(wp) * 0.7f, 0.f, p->maxScroll);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        if (!p->pressed)
            return 0;
        POINT pt{};
        GetCursorPos(&pt);
        p->Move(pt);
        p->pressed = false;
        if (GetCapture() == hwnd)
            ReleaseCapture();
        if (p->dragging)
            return 0;
        float x = LOWORD(lp) / p->scale;
        if (x < edge)
            DestroyWindow(hwnd);
        else if (x >= p->width - edge && (p->state == State::Listening || p->state == State::Preview))
            p->Action();
        else if (x < p->width - edge && p->state == State::Listening && p->switchable)
        {
            p->qwen = !p->qwen;
            p->submitted = 0;
            p->submittedVoice = 0;
            p->modelUntil = GetTickCount64() + 900;
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == 2)
            DestroyWindow(hwnd);
        else
            p->Tick();
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        p->Paint();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DESTROY:
        p->mic.Stop();
        UnregisterHotKey(hwnd, 1);
        UnregisterHotKey(hwnd, 2);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR args, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto lock = CreateMutexW(nullptr, FALSE, L"Local\\Yantai.SpeechPanel");
    if (!lock || GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;
    Panel panel;
    panel.top = reinterpret_cast<HWND>(_wcstoui64(args, nullptr, 10));
    panel.focus = Focus(panel.top);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, panel.factory.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(panel.fonts.GetAddressOf()))) ||
        FAILED(panel.fonts->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14, L"zh-CN",
                                             &panel.font)))
        return 1;
    panel.font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    panel.font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    WNDCLASSW wc{};
    wc.hInstance = instance;
    wc.lpszClassName = L"Yantai.SpeechPanel";
    wc.lpfnWndProc = Proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(panel.top, MONITOR_DEFAULTTONEAREST), &mi);
    auto r = mi.rcWork;
    auto hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName,
                                L"语音输入", WS_POPUP, r.left, r.top, compactWidth, height, nullptr, nullptr, instance,
                                nullptr);
    if (!hwnd)
        return 1;
    panel.hwnd = hwnd;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&panel));
    panel.scale = GetDpiForWindow(hwnd) / 96.f;
    panel.work = r;
    panel.anchor = {(r.left + r.right) / 2, r.bottom - std::lround((64 + height / 2) * panel.scale)};
    panel.Place(compactWidth);
    if (!SetTimer(hwnd, 1, 32, nullptr))
        return 1;
    panel.Start();
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
