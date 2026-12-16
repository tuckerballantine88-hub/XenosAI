#include "ui/MainWindow.hpp"

#include "app/IconAndShortcut.hpp"
#include "engine/OrderGuard.hpp"
#include "net/KalshiClient.hpp"
#include "security/DpapiVault.hpp"
#include "ui/ChartView.hpp"
#include "ui/CoachPanel.hpp"
#include "ui/SetupWizard.hpp"
#include "ui/StatsView.hpp"
#include "imgui.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif
#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

namespace XenosAI::UI {

using namespace App;
using App::AppContext;
using App::AppState;
using App::Signal;
using App::SignalAction;

namespace {

std::string fmt2(const char* f, ...) {
    char buf[768];
    va_list args;
    va_start(args, f);
    const int n = std::vsnprintf(buf, sizeof(buf), f, args);
    va_end(args);
    if (n <= 0) return {};
    if (static_cast<size_t>(n) < sizeof(buf)) return std::string(buf, static_cast<size_t>(n));
    return std::string(buf, sizeof(buf) - 1);
}

std::string fmtDuration(double secs) {
    if (!(secs > 0.0)) return "0s";
    const long long s = static_cast<long long>(std::floor(secs));
    if (s >= 3600) return fmt2("%lldh %lldm", s / 3600, (s % 3600) / 60);
    if (s >= 60) return fmt2("%lldm %llds", s / 60, s % 60);
    return fmt2("%llds", s);
}

std::string formatPrice(double v) {
    char raw[64];
    std::snprintf(raw, sizeof(raw), "%.2f", v);
    std::string s(raw);
    const size_t dot = s.find('.');
    std::string intPart = (dot == std::string::npos) ? s : s.substr(0, dot);
    std::string frac = (dot == std::string::npos) ? std::string() : s.substr(dot);
    bool neg = false;
    if (!intPart.empty() && intPart[0] == '-') {
        neg = true;
        intPart.erase(intPart.begin());
    }
    std::string withCommas;
    int count = 0;
    for (auto it = intPart.rbegin(); it != intPart.rend(); ++it) {
        if (count > 0 && count % 3 == 0) withCommas.push_back(',');
        withCommas.push_back(*it);
        ++count;
    }
    std::reverse(withCommas.begin(), withCommas.end());
    return (neg ? "-$" : "$") + withCommas + frac;
}

ImVec4 LerpColor(const ImVec4& a, const ImVec4& b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

void DrawTextAt(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const std::string& text) {
    if (!text.empty()) dl->AddText(font, size, pos, col, text.c_str());
}

float TextWidth(ImFont* font, float size, const std::string& text) {
    if (!font) return ImGui::CalcTextSize(text.c_str()).x;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

bool PillButton(const char* id, ImVec2 pos, ImVec2 size, const std::string& label,
                const ImVec4& bg, const ImVec4& fg, const ImVec4& border,
                ImFont* font, float fontSize, float rounding = 15.0f) {
    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 bgUse = hovered ? ImVec4(std::min(1.0f, bg.x * 1.12f + 0.03f),
                                          std::min(1.0f, bg.y * 1.12f + 0.03f),
                                          std::min(1.0f, bg.z * 1.12f + 0.03f), bg.w) : bg;
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(bgUse), rounding);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(border), rounding, 0, 1.0f);
    const float tw = TextWidth(font, fontSize, label);
    const float maxTextW = size.x - 14.0f;
    const std::string shown = (tw > maxTextW && label.size() > 4) ? label.substr(0, static_cast<size_t>(maxTextW / (fontSize * 0.62f))) : label;
    const float sw = TextWidth(font, fontSize, shown);
    DrawTextAt(dl, font, fontSize,
               ImVec2(pos.x + (size.x - sw) * 0.5f, pos.y + (size.y - fontSize) * 0.5f - 1.0f),
               ToU32(fg), shown);
    return clicked;
}

} // namespace

void DrawBrandLogo(ImDrawList* drawList, ImVec2 topLeft, float size, ImTextureID texture) {
    if (!drawList) return;
    const ImVec2 bottomRight(topLeft.x + size, topLeft.y + size);
    if (texture) {
        drawList->AddImage(texture, topLeft, bottomRight);
        return;
    }
    const float radius = size * 0.22f;
    drawList->AddRectFilled(topLeft, bottomRight, IM_COL32(0x6F, 0x28, 0xAF, 255), radius);
    drawList->AddRectFilledMultiColor(ImVec2(topLeft.x, topLeft.y + size * 0.35f), bottomRight,
                                      IM_COL32(0x7B, 0x2C, 0xBF, 90), IM_COL32(0x7B, 0x2C, 0xBF, 90),
                                      IM_COL32(0x9D, 0x4E, 0xDD, 220), IM_COL32(0x9D, 0x4E, 0xDD, 220));
    const float pad = size * 0.24f;
    const float w = size * 0.145f;
    const ImVec2 a(topLeft.x + pad, topLeft.y + pad);
    const ImVec2 b(bottomRight.x - pad, bottomRight.y - pad);
    const ImVec2 c(bottomRight.x - pad, topLeft.y + pad);
    const ImVec2 d(topLeft.x + pad, bottomRight.y - pad);
    drawList->AddLine(a, b, IM_COL32(255, 255, 255, 255), w * 1.38f);
    drawList->AddLine(c, d, IM_COL32(255, 255, 255, 255), w * 1.38f);
    drawList->AddLine(a, b, IM_COL32(0xFF, 0x2E, 0x55, 255), w);
    drawList->AddLine(c, d, IM_COL32(0xFF, 0x2E, 0x55, 255), w);
}

MainWindow::MainWindow(AppContext* ctx) : ctx_(ctx) {
    if (ctx_) {
        chart_ = std::make_unique<ChartView>(ctx_);
        coach_ = std::make_unique<CoachPanel>(ctx_);
        stats_ = std::make_unique<StatsView>(ctx_);
        wizard_ = std::make_unique<SetupWizard>(ctx_);
    }
    tabIndicator_.stiffness = 230.0f; tabIndicator_.damping = 27.0f; tabIndicator_.snapTo(0.0f);
    contentFade_.stiffness = 190.0f; contentFade_.damping = 25.0f; contentFade_.snapTo(1.0f);
    autoTradeAnim_.stiffness = 220.0f; autoTradeAnim_.damping = 26.0f; autoTradeAnim_.snapTo(0.0f);
    smartModeAnim_.stiffness = 220.0f; smartModeAnim_.damping = 26.0f; smartModeAnim_.snapTo(1.0f);
    emergencyAnim_.stiffness = 220.0f; emergencyAnim_.damping = 24.0f; emergencyAnim_.snapTo(0.0f);
    toastAnim_.stiffness = 200.0f; toastAnim_.damping = 24.0f; toastAnim_.snapTo(0.0f);
    bannerColor_ = SpringColor(HexColor(0xF59E0B));
    bannerBorderColor_ = SpringColor(WithAlpha(HexColor(0xF59E0B), 0.55f));
}

MainWindow::~MainWindow() = default;

void MainWindow::setHwnd(HWND hwnd) {
    hwnd_ = hwnd;
    dwmInitialized_ = false;
    if (hwnd_ && ctx_ && ctx_->theme) {
        applyDwmTheme(ctx_->state ? ctx_->state->darkMode.load(std::memory_order_acquire) : true);
    }
}

void MainWindow::init() {
    if (chart_) chart_->init();
    if (ctx_ && ctx_->state && ctx_->theme) {
        const bool configured = ctx_->state->configured.load(std::memory_order_acquire);
        activeTab_ = configured ? 0 : 2;
        tabIndicator_.snapTo(static_cast<float>(activeTab_));
        if (ctx_->config.onboardingComplete && !configured) activeTab_ = 2;
        tabIndicator_.snapTo(static_cast<float>(activeTab_));
        pendingTab_ = -1;
        contentFade_.snapTo(1.0f);
        applyDwmTheme(ctx_->state->darkMode.load(std::memory_order_acquire));
    }
    refreshSnapshots(true);
}

void MainWindow::requestTab(int tab) {
    tab = std::clamp(tab, 0, 2);
    if (tab == activeTab_) return;
    pendingTab_ = tab;
}

void MainWindow::switchTab(int tab) {
    tab = std::clamp(tab, 0, 2);
    if (tab == activeTab_) {
        pendingTab_ = -1;
        return;
    }
    activeTab_ = tab;
    pendingTab_ = -1;
    contentFade_.snapTo(0.15f);
    contentFade_.setTarget(1.0f);
}

void MainWindow::refreshSnapshots(bool force) {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    const int64_t now = App::nowMs();
    if (!force && now - lastSnapshotMs_ < 140) return;

    Signal sig;
    App::BalanceSnapshot bal;
    App::WalkForwardReport wf;
    std::array<App::WsStatus, App::kFeedCount> ws{};
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        sig = st.currentSignal;
        bal = st.balance;
        wf = st.walkForward;
        ws = st.wsStatus;
    }
    signalSnap_ = std::move(sig);
    balanceSnap_ = bal;
    wfSnap_ = wf;
    wsSnap_ = ws;
    spotSnap_ = st.spot.load(std::memory_order_acquire);
    avgSnap_ = st.rolling60Avg.load(std::memory_order_acquire);
    latencySnap_ = st.latencyMs.load(std::memory_order_acquire);
    lastSpotUpdateMs_ = st.lastUpdateMs.load(std::memory_order_acquire);
    hasSpotSnap_ = st.hasSpot.load(std::memory_order_acquire);
    configuredSnap_ = st.configured.load(std::memory_order_acquire);
    connectedSnap_ = st.connected.load(std::memory_order_acquire);
    autoTradeSnap_ = st.autoTradeEnabled.load(std::memory_order_acquire);
    smartModeSnap_ = st.smartModeEnabled.load(std::memory_order_acquire);
    emergencySnap_ = st.emergencyStopActive.load(std::memory_order_acquire);
    lastDataRevision_ = st.dataRevision.load(std::memory_order_acquire);
    lastSnapshotMs_ = now;
}

