#include "app/IconAndShortcut.hpp"

#include <objbase.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <shobjidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "resource.h"

namespace XenosAI::Icon {

namespace {

using namespace Gdiplus;

void buildRoundedRectPath(GraphicsPath& path, float x, float y, float w, float h, float radius) {
    path.Reset();
    const float d = radius * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

bool buildXPath(GraphicsPath& outPath, float size) {
    const wchar_t* families[] = { L"Segoe UI Black", L"Arial Black", L"Segoe UI", L"Arial" };
    const float targetW = size * 0.54f;
    const float targetH = size * 0.54f;

    for (const wchar_t* famName : families) {
        FontFamily family(famName);
        if (family.GetLastStatus() != Ok) continue;

        GraphicsPath candidate;
        StringFormat fmt;
        fmt.SetAlignment(StringAlignmentCenter);
        fmt.SetLineAlignment(StringAlignmentCenter);
        fmt.SetFormatFlags(StringFormatFlagsNoWrap);

        const float emSize = size * 0.72f;
        const PointF origin(size * 0.5f, size * 0.5f);
        if (candidate.AddString(L"X", 1, &family, FontStyleRegular, emSize, origin, &fmt) != Ok) continue;
        if (candidate.GetPointCount() == 0) continue;

        RectF bounds;
        if (candidate.GetBounds(&bounds) != Ok) continue;
        if (bounds.Width <= 1.0f || bounds.Height <= 1.0f) continue;

        const float sx = targetW / bounds.Width;
        const float sy = targetH / bounds.Height;
        const float dx = size * 0.5f - (bounds.X + bounds.Width * 0.5f) * sx;
        const float dy = size * 0.5f - (bounds.Y + bounds.Height * 0.5f) * sy;
        Matrix mat(sx, 0.0f, 0.0f, sy, dx, dy);
        if (candidate.Transform(&mat) != Ok) continue;

        outPath.Reset();
        outPath.AddPath(&candidate, FALSE);
        return true;
    }
    return false;
}

bool drawLogoBitmap(Bitmap& bmp, int size) {
    if (size < 8) return false;
    if (bmp.GetLastStatus() != Ok) return false;

    Graphics g(&bmp);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    g.SetCompositingQuality(CompositingQualityHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.Clear(Color(0, 0, 0, 0));

    const float s = static_cast<float>(size);
    const float inset = std::max(0.5f, s * 0.015f);
    const RectF bgRect(inset, inset, s - inset * 2.0f, s - inset * 2.0f);
    const float radius = s * 0.22f;
    GraphicsPath bgPath;
    buildRoundedRectPath(bgPath, bgRect.X, bgRect.Y, bgRect.Width, bgRect.Height, radius);
    LinearGradientBrush bgBrush(PointF(0.0f, bgRect.Y), PointF(0.0f, bgRect.Y + bgRect.Height),
                                Color(255, 0x7B, 0x2C, 0xBF), Color(255, 0x9D, 0x4E, 0xDD));
    g.FillPath(&bgBrush, &bgPath);

    // A very subtle top sheen keeps the rounded square crisp at 16 px.
    if (size >= 32) {
        SolidBrush sheen(Color(22, 255, 255, 255));
        GraphicsPath sheenPath;
        buildRoundedRectPath(sheenPath, bgRect.X + s * 0.04f, bgRect.Y + s * 0.04f,
                             bgRect.Width - s * 0.08f, bgRect.Height * 0.44f, radius * 0.72f);
        g.FillPath(&sheen, &sheenPath);
    }

    GraphicsPath xPath;
    if (buildXPath(xPath, s)) {
        SolidBrush crimson(Color(255, 0xFF, 0x2E, 0x55));
        Pen whitePen(Color(255, 0xFF, 0xFF, 0xFF), std::max(1.15f, s * 0.06f));
        whitePen.SetLineJoin(LineJoinMiter);
        whitePen.SetMiterLimit(3.0f);
        g.FillPath(&crimson, &xPath);
        g.DrawPath(&whitePen, &xPath);
    } else {
        // Deterministic geometric fallback: two wide crimson diagonals with a white halo.
        const float c = s * 0.5f;
        const float half = s * 0.26f;
        Pen halo(Color(255, 255, 255, 255), std::max(1.5f, s * 0.19f));
        halo.SetStartCap(LineCapFlat);
        halo.SetEndCap(LineCapFlat);
        g.DrawLine(&halo, c - half, c - half, c + half, c + half);
        g.DrawLine(&halo, c + half, c - half, c - half, c + half);
        Pen crimson(Color(255, 0xFF, 0x2E, 0x55), std::max(1.0f, s * 0.13f));
        crimson.SetStartCap(LineCapFlat);
        crimson.SetEndCap(LineCapFlat);
        g.DrawLine(&crimson, c - half, c - half, c + half, c + half);
        g.DrawLine(&crimson, c + half, c - half, c - half, c + half);
    }

    return true;
}

void appendLe16(std::vector<unsigned char>& out, uint16_t v) {
    out.push_back(static_cast<unsigned char>(v & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
}

void appendLe32(std::vector<unsigned char>& out, uint32_t v) {
    out.push_back(static_cast<unsigned char>(v & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
    out.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
}

void patchLe32(std::vector<unsigned char>& out, size_t offset, uint32_t v) {
    out[offset + 0] = static_cast<unsigned char>(v & 0xFF);
    out[offset + 1] = static_cast<unsigned char>((v >> 8) & 0xFF);
    out[offset + 2] = static_cast<unsigned char>((v >> 16) & 0xFF);
    out[offset + 3] = static_cast<unsigned char>((v >> 24) & 0xFF);
}

std::vector<unsigned char> buildIconImageEntry(const std::vector<unsigned char>& rgba, int size) {
    std::vector<unsigned char> img;
    img.reserve(40 + size * size * 4 + ((size + 31) / 32) * 4 * size);

    // BITMAPINFOHEADER
    appendLe32(img, 40);
    appendLe32(img, static_cast<uint32_t>(size));
    appendLe32(img, static_cast<uint32_t>(size * 2)); // XOR + AND masks
    appendLe16(img, 1);
    appendLe16(img, 32);
    appendLe32(img, 0); // BI_RGB
    appendLe32(img, static_cast<uint32_t>(size * size * 4));
    appendLe32(img, 0);
    appendLe32(img, 0);
    appendLe32(img, 0);
    appendLe32(img, 0);

    // BGRA pixels, bottom-up (top-down RGBA input).
    for (int y = size - 1; y >= 0; --y) {
        const unsigned char* row = rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(size) * 4;
        for (int x = 0; x < size; ++x) {
            const unsigned char r = row[x * 4 + 0];
            const unsigned char g = row[x * 4 + 1];
            const unsigned char b = row[x * 4 + 2];
            const unsigned char a = row[x * 4 + 3];
            img.push_back(b);
            img.push_back(g);
            img.push_back(r);
            img.push_back(a);
        }
    }

    // AND mask, bottom-up, 1 bpp padded to 32-bit rows.
    const int maskStride = ((size + 31) / 32) * 4;
    for (int y = size - 1; y >= 0; --y) {
        std::vector<unsigned char> rowBytes(static_cast<size_t>(maskStride), 0);
        const unsigned char* row = rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(size) * 4;
        for (int x = 0; x < size; ++x) {
            const unsigned char a = row[x * 4 + 3];
            if (a < 16) {
                rowBytes[static_cast<size_t>(x) / 8] |= static_cast<unsigned char>(1u << (7 - (x & 7)));
            }
        }
        img.insert(img.end(), rowBytes.begin(), rowBytes.end());
    }
    return img;
}

std::wstring exePath() {
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0) return L"";
    return std::wstring(buf, buf + n);
}

} // namespace

bool renderLogoRGBA(int size, std::vector<unsigned char>& outRGBA) {
    if (size < 8 || size > 1024) return false;
    Bitmap bmp(size, size, PixelFormat32bppARGB);
    if (bmp.GetLastStatus() != Ok) return false;
    if (!drawLogoBitmap(bmp, size)) return false;
    outRGBA.assign(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            Color c;
            if (bmp.GetPixel(x, y, &c) != Ok) continue;
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4;
            outRGBA[idx + 0] = c.GetR();
            outRGBA[idx + 1] = c.GetG();
            outRGBA[idx + 2] = c.GetB();
            outRGBA[idx + 3] = c.GetA();
        }
    }
    return true;
}

bool generateIcoFile(const std::wstring& path) {
    if (path.empty()) return false;
    const int sizes[] = { 16, 32, 48, 64, 128, 256 };
    const int count = static_cast<int>(std::size(sizes));

    struct Entry {
        int size = 0;
        std::vector<unsigned char> image;
        uint32_t offset = 0;
    };
    std::vector<Entry> entries;
    entries.reserve(static_cast<size_t>(count));
    for (int sz : sizes) {
        std::vector<unsigned char> rgba;
        if (!renderLogoRGBA(sz, rgba)) return false;
        Entry e;
        e.size = sz;
        e.image = buildIconImageEntry(rgba, sz);
        entries.push_back(std::move(e));
    }

    std::vector<unsigned char> file;
    file.reserve(6 + 16 * count + 400000);
    appendLe16(file, 0); // reserved
    appendLe16(file, 1); // type icon
    appendLe16(file, static_cast<uint16_t>(count));

    const size_t dirStart = file.size();
    for (int i = 0; i < count; ++i) {
        const int sz = entries[static_cast<size_t>(i)].size;
        file.push_back(static_cast<unsigned char>(sz >= 256 ? 0 : sz));
        file.push_back(static_cast<unsigned char>(sz >= 256 ? 0 : sz));
        file.push_back(0); // palette count
        file.push_back(0); // reserved
        appendLe16(file, 1);  // planes
        appendLe16(file, 32); // bit count
        appendLe32(file, static_cast<uint32_t>(entries[static_cast<size_t>(i)].image.size()));
        appendLe32(file, 0); // patched below
    }

    for (int i = 0; i < count; ++i) {
        auto& e = entries[static_cast<size_t>(i)];
        e.offset = static_cast<uint32_t>(file.size());
        patchLe32(file, dirStart + static_cast<size_t>(i) * 16 + 12, e.offset);
        file.insert(file.end(), e.image.begin(), e.image.end());
    }

    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);

    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    return out.good();
}

bool ensureIconFile(const std::wstring& path) {
    if (path.empty()) return false;
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::path(path), ec)) return true;
    return generateIcoFile(path);
}

std::wstring executableDir() {
    std::error_code ec;
    const std::filesystem::path p(exePath());
    const std::filesystem::path parent = p.parent_path();
    if (parent.empty()) return L".";
    return parent.wstring();
}

HICON loadAppIcon(HINSTANCE instance, int cx, int cy) {
    HICON icon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_XENOSAI), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR));
    if (icon) return icon;
    std::wstring ico = executableDir() + L"\\xenosai.ico";
    return static_cast<HICON>(LoadImageW(nullptr, ico.c_str(), IMAGE_ICON, cx, cy, LR_LOADFROMFILE | LR_DEFAULTCOLOR));
}

