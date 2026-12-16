#include <nlohmann/json.hpp>

#include <winsock2.h>
#include <ws2tcpip.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dwmapi.h>
#include <gdiplus.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "implot.h"
#include <ixwebsocket/IXNetSystem.h>

#include "resource.h"

#include "app/AppState.hpp"
#include "app/IconAndShortcut.hpp"
#include "app/ThemeEngine.hpp"
#include "engine/CandleAggregator.hpp"
#include "engine/ChartAnalytics.hpp"
#include "engine/OrderGuard.hpp"
#include "engine/QuantEngine.hpp"
#include "engine/SmartScanner.hpp"
#include "net/CryptoWsClient.hpp"
#include "net/KalshiClient.hpp"
#include "security/DpapiVault.hpp"
#include "storage/Database.hpp"
#include "ui/MainWindow.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

ID3D11Device* g_pd3dDevice = nullptr;
ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
IDXGISwapChain* g_pSwapChain = nullptr;
ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

void CreateRenderTarget() {
    if (!g_pSwapChain || !g_pd3dDevice) return;
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer) {
        g_pd3dDevice->CreateRenderTargetView(backBuffer, nullptr, &g_mainRenderTargetView);
        backBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               levels, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
                                               &g_pd3dDevice, &obtained, &g_pd3dDeviceContext);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                           levels, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
                                           &g_pd3dDevice, &obtained, &g_pd3dDeviceContext);
    }
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return g_mainRenderTargetView != nullptr;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

ID3D11ShaderResourceView* CreateTextureFromRGBA(ID3D11Device* device, int size, const unsigned char* rgba) {
    if (!device || !rgba || size <= 0) return nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(size);
    desc.Height = static_cast<UINT>(size);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    D3D11_SUBRESOURCE_DATA sub{};
    sub.pSysMem = rgba;
    sub.SysMemPitch = static_cast<UINT>(size * 4);
    sub.SysMemSlicePitch = 0;

    ID3D11Texture2D* texture = nullptr;
    if (FAILED(device->CreateTexture2D(&desc, &sub, &texture)) || !texture) return nullptr;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    const HRESULT hr = device->CreateShaderResourceView(texture, &srvDesc, &srv);
    texture->Release();
    return SUCCEEDED(hr) ? srv : nullptr;
}

LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui::GetCurrentContext() != nullptr) {
        if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    }
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            if (mmi) {
                mmi->ptMinTrackSize.x = 1180;
                mmi->ptMinTrackSize.y = 760;
            }
            return 0;
        }
        case WM_SIZE:
            if (g_pd3dDevice != nullptr && g_pSwapChain != nullptr && wParam != SIZE_MINIMIZED) {
                const UINT width = static_cast<UINT>(LOWORD(lParam));
                const UINT height = static_cast<UINT>(HIWORD(lParam));
                if (width > 0 && height > 0) {
                    CleanupRenderTarget();
                    g_pSwapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
                    CreateRenderTarget();
                }
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void DrawInitializingFrame() {
    if (!g_pd3dDeviceContext || !g_mainRenderTargetView) return;
    const float clear[4] = { 0.05f, 0.04f, 0.08f, 1.0f };
    g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
    g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear);
    if (g_pSwapChain) g_pSwapChain->Present(1, 0);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    ImGui_ImplWin32_EnableDpiAwareness();

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool comInitialized = SUCCEEDED(coHr);

    Gdiplus::GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    if (Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr) != Gdiplus::Ok) {
        MessageBoxW(nullptr, L"GDI+ initialization failed.", L"XenosAI", MB_ICONERROR | MB_OK);
        if (comInitialized) CoUninitialize();
        return 1;
    }

    // Programmatic multi-resolution .ico is written next to the executable if missing.
    {
        const std::wstring runtimeIcon = XenosAI::Icon::executableDir() + L"\\xenosai.ico";
        XenosAI::Icon::ensureIconFile(runtimeIcon);
    }

    HICON hIconBig = XenosAI::Icon::loadAppIcon(hInstance, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    if (!hIconBig) hIconBig = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_XENOSAI));
    if (!hIconBig) hIconBig = LoadIconW(nullptr, IDI_APPLICATION);
    HICON hIconSmall = XenosAI::Icon::loadAppIcon(hInstance, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    if (!hIconSmall) hIconSmall = hIconBig;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = hIconBig;
    wc.hIconSm = hIconSmall;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = L"XenosAIDesktopWindow";
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(nullptr, L"Could not register the XenosAI window class.", L"XenosAI", MB_ICONERROR | MB_OK);
        Gdiplus::GdiplusShutdown(gdiplusToken);
        if (comInitialized) CoUninitialize();
        return 1;
    }

    const int winW = 1540;
    const int winH = 960;
    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    const int screenH = GetSystemMetrics(SM_CYSCREEN);
    const int posX = std::max(0, (screenW - winW) / 2);
    const int posY = std::max(0, (screenH - winH) / 2);

    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"XenosAI - Live Kalshi Coach",
                                WS_OVERLAPPEDWINDOW, posX, posY, winW, winH,
                                nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) {
        UnregisterClassW(wc.lpszClassName, hInstance);
        Gdiplus::GdiplusShutdown(gdiplusToken);
        if (comInitialized) CoUninitialize();
        return 1;
    }
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hIconBig));
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIconSmall));

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        DestroyWindow(hwnd);
        UnregisterClassW(wc.lpszClassName, hInstance);
        Gdiplus::GdiplusShutdown(gdiplusToken);
        if (comInitialized) CoUninitialize();
        return 1;
    }

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);
    DrawInitializingFrame();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

    XenosAI::App::AppContext ctx;
    XenosAI::App::AppState state;
    ctx.state = &state;

    ImFont* uiFont = nullptr;
    ImFont* monoFont = nullptr;
    ImFont* boldFont = nullptr;
    ImFont* monoBoldFont = nullptr;
    {
        ImFontGlyphRangesBuilder rangesBuilder;
        rangesBuilder.AddRanges(io.Fonts->GetGlyphRangesDefault());
        rangesBuilder.AddText("—–•·…≥≤×→←");
        static ImVector<ImWchar> glyphRanges;
        rangesBuilder.BuildRanges(&glyphRanges);
        uiFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f, nullptr, glyphRanges.Data);
        monoFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", 16.0f, nullptr, glyphRanges.Data);
        boldFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 20.0f, nullptr, glyphRanges.Data);
        monoBoldFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consolab.ttf", 21.0f, nullptr, glyphRanges.Data);
    }
    if (!uiFont) uiFont = io.Fonts->AddFontDefault();
    if (!monoFont) monoFont = uiFont;
    if (!boldFont) boldFont = uiFont;
    if (!monoBoldFont) monoBoldFont = monoFont ? monoFont : uiFont;
    ctx.uiFont = uiFont;
    ctx.monoFont = monoFont;
    ctx.boldFont = boldFont;
    ctx.monoBoldFont = monoBoldFont;
    ctx.animationsEnabled = XenosAI::Icon::animationsEnabled();

    // Logo texture for the header and Setup Wizard
    {
        std::vector<unsigned char> rgba;
        if (XenosAI::Icon::renderLogoRGBA(128, rgba)) {
            ctx.logoTextureSrv = CreateTextureFromRGBA(g_pd3dDevice, 128, rgba.data());
        }
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // Services
    XenosAI::Security::DpapiVault vault;
    ctx.vault = &vault;
    std::string vaultErr;
    const bool vaultLoaded = vault.load(ctx.config, &vaultErr);
    if (!vaultLoaded) {
        ctx.config = XenosAI::App::AppConfig{};
    }
    ctx.config.protectedFloorUsd = std::max(XenosAI::App::kProtectedFloorDefaultUSD, ctx.config.protectedFloorUsd);
    state.darkMode.store(ctx.config.darkMode, std::memory_order_release);
    state.smartModeEnabled.store(ctx.config.smartMode, std::memory_order_release);
    state.protectedFloorUsd.store(ctx.config.protectedFloorUsd, std::memory_order_release);
    state.autoTradeEnabled.store(false, std::memory_order_release); // hard default: OFF
    state.configured.store(false, std::memory_order_release);
    state.connected.store(false, std::memory_order_release);

    XenosAI::App::ThemeEngine theme;
    ctx.theme = &theme;
    theme.setDark(ctx.config.darkMode, true);

    XenosAI::Storage::Database db;
    ctx.db = &db;
    std::vector<XenosAI::App::Candle> history;
    history.reserve(10080);
    if (db.open(XenosAI::Storage::Database::defaultDbPath())) {
        db.loadCandles1m(history, 10080);
        std::vector<XenosAI::App::TradeCallout> callouts;
        std::vector<XenosAI::App::Fill> fills;
        std::vector<XenosAI::App::EquityPoint> equity;
        db.loadCallouts(callouts, 2000);
        db.loadFills(fills, 2000);
        db.loadEquity(equity, 5000);
        uint64_t maxCalloutId = 0;
        for (const auto& c : callouts) maxCalloutId = std::max(maxCalloutId, c.id);
        state.calloutSeq.store(maxCalloutId, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(state.dataMutex);
            state.callouts = std::move(callouts);
            state.fills = std::move(fills);
            state.equity = std::move(equity);
        }
    } else {
        state.addLog("WARN", "SQLite database failed to open; live aggregation will continue in memory.");
    }

    XenosAI::Engine::CandleAggregator aggregator(&state, &db);
    ctx.aggregator = &aggregator;
    aggregator.seedHistory(history);

    XenosAI::Engine::ChartAnalytics analytics;
    ctx.analytics = &analytics;

    XenosAI::Engine::QuantEngine quant(&ctx);
    ctx.quant = &quant;

    XenosAI::Net::KalshiClient kalshi(&state, &db);
    ctx.kalshi = &kalshi;

    XenosAI::Net::CryptoWsClient crypto(&state);
    ctx.cryptoWs = &crypto;

    XenosAI::Engine::SmartScanner scanner(&ctx);
    ctx.scanner = &scanner;

    XenosAI::Engine::OrderGuard guard(&ctx);
    ctx.guard = &guard;

    state.addLog("INFO", "XenosAI started. Vault " + std::string(vaultLoaded ? "loaded." : "not found - complete Setup."));
    if (!ctx.config.apiKeyId.empty() && !ctx.config.privateKeyPem.empty()) {
        std::string err;
        if (kalshi.configure(ctx.config.apiKeyId, ctx.config.privateKeyPem, ctx.config.baseUrl, &err)) {
            XenosAI::App::BalanceSnapshot bal;
            if (!kalshi.testConnection(bal, &err)) {
                state.addLog("WARN", "Kalshi startup live test failed: " + err);
                if (err.find("401") != std::string::npos || err.find("403") != std::string::npos) {
                    kalshi.shutdown();
                    state.configured.store(false, std::memory_order_release);
                }
            }
        } else {
            state.addLog("ERROR", "Kalshi startup configure failed: " + err);
            state.configured.store(false, std::memory_order_release);
        }
    }

    ix::initNetSystem();

    aggregator.start();
    quant.start();
    crypto.start();
    scanner.start();
    guard.start();

    auto mainWindow = std::make_unique<XenosAI::UI::MainWindow>(&ctx);
    mainWindow->setHwnd(hwnd);
    mainWindow->init();

    bool running = true;
    auto lastFrame = std::chrono::steady_clock::now();
    while (running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) running = false;
        }
        if (!running) break;

        RECT rc{};
        GetClientRect(hwnd, &rc);
        if ((rc.right - rc.left) <= 0 || (rc.bottom - rc.top) <= 0 || !g_mainRenderTargetView) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            lastFrame = std::chrono::steady_clock::now();
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - lastFrame).count();
        lastFrame = now;
        dt = std::clamp(dt, 0.0f, 0.05f);

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        mainWindow->update(dt);
        mainWindow->draw(dt);

        ImGui::Render();
        const XenosAI::App::ThemePalette& pal = theme.palette();
        const float clearColor[4] = { pal.windowBg.x, pal.windowBg.y, pal.windowBg.z, 1.0f };
        g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_pSwapChain->Present(1, 0); // VSync locked at 60 FPS
    }

    mainWindow.reset();

    guard.stop();
    scanner.stop();
    quant.stop();
    crypto.stop();
    ix::uninitNetSystem();
    aggregator.stop();
    kalshi.shutdown();
    db.close();

    if (ctx.logoTextureSrv) {
        static_cast<ID3D11ShaderResourceView*>(ctx.logoTextureSrv)->Release();
        ctx.logoTextureSrv = nullptr;
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    CleanupDeviceD3D();

    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, hInstance);
    if (hIconSmall && hIconSmall != hIconBig) DestroyIcon(hIconSmall);
    if (hIconBig) DestroyIcon(hIconBig);

    Gdiplus::GdiplusShutdown(gdiplusToken);
    if (comInitialized) CoUninitialize();
    return 0;
}