void MainWindow::applyDwmTheme(bool dark) {
    if (!hwnd_) return;
    const BOOL darkMode = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
    const DWORD corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    if (ctx_ && ctx_->theme) {
        const ThemePalette& p = ctx_->theme->palette();
        const COLORREF border = RGB(static_cast<int>(p.border.x * 255.0f), static_cast<int>(p.border.y * 255.0f),
                                    static_cast<int>(p.border.z * 255.0f));
        DwmSetWindowAttribute(hwnd_, DWMWA_BORDER_COLOR, &border, sizeof(border));
    }
    dwmDarkApplied_ = dark;
    dwmInitialized_ = true;
}

void MainWindow::update(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;

    const int64_t now = App::nowMs();
    if (now - lastAnimationPollMs_ >= 1000) {
        ctx_->animationsEnabled = Icon::animationsEnabled();
        lastAnimationPollMs_ = now;
    }
    const bool anims = ctx_->animationsEnabled;

    if (pendingTab_ >= 0) switchTab(pendingTab_);
    refreshSnapshots(false);

    const bool darkTarget = ctx_->state->darkMode.load(std::memory_order_acquire);
    if (ctx_->theme->isDarkTarget() != darkTarget) {
        ctx_->theme->setDark(darkTarget, false);
    } else if (dwmInitialized_ && dwmDarkApplied_ != darkTarget) {
        applyDwmTheme(darkTarget);
    }
    ctx_->theme->update(dt, anims);
    if (!dwmInitialized_) applyDwmTheme(darkTarget);

    // Banner tone / spring colors
    BannerTone tone = BannerTone::Wait;
    if (!configuredSnap_) tone = BannerTone::Setup;
    else if (!connectedSnap_) tone = BannerTone::Offline;
    else {
        switch (signalSnap_.action) {
            case SignalAction::BuyYes:
            case SignalAction::BuyNo:
            case SignalAction::HoldLock:
            case SignalAction::ExitProfit:
                tone = BannerTone::Bull;
                break;
            case SignalAction::BailoutSell:
                tone = BannerTone::Danger;
                break;
            default:
                tone = BannerTone::Wait;
                break;
        }
    }
    bannerTone_ = tone;
    const ThemePalette& pal = ctx_->theme->palette();
    ImVec4 toneColor = pal.cautionAmber;
    if (tone == BannerTone::Bull) toneColor = pal.buyGreen;
    else if (tone == BannerTone::Danger || tone == BannerTone::Offline) toneColor = pal.accentRed;
    bannerColor_.setTarget(toneColor);
    bannerBorderColor_.setTarget(WithAlpha(toneColor, 0.58f));
    bannerColor_.update(dt, anims);
    bannerBorderColor_.update(dt, anims);

    tabIndicator_.setTarget(static_cast<float>(activeTab_));
    tabIndicator_.update(dt, anims);
    contentFade_.setTarget(1.0f);
    contentFade_.update(dt, anims);
    autoTradeAnim_.setTarget(autoTradeSnap_ ? 1.0f : 0.0f);
    autoTradeAnim_.update(dt, anims);
    smartModeAnim_.setTarget(smartModeSnap_ ? 1.0f : 0.0f);
    smartModeAnim_.update(dt, anims);
    emergencyAnim_.setTarget(emergencySnap_ ? 1.0f : 0.0f);
    emergencyAnim_.update(dt, anims);

    // Toast / notice
    if (now - lastToastReadMs_ >= 250) {
        lastToastReadMs_ = now;
        std::string msg, level;
        if (ctx_->state->getNotice(msg, level)) {
            noticeText_ = msg;
            noticeLevel_ = level;
            noticeUntil_ = now + 3500;
        } else if (!noticeText_.empty() && now > noticeUntil_) {
            noticeText_.clear();
        }
    }
    toastAnim_.setTarget(noticeText_.empty() ? 0.0f : 1.0f);
    toastAnim_.update(dt, anims);
}