bool createDesktopShortcut(std::wstring* outPath, std::string* error) {
    auto fail = [&](const char* msg) -> bool {
        if (error) *error = msg;
        return false;
    };

    const std::wstring exe = exePath();
    if (exe.empty()) return fail("Could not resolve the running executable path.");

    PWSTR desktopRaw = nullptr;
    HRESULT hr = SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktopRaw);
    if (FAILED(hr) || !desktopRaw) {
        if (desktopRaw) CoTaskMemFree(desktopRaw);
        return fail("Could not locate the Desktop folder.");
    }
    std::wstring desktop(desktopRaw);
    CoTaskMemFree(desktopRaw);

    const std::wstring lnkPath = desktop + L"\\XenosAI.lnk";

    IShellLinkW* link = nullptr;
    hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (FAILED(hr) || !link) return fail("CoCreateInstance(CLSID_ShellLink) failed.");

    bool ok = false;
    IPersistFile* persist = nullptr;
    const std::wstring workDir = executableDir();
    link->SetPath(exe.c_str());
    link->SetArguments(L"");
    link->SetWorkingDirectory(workDir.c_str());
    link->SetDescription(L"XenosAI - live Kalshi coach and guarded trading terminal");
    link->SetIconLocation(exe.c_str(), 0);

    hr = link->QueryInterface(IID_PPV_ARGS(&persist));
    if (SUCCEEDED(hr) && persist) {
        hr = persist->Save(lnkPath.c_str(), TRUE);
        if (SUCCEEDED(hr)) {
            ok = true;
            if (outPath) *outPath = lnkPath;
        } else {
            fail("IPersistFile::Save failed for the Desktop shortcut.");
        }
        persist->Release();
    } else {
        fail("Could not query IPersistFile on the shell link.");
    }
    link->Release();
    return ok;
}

