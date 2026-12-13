#pragma once
#include <windows.h>
#include <d2d1.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <vector>

// A premultiplied DIB preserves Direct2D coverage at the curved edge. A Win32
// region or colour key would quantize that coverage to a binary pixel mask.
class LayeredSurface
{
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bitmap{};
    HGDIOBJ previous{};
    SIZE size{};
    void *bits{};
    int left{}, right{}, band{};
    // Only soften the clipped side of the text. Keep the waveform, action icons
    // and the actual rounded window edge outside the sampling area.
    void Soften(int edge, int step)
    {
        if (!edge || !bits || band < 1)
            return;
        std::vector<RGBQUAD> row(band + 1);
        for (int y = size.cy / 4; y < 3 * size.cy / 4; ++y)
        {
            auto pixels = static_cast<RGBQUAD *>(bits) + y * size.cx + edge;
            for (int x = 0; x <= band; ++x)
                row[x] = pixels[x * step];
            for (int x = 0; x < band; ++x)
            {
                int radius = (band - x + 4) / 8;
                if (!radius)
                    break;
                int lo = std::max(0, x - radius), hi = std::min(band, x + radius), n = hi - lo + 1;
                int b = 0, g = 0, r = 0;
                for (int i = lo; i <= hi; ++i)
                {
                    b += row[i].rgbBlue;
                    g += row[i].rgbGreen;
                    r += row[i].rgbRed;
                }
                pixels[x * step] = {static_cast<BYTE>(b / n), static_cast<BYTE>(g / n), static_cast<BYTE>(r / n), 255};
            }
        }
    }
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target;

  public:
    LayeredSurface() = default;
    LayeredSurface(const LayeredSurface &) = delete;
    LayeredSurface &operator=(const LayeredSurface &) = delete;
    ~LayeredSurface()
    {
        Reset();
        if (dc)
            DeleteDC(dc);
    }
    void Reset()
    {
        target.Reset();
        if (bitmap)
        {
            SelectObject(dc, previous);
            DeleteObject(bitmap);
            bitmap = nullptr;
        }
    }
    ID2D1DCRenderTarget *Get(HWND hwnd, ID2D1Factory *factory, float scale)
    {
        if (target)
            return target.Get();
        if (!dc)
            return nullptr;
        RECT r{};
        GetClientRect(hwnd, &r);
        size = {r.right, r.bottom};
        BITMAPINFO info{};
        auto &h = info.bmiHeader;
        h.biSize = sizeof(h);
        h.biWidth = size.cx;
        h.biHeight = -size.cy;
        h.biPlanes = 1;
        h.biBitCount = 32;
        h.biCompression = BI_RGB;
        bits = nullptr;
        bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap)
            return nullptr;
        previous = SelectObject(dc, bitmap);
        auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96 * scale, 96 * scale);
        if (FAILED(factory->CreateDCRenderTarget(&props, &target)) || FAILED(target->BindDC(dc, &r)))
        {
            Reset();
            return nullptr;
        }
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        return target.Get();
    }
    void BlurEdges(float x1, float x2, float scale)
    {
        left = x1 ? static_cast<int>(std::ceil(x1 * scale)) : 0;
        right = x2 ? static_cast<int>(std::floor(x2 * scale)) - 1 : 0;
        band = static_cast<int>(20 * scale);
    }
    void Present(HWND hwnd)
    {
        POINT src{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        auto hr = target->EndDraw();
        if (SUCCEEDED(hr) && (left || right))
        {
            GdiFlush();
            if (left > 0 && left + band < size.cx)
                Soften(left, 1);
            if (right >= band && right < size.cx)
                Soften(right, -1);
        }
        left = right = 0;
        if (FAILED(hr) || !UpdateLayeredWindow(hwnd, nullptr, nullptr, &size, dc, &src, 0, &blend, ULW_ALPHA))
            Reset();
    }
};