void MainWindow::draw(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    AppState& st = *ctx_->state;
    const ThemePalette& p = ctx_->theme->palette();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->Pos);
    ImGui::SetNextWindowSize(vp->Size);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, p.windowBg);
    const ImGuiWindowFlags rootFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                       ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_NoScrollbar |
                                       ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("##XenosAI_Root", nullptr, rootFlags);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 rootPos = ImGui::GetWindowPos();
    const ImVec2 rootSize = ImGui::GetWindowSize();
    dl->AddRectFilled(rootPos, ImVec2(rootPos.x + rootSize.x, rootPos.y + rootSize.y), ToU32(p.windowBg));

    const float margin = 14.0f;
    const ImVec2 barPos(rootPos.x + margin, rootPos.y + 10.0f);
    const ImVec2 barSize(rootSize.x - margin * 2.0f, 60.0f);

    // Top bar card
    dl->AddRectFilled(barPos, ImVec2(barPos.x + barSize.x, barPos.y + barSize.y), ToU32(p.cardBg), 16.0f);
    dl->AddRect(barPos, ImVec2(barPos.x + barSize.x, barPos.y + barSize.y), ToU32(p.border), 16.0f, 0, 1.0f);

    // Brand logo + title
    DrawBrandLogo(dl, ImVec2(barPos.x + 14.0f, barPos.y + 10.0f), 40.0f, (ImTextureID)(intptr_t)ctx_->logoTextureSrv);
    DrawTextAt(dl, ctx_->boldFont, 22.0f, ImVec2(barPos.x + 64.0f, barPos.y + 7.0f), ToU32(p.textPrimary), "XenosAI");
    DrawTextAt(dl, ctx_->uiFont, 12.0f, ImVec2(barPos.x + 64.0f, barPos.y + 34.0f), ToU32(p.textMuted),
               "Live Kalshi Coach  |  Guarded Auto-Trade");

    // Connection badge beside the title
    const std::string connBadge = connectedSnap_ ? "LIVE" : (configuredSnap_ ? "OFFLINE" : "SETUP");
    const ImVec4 connCol = connectedSnap_ ? p.buyGreen : (configuredSnap_ ? p.cautionAmber : p.accentRed);
    const float cbW = TextWidth(ctx_->monoBoldFont, 10.5f, connBadge) + 16.0f;
    const ImVec2 cbPos(barPos.x + 64.0f + TextWidth(ctx_->boldFont, 22.0f, "XenosAI") + 12.0f, barPos.y + 9.0f);
    dl->AddRectFilled(cbPos, ImVec2(cbPos.x + cbW, cbPos.y + 21.0f), ToU32(WithAlpha(connCol, 0.20f)), 7.0f);
    dl->AddRect(cbPos, ImVec2(cbPos.x + cbW, cbPos.y + 21.0f), ToU32(WithAlpha(connCol, 0.80f)), 7.0f);
    DrawTextAt(dl, ctx_->monoBoldFont, 10.5f, ImVec2(cbPos.x + 8.0f, cbPos.y + 4.0f), ToU32(connCol), connBadge);

    // Right-side controls, laid out right-to-left.
    const float gap = 8.0f;
    const float ctrlY = barPos.y + 15.0f;
    const float ctrlH = 30.0f;
    float right = barPos.x + barSize.x - 12.0f;
    const float emerW = 196.0f;
    const float xEmer = right - emerW; right = xEmer - gap;
    const float themeW = 102.0f;
    const float xTheme = right - themeW; right = xTheme - gap;
    const float smartW = 132.0f;
    const float xSmart = right - smartW; right = xSmart - gap;
    const float autoW = 140.0f;
    const float xAuto = right - autoW; right = xAuto - gap;

    // Spot chip fills the space between title and controls.
    const float spotX = barPos.x + 64.0f + 248.0f;
    const float spotW = std::min(430.0f, xAuto - 12.0f - spotX);
    if (spotW > 150.0f) {
        const ImVec2 sp(spotX, barPos.y + 13.0f);
        const ImVec2 ss(spotW, 34.0f);
        const bool spotFreshNow = hasSpotSnap_ && lastSpotUpdateMs_ > 0 && (App::nowMs() - lastSpotUpdateMs_ <= 2500);
        const ImVec4 spotCol = spotFreshNow ? p.primaryPurple : (hasSpotSnap_ ? p.cautionAmber : p.textMuted);
        dl->AddRectFilled(sp, ImVec2(sp.x + ss.x, sp.y + ss.y), ToU32(p.elevatedBg), 11.0f);
        dl->AddRect(sp, ImVec2(sp.x + ss.x, sp.y + ss.y), ToU32(p.border), 11.0f);
        if (hasSpotSnap_) {
            const std::string spotTxt = "BTC/USD  " + formatPrice(spotSnap_);
            DrawTextAt(dl, ctx_->monoBoldFont, 14.0f, ImVec2(sp.x + 12.0f, sp.y + 8.0f), ToU32(spotCol), spotTxt);
            const double age = lastSpotUpdateMs_ > 0 ? static_cast<double>(App::nowMs() - lastSpotUpdateMs_) : 0.0;
            const std::string meta = spotFreshNow ? fmt2("LIVE  |  %llu ms", static_cast<unsigned long long>(static_cast<long long>(age)))
                                                  : fmt2("STALE  |  %llu ms", static_cast<unsigned long long>(static_cast<long long>(age)));
            const float mw = TextWidth(ctx_->monoFont, 11.0f, meta);
            if (spotW > 320.0f) {
                DrawTextAt(dl, ctx_->monoFont, 11.0f, ImVec2(sp.x + ss.x - mw - 12.0f, sp.y + 11.0f),
                           ToU32(spotFreshNow ? p.textMuted : p.cautionAmber), meta);
            }
        } else {
            DrawTextAt(dl, ctx_->boldFont, 12.5f, ImVec2(sp.x + 12.0f, sp.y + 9.0f), ToU32(p.textMuted),
                       "SPOT FEED RECONNECTING...");
        }
    }

    // AUTO-TRADE pill
    {
        const float t = autoTradeAnim_.value;
        const ImVec4 bg = LerpColor(p.elevatedBg, WithAlpha(p.accentRed, 0.78f), t);
        const ImVec4 border = LerpColor(p.border, p.accentRed, t);
        const ImVec4 fg = LerpColor(p.textMuted, ImVec4(1, 1, 1, 1), t);
        const std::string label = autoTradeSnap_ ? "AUTO-TRADE: ON" : "AUTO-TRADE: OFF";
        if (PillButton("##topAutoTrade", ImVec2(xAuto, ctrlY), ImVec2(autoW, ctrlH), label, bg, fg, border, ctx_->boldFont, 12.5f)) {
            std::string err;
            const bool want = !st.autoTradeEnabled.load(std::memory_order_acquire);
            ctx_->guard && ctx_->guard->setAutoTrade(want, &err);
            refreshSnapshots(true);
        }
    }
    // SMART MODE pill
    {
        const float t = smartModeAnim_.value;
        const ImVec4 bg = LerpColor(p.elevatedBg, WithAlpha(p.primaryPurple, 0.74f), t);
        const ImVec4 border = LerpColor(p.border, p.primaryPurple, 0.35f + 0.65f * t);
        const ImVec4 fg = LerpColor(p.textMuted, p.textPrimary, t);
        const std::string label = smartModeSnap_ ? "SMART MODE: ON" : "SMART MODE: OFF";
        if (PillButton("##topSmartMode", ImVec2(xSmart, ctrlY), ImVec2(smartW, ctrlH), label, bg, fg, border, ctx_->boldFont, 12.5f)) {
            const bool newVal = !st.smartModeEnabled.load(std::memory_order_acquire);
            st.smartModeEnabled.store(newVal, std::memory_order_release);
            ctx_->config.smartMode = newVal;
            st.addLog("INFO", newVal ? "Smart Mode ON: all-market scanner active." : "Smart Mode OFF: all-market scanner paused.");
            st.setNotice(newVal ? "Smart Mode ON — scanning all open Kalshi markets." : "Smart Mode OFF.",
                         newVal ? "INFO" : "WARN", 4000);
            if (ctx_->vault && !ctx_->config.apiKeyId.empty()) {
                std::string err;
                ctx_->vault->save(ctx_->config, &err);
            }
            refreshSnapshots(true);
        }
    }
    // DARK / LIGHT toggle
    {
        const bool dark = st.darkMode.load(std::memory_order_acquire);
        const std::string label = dark ? "LIGHT MODE" : "DARK MODE";
        if (PillButton("##topTheme", ImVec2(xTheme, ctrlY), ImVec2(themeW, ctrlH), label, p.elevatedBg, p.textPrimary, p.border, ctx_->boldFont, 12.5f)) {
            const bool newDark = !dark;
            st.darkMode.store(newDark, std::memory_order_release);
            ctx_->config.darkMode = newDark;
            ctx_->theme->setDark(newDark, false);
            applyDwmTheme(newDark);
            if (ctx_->vault && !ctx_->config.apiKeyId.empty()) {
                std::string err;
                ctx_->vault->save(ctx_->config, &err);
            }
            refreshSnapshots(true);
        }
    }
    // EMERGENCY STOP / CANCEL ALL
    {
        const float t = emergencyAnim_.value;
        const ImVec4 bg = WithAlpha(p.accentRed, 0.78f + 0.16f * t);
        if (PillButton("##topEmergency", ImVec2(xEmer, ctrlY), ImVec2(emerW, ctrlH), "EMERGENCY STOP / CANCEL ALL",
                       bg, ImVec4(1, 1, 1, 1), p.accentRed, ctx_->boldFont, 11.5f)) {
            if (ctx_->guard) ctx_->guard->triggerEmergencyStop();
            refreshSnapshots(true);
        }
    }

    // Tabs row
    const float tabsY = barPos.y + barSize.y + 7.0f;
    const float tabH = 32.0f;
    static const char* kTabLabels[3] = { "Terminal", "Stats", "Setup" };
    float tabX = rootPos.x + margin + 4.0f;
    const float tabW = 104.0f;
    const float tabGap = 7.0f;
    const float animTab = tabIndicator_.value;
    for (int i = 0; i < 3; ++i) {
        tabX_[i] = tabX;
        tabW_[i] = tabW;
        ImGui::SetCursorScreenPos(ImVec2(tabX, tabsY));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##topTab", ImVec2(tabW, tabH))) {
            requestTab(i);
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        const float weight = std::clamp(1.0f - std::fabs(animTab - static_cast<float>(i)), 0.0f, 1.0f);
        const ImVec4 bg = WithAlpha(p.primaryPurple, 0.06f + 0.24f * weight + (hovered ? 0.06f : 0.0f));
        dl->AddRectFilled(ImVec2(tabX, tabsY), ImVec2(tabX + tabW, tabsY + tabH), ToU32(bg), 10.0f);
        if (weight > 0.02f) {
            dl->AddRectFilled(ImVec2(tabX + 22.0f, tabsY + tabH - 3.0f), ImVec2(tabX + tabW - 22.0f, tabsY + tabH),
                              ToU32(WithAlpha(p.primaryPurple, 0.90f * weight)), 1.5f);
        }
        const std::string lab = kTabLabels[i];
        const float lw = TextWidth(ctx_->boldFont, 15.0f, lab);
        DrawTextAt(dl, ctx_->boldFont, 15.0f, ImVec2(tabX + (tabW - lw) * 0.5f, tabsY + 7.0f),
                   ToU32(LerpColor(p.textMuted, p.textPrimary, weight)), lab);
        tabX += tabW + tabGap;
    }

    // Right-side tab-row account summary
    {
        std::string summary;
        ImVec4 sCol = p.textMuted;
        if (!configuredSnap_) {
            summary = "Not Connected — Complete Setup";
            sCol = p.accentRed;
        } else if (!connectedSnap_) {
            summary = "Kalshi Offline";
            sCol = p.cautionAmber;
        } else if (balanceSnap_.valid) {
            const double tradeable = ctx_->guard ? ctx_->guard->tradeableCashUsd() : 0.0;
            summary = fmt2("Cash %s  |  Tradeable %s  |  Floor %s", formatPrice(balanceSnap_.availableCashUSD).c_str(),
                           formatPrice(tradeable).c_str(), formatPrice(ctx_->guard ? ctx_->guard->protectedFloorUsd() : 5.0).c_str());
            sCol = p.textPrimary;
        } else {
            summary = "Syncing live balance...";
            sCol = p.textMuted;
        }
        const float sw = TextWidth(ctx_->monoFont, 12.5f, summary);
        const float sx = std::max(tabX + 10.0f, rootPos.x + rootSize.x - margin - sw - 6.0f);
        DrawTextAt(dl, ctx_->monoFont, 12.5f, ImVec2(sx, tabsY + 10.0f), ToU32(sCol), summary);
    }

    // Traffic Light banner
    const ImVec2 banPos(rootPos.x + margin, tabsY + tabH + 8.0f);
    const ImVec2 banSize(rootSize.x - margin * 2.0f, 58.0f);
    {
        const ImVec4 bcol = bannerColor_.value();
        const ImVec4 bborder = bannerBorderColor_.value();
        dl->AddRectFilled(banPos, ImVec2(banPos.x + banSize.x, banPos.y + banSize.y), ToU32(WithAlpha(bcol, 0.15f)), 13.0f);
        dl->AddRect(banPos, ImVec2(banPos.x + banSize.x, banPos.y + banSize.y), ToU32(bborder), 13.0f, 0, 1.2f);
        const float lightY = banPos.y + banSize.y * 0.5f;
        const ImVec4 redC = p.accentRed;
        const ImVec4 amberC = p.cautionAmber;
        const ImVec4 greenC = p.buyGreen;
        const bool activeRed = (bannerTone_ == BannerTone::Danger || bannerTone_ == BannerTone::Offline);
        const bool activeAmber = (bannerTone_ == BannerTone::Wait || bannerTone_ == BannerTone::Setup);
        const bool activeGreen = (bannerTone_ == BannerTone::Bull);
        const ImVec4 lights[3] = { redC, amberC, greenC };
        const bool actives[3] = { activeRed, activeAmber, activeGreen };
        for (int i = 0; i < 3; ++i) {
            const ImVec2 c(banPos.x + 28.0f + static_cast<float>(i) * 22.0f, lightY);
            if (actives[i]) {
                dl->AddCircleFilled(c, 11.0f, ToU32(WithAlpha(lights[i], 0.20f)));
                dl->AddCircleFilled(c, 7.0f, ToU32(lights[i]));
                dl->AddCircle(c, 7.0f, ToU32(WithAlpha(ImVec4(1, 1, 1, 1), 0.55f)), 0, 1.2f);
            } else {
                dl->AddCircleFilled(c, 6.0f, ToU32(WithAlpha(lights[i], 0.18f)));
                dl->AddCircle(c, 6.0f, ToU32(WithAlpha(p.border, 0.85f)), 0, 1.0f);
            }
        }

        std::string headline;
        std::string subline;
        if (!configuredSnap_) {
            headline = "Not Connected — Complete Setup";
            subline = "Open Setup to add Kalshi API credentials. There is no practice mode, demo order, or simulated balance.";
        } else if (!connectedSnap_) {
            headline = "Kalshi Live Connection Offline";
            subline = "No orders can be sent. Re-run the live connection test in Setup; public spot feeds reconnect automatically.";
        } else {
            headline = signalSnap_.headline.empty() ? "Waiting for live signal..." : signalSnap_.headline;
            const double secs = signalSnap_.secondsRemaining;
            if (!signalSnap_.ticker.empty()) {
                subline = fmt2("Spot %s  |  60s Avg %s  |  Strike %s  |  %s left", formatPrice(spotSnap_).c_str(),
                               formatPrice(avgSnap_).c_str(), formatPrice(signalSnap_.strike).c_str(),
                               fmtDuration(secs).c_str());
            } else {
                subline = "Pick a live market from Smart Mode Top Picks or the market selector; every number is live-only.";
            }
        }
        DrawTextAt(dl, ctx_->boldFont, 18.0f, ImVec2(banPos.x + 92.0f, banPos.y + 8.0f), ToU32(bcol), headline);
        DrawTextAt(dl, ctx_->uiFont, 13.0f, ImVec2(banPos.x + 92.0f, banPos.y + 33.0f), ToU32(p.textMuted), subline);
    }

    const float contentY = banPos.y + banSize.y + 10.0f;
    const float contentW = rootSize.x - margin * 2.0f;
    const float contentH = std::max(120.0f, rootPos.y + rootSize.y - contentY - margin);
    const float contentX = rootPos.x + margin;

    // Fade content on tab transitions
    const float fade = std::clamp(contentFade_.value, 0.0f, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.40f + 0.60f * fade);

    if (activeTab_ == 0) {
        // Terminal: responsive 3-zone layout (chart + coach + embedded Smart Picks drawer)
        const float gap = 12.0f;
        if (contentW >= 1060.0f) {
            const float rightW = std::clamp(contentW * 0.285f, 368.0f, 420.0f);
            const float leftW = contentW - rightW - gap;

            ImGui::SetCursorScreenPos(ImVec2(contentX, contentY));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, p.cardBg);
            ImGui::PushStyleColor(ImGuiCol_Border, p.border);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
            ImGui::BeginChild("##chartZone", ImVec2(leftW, contentH), ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (chart_) chart_->draw(dt);
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);

            ImGui::SetCursorScreenPos(ImVec2(contentX + leftW + gap, contentY));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::BeginChild("##coachZone", ImVec2(rightW, contentH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            if (coach_) coach_->draw(dt);
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else {
            const float chartH = std::max(260.0f, contentH * 0.55f);
            ImGui::SetCursorScreenPos(ImVec2(contentX, contentY));
            ImGui::PushStyleColor(ImGuiCol_ChildBg, p.cardBg);
            ImGui::PushStyleColor(ImGuiCol_Border, p.border);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
            ImGui::BeginChild("##chartZone", ImVec2(contentW, chartH), ImGuiChildFlags_Borders,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (chart_) chart_->draw(dt);
            ImGui::EndChild();
            ImGui::PopStyleVar(3);
            ImGui::PopStyleColor(2);

            const float coachY = contentY + chartH + 8.0f;
            const float coachH = std::max(180.0f, contentY + contentH - coachY);
            ImGui::SetCursorScreenPos(ImVec2(contentX, coachY));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::BeginChild("##coachZone", ImVec2(contentW, coachH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
            if (coach_) coach_->draw(dt);
            ImGui::EndChild();
            ImGui::PopStyleVar();
        }
    } else if (activeTab_ == 1) {
        ImGui::SetCursorScreenPos(ImVec2(contentX, contentY));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##statsZone", ImVec2(contentW, contentH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        if (stats_) stats_->draw(dt);
        ImGui::EndChild();
        ImGui::PopStyleVar();
    } else {
        ImGui::SetCursorScreenPos(ImVec2(contentX, contentY));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::BeginChild("##setupZone", ImVec2(contentW, contentH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
        if (wizard_) wizard_->draw(dt);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        if (wizard_ && wizard_->consumeGoToTerminal()) {
            requestTab(0);
        }
    }

    ImGui::PopStyleVar(); // content fade alpha

    // Toast overlay
    const float toastA = std::clamp(toastAnim_.value, 0.0f, 1.0f);
    if (toastA > 0.02f && !noticeText_.empty()) {
        ImDrawList* fg = ImGui::GetForegroundDrawList();
        const float ts = 14.0f;
        const float tw = TextWidth(ctx_->boldFont, ts, noticeText_);
        const float bw = std::min(rootSize.x - 60.0f, tw + 48.0f);
        const ImVec2 tp(rootPos.x + (rootSize.x - bw) * 0.5f, rootPos.y + rootSize.y - 58.0f - (1.0f - toastA) * 14.0f);
        ImVec4 tc = p.buyGreen;
        const std::string lvl = noticeLevel_;
        if (lvl == "ERROR") tc = p.accentRed;
        else if (lvl == "WARN") tc = p.cautionAmber;
        fg->AddRectFilled(tp, ImVec2(tp.x + bw, tp.y + 38.0f), ToU32(WithAlpha(p.cardBg, 0.96f * toastA)), 12.0f);
        fg->AddRect(tp, ImVec2(tp.x + bw, tp.y + 38.0f), ToU32(WithAlpha(tc, 0.85f * toastA)), 12.0f, 0, 1.5f);
        const std::string shown = (tw > bw - 40.0f) ? noticeText_.substr(0, static_cast<size_t>((bw - 44.0f) / (ts * 0.55f))) + "..." : noticeText_;
        const float sw = TextWidth(ctx_->boldFont, ts, shown);
        DrawTextAt(fg, ctx_->boldFont, ts, ImVec2(tp.x + (bw - sw) * 0.5f, tp.y + 10.0f), ToU32(WithAlpha(tc, toastA)), shown);
    }

    ImGui::End();
}

} // namespace XenosAI::UI