bool animationsEnabled() {
    BOOL enabled = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) return true;
    return enabled != FALSE;
}

} // namespace XenosAI::Icon

#ifdef XENOSAI_BUILD_ICON_TOOL
int main(int argc, char** argv) {
    std::string narrow = (argc > 1 && argv[1]) ? std::string(argv[1]) : std::string("resources/xenosai.ico");
    std::wstring path;
    auto convert = [&](UINT codePage) -> bool {
        const int n = MultiByteToWideChar(codePage, MB_ERR_INVALID_CHARS, narrow.c_str(), -1, nullptr, 0);
        if (n <= 1) return false;
        path.resize(static_cast<size_t>(n));
        if (MultiByteToWideChar(codePage, 0, narrow.c_str(), -1, path.data(), n) <= 0) return false;
        path.resize(static_cast<size_t>(n - 1));
        return true;
    };
    if (!narrow.empty()) {
        if (!convert(CP_UTF8)) convert(CP_ACP);
    }
    if (path.empty()) path = L"resources/xenosai.ico";

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Gdiplus::GdiplusStartupInput gdiplusStartupInput;
    ULONG_PTR gdiplusToken = 0;
    if (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusStartupInput, nullptr) != Gdiplus::Ok) {
        CoUninitialize();
        return 2;
    }
    const bool ok = XenosAI::Icon::generateIcoFile(path);
    Gdiplus::GdiplusShutdown(gdiplusToken);
    CoUninitialize();
    return ok ? 0 : 1;
}
#endif
