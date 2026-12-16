#include "ui/SetupWizard.hpp"

#include "app/IconAndShortcut.hpp"
#include "engine/OrderGuard.hpp"
#include "net/KalshiClient.hpp"
#include "security/DpapiVault.hpp"
#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace XenosAI::UI {

using namespace App;
using App::AppContext;
using App::BalanceSnapshot;
using App::FeeCache;

void DrawBrandLogo(ImDrawList* drawList, ImVec2 topLeft, float size, ImTextureID texture);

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

void DrawTextAt(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const std::string& text) {
    if (!text.empty()) dl->AddText(font, size, pos, col, text.c_str());
}

float TextWidth(ImFont* font, float size, const std::string& text) {
    if (!font) return ImGui::CalcTextSize(text.c_str()).x;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

void PrimaryButtonStyle(const ThemePalette& p) {
    ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(p.primaryPurple, 0.84f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.primaryPurple);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, WithAlpha(p.primaryPurple, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
}

void SuccessButtonStyle(const ThemePalette& p) {
    ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(p.buyGreen, 0.78f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, p.buyGreen);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, WithAlpha(p.buyGreen, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, p.windowBg);
}

} // namespace

SetupWizard::SetupWizard(AppContext* ctx) : ctx_(ctx) {
    stepAnim_.stiffness = 220.0f;
    stepAnim_.damping = 26.0f;
    stepAnim_.snapTo(0.0f);
    contentFade_.stiffness = 180.0f;
    contentFade_.damping = 24.0f;
    contentFade_.snapTo(1.0f);

    if (ctx_) {
        std::snprintf(apiKeyBuf_.data(), apiKeyBuf_.size(), "%s", ctx_->config.apiKeyId.c_str());
        std::snprintf(pemBuf_.data(), pemBuf_.size(), "%s", ctx_->config.privateKeyPem.c_str());
        const std::string base = ctx_->config.baseUrl.empty() ? std::string("https://external-api.kalshi.com/trade-api/v2") : ctx_->config.baseUrl;
        std::snprintf(baseUrlBuf_.data(), baseUrlBuf_.size(), "%s", base.c_str());
        floorInput_ = static_cast<float>(std::max(kProtectedFloorDefaultUSD, ctx_->config.protectedFloorUsd));
        smartMode_ = ctx_->config.smartMode;
    }
}

bool SetupWizard::consumeGoToTerminal() {
    const bool b = goToTerminal_;
    goToTerminal_ = false;
    return b;
}

void SetupWizard::applyBuffersToConfig() {
    if (!ctx_) return;
    ctx_->config.apiKeyId = apiKeyBuf_.data();
    ctx_->config.privateKeyPem = pemBuf_.data();
    std::string base = baseUrlBuf_.data();
    while (!base.empty() && (base.back() == ' ' || base.back() == '\t' || base.back() == '\r' || base.back() == '\n')) base.pop_back();
    if (base.empty()) base = "https://external-api.kalshi.com/trade-api/v2";
    ctx_->config.baseUrl = base;
    ctx_->config.protectedFloorUsd = std::max(kProtectedFloorDefaultUSD, static_cast<double>(floorInput_));
    ctx_->config.smartMode = smartMode_;
    if (ctx_->state) ctx_->config.darkMode = ctx_->state->darkMode.load(std::memory_order_acquire);
}

bool SetupWizard::saveCurrentConfig(std::string* error) {
    if (!ctx_ || !ctx_->vault) {
        if (error) *error = "DPAPI vault service unavailable.";
        return false;
    }
    applyBuffersToConfig();
    std::string err;
    if (!ctx_->vault->save(ctx_->config, &err)) {
        if (error) *error = err;
        return false;
    }
    if (ctx_->state) {
        ctx_->state->protectedFloorUsd.store(std::max(kProtectedFloorDefaultUSD, ctx_->config.protectedFloorUsd), std::memory_order_release);
        ctx_->state->smartModeEnabled.store(ctx_->config.smartMode, std::memory_order_release);
    }
    return true;
}

void SetupWizard::drawHeader(const ThemePalette& p) {
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + 58.0f), ToU32(WithAlpha(p.cardBg, 0.70f)), 12.0f);
    dl->AddRect(pos, ImVec2(pos.x + w, pos.y + 58.0f), ToU32(p.border), 12.0f);
    DrawBrandLogo(dl, ImVec2(pos.x + 14.0f, pos.y + 8.0f), 42.0f, (ImTextureID)(intptr_t)ctx_->logoTextureSrv);

    DrawTextAt(dl, ctx_->boldFont, 22.0f, ImVec2(pos.x + 68.0f, pos.y + 8.0f), ToU32(p.textPrimary), "XenosAI Setup");
    DrawTextAt(dl, ctx_->uiFont, 13.0f, ImVec2(pos.x + 68.0f, pos.y + 34.0f), ToU32(p.textMuted),
               "Live-only Kalshi onboarding  |  encrypted local vault  |  zero simulated balances");

    const bool configured = ctx_->state && ctx_->state->configured.load(std::memory_order_acquire);
    const bool connected = ctx_->state && ctx_->state->connected.load(std::memory_order_acquire);
    const std::string badge = connected ? "LIVE CONNECTED" : (configured ? "OFFLINE — RETRY" : "SETUP REQUIRED");
    const ImVec4 badgeCol = connected ? p.buyGreen : (configured ? p.cautionAmber : p.accentRed);
    const float bw = TextWidth(ctx_->monoBoldFont, 12.0f, badge) + 22.0f;
    const ImVec2 bp(pos.x + w - bw - 14.0f, pos.y + 18.0f);
    dl->AddRectFilled(bp, ImVec2(bp.x + bw, bp.y + 24.0f), ToU32(WithAlpha(badgeCol, 0.20f)), 8.0f);
    dl->AddRect(bp, ImVec2(bp.x + bw, bp.y + 24.0f), ToU32(WithAlpha(badgeCol, 0.78f)), 8.0f);
    DrawTextAt(dl, ctx_->monoBoldFont, 12.0f, ImVec2(bp.x + 11.0f, bp.y + 5.0f), ToU32(badgeCol), badge);
    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + 66.0f));
}

void SetupWizard::drawStepper(const ThemePalette& p, float dt) {
    const bool anims = ctx_->animationsEnabled;
    stepAnim_.setTarget(static_cast<float>(step_));
    stepAnim_.update(dt, anims);

    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = 76.0f;
    const float colW = w / 4.0f;
    const float cy = start.y + 21.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    static const char* labels[4] = { "1. Desktop Shortcut", "2. Kalshi Keys", "3. Guardrails", "4. Walkthrough" };
    float centers[4];
    for (int i = 0; i < 4; ++i) centers[i] = start.x + colW * (static_cast<float>(i) + 0.5f);

    // Connector line and animated progress
    dl->AddLine(ImVec2(centers[0], cy), ImVec2(centers[3], cy), ToU32(p.border), 3.0f);
    const int idx = std::clamp(static_cast<int>(std::floor(stepAnim_.value)), 0, 2);
    const float frac = std::clamp(stepAnim_.value - static_cast<float>(idx), 0.0f, 1.0f);
    const float progressX = centers[idx] + (centers[idx + 1] - centers[idx]) * frac;
    dl->AddLine(ImVec2(centers[0], cy), ImVec2(progressX, cy), ToU32(p.primaryPurple), 3.0f);

    for (int i = 0; i < 4; ++i) {
        ImGui::SetCursorScreenPos(ImVec2(start.x + colW * static_cast<float>(i), start.y));
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##stepHit", ImVec2(colW, h))) {
            if (step_ != i) {
                step_ = i;
                contentFade_.snapTo(0.15f);
            }
        }
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();

        const bool done = i < step_;
        const bool active = i == step_;
        const float r = active ? 15.0f : 14.0f;
        const ImVec4 fill = active ? p.primaryPurple : (done ? WithAlpha(p.primaryPurple, 0.72f) : (hovered ? p.elevatedBg : p.elevatedBg));
        const ImVec4 ring = active ? p.textPrimary : (done ? p.primaryPurple : (hovered ? p.primaryPurple : p.border));
        dl->AddCircleFilled(ImVec2(centers[i], cy), r, ToU32(fill));
        dl->AddCircle(ImVec2(centers[i], cy), r + (active ? 1.0f : 0.0f), ToU32(WithAlpha(ring, active ? 0.9f : 0.8f)), 0, active ? 2.2f : 1.5f);
        const std::string num = done ? std::string("OK") : std::to_string(i + 1);
        const float nw = TextWidth(ctx_->monoBoldFont, done ? 11.0f : 14.0f, num);
        DrawTextAt(dl, ctx_->monoBoldFont, done ? 11.0f : 14.0f,
                   ImVec2(centers[i] - nw * 0.5f, cy - (done ? 6.0f : 8.0f)),
                   ToU32(active || done ? p.textPrimary : p.textMuted), num);

        const std::string lab = labels[i];
        const float lw = TextWidth(ctx_->boldFont, 13.0f, lab);
        DrawTextAt(dl, ctx_->boldFont, 13.0f, ImVec2(centers[i] - lw * 0.5f, start.y + 44.0f),
                   ToU32(active ? p.textPrimary : p.textMuted), lab);
    }
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + 82.0f));
}

void SetupWizard::drawStepShortcut(const ThemePalette& p) {
    ImGui::PushFont(ctx_->boldFont);
    ImGui::TextUnformatted("Create Your Desktop Shortcut");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("One click creates XenosAI.lnk on your Windows Desktop using the native COM IShellLinkW interface and IPersistFile. The shortcut points at this executable, uses the embedded multi-resolution XenosAI icon (16, 32, 48, 64, 128, and 256 px generated with GDI+), and starts in the application folder.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    // Large logo preview
    const ImVec2 previewPos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    DrawBrandLogo(dl, previewPos, 78.0f, (ImTextureID)(intptr_t)ctx_->logoTextureSrv);
    ImGui::SetCursorScreenPos(ImVec2(previewPos.x + 96.0f, previewPos.y + 10.0f));
    DrawTextAt(dl, ctx_->boldFont, 16.0f, ImVec2(previewPos.x + 96.0f, previewPos.y + 8.0f), ToU32(p.textPrimary), "XenosAI");
    DrawTextAt(dl, ctx_->uiFont, 13.0f, ImVec2(previewPos.x + 96.0f, previewPos.y + 30.0f), ToU32(p.textMuted), "Live Kalshi coach, quant charts, and guarded execution.");
    DrawTextAt(dl, ctx_->monoFont, 12.0f, ImVec2(previewPos.x + 96.0f, previewPos.y + 50.0f), ToU32(p.textMuted),
               "Red #FF2E55 X  |  Purple #7B2CBF to #9D4EDD rounded tile");
    ImGui::SetCursorScreenPos(ImVec2(previewPos.x, previewPos.y + 90.0f));

    PrimaryButtonStyle(p);
    if (ImGui::Button("CREATE DESKTOP SHORTCUT##createShortcut", ImVec2(300.0f, 38.0f))) {
        std::wstring outPath;
        std::string err;
        shortcutCreated_ = Icon::createDesktopShortcut(&outPath, &err);
        lastShortcutMs_ = App::nowMs();
        if (shortcutCreated_) {
            shortcutMessage_ = "Desktop shortcut created: XenosAI.lnk";
            if (ctx_->state) {
                ctx_->state->addLog("INFO", "Desktop shortcut XenosAI.lnk created.");
                ctx_->state->setNotice("Desktop shortcut XenosAI.lnk created.", "INFO");
            }
        } else {
            shortcutMessage_ = "Shortcut failed: " + (err.empty() ? std::string("unknown COM error") : err);
            if (ctx_->state) ctx_->state->addLog("WARN", shortcutMessage_);
        }
        ImGui::PopStyleColor(4);
    } else {
        ImGui::PopStyleColor(4);
    }

    if (!shortcutMessage_.empty() && App::nowMs() - lastShortcutMs_ < 15000) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, shortcutCreated_ ? p.buyGreen : p.accentRed);
        ImGui::TextWrapped("%s", shortcutMessage_.c_str());
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("You can skip this step and create the shortcut later; it is never required for trading or charting.");
    ImGui::PopStyleColor();
}

void SetupWizard::drawStepKeys(const ThemePalette& p) {
    ImGui::PushFont(ctx_->boldFont);
    ImGui::TextUnformatted("Connect Kalshi Live API (DPAPI Encrypted)");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("XenosAI is live-only. There is no practice mode, demo mode, preset cash, or mock order. Before credentials are verified, the terminal displays \"Not Connected — Complete Setup\" instead of balances or P&L. Your API Key ID and private-key PEM are encrypted with Windows CryptProtectData (DPAPI) and saved only in %LOCALAPPDATA%\\XenosAI\\config.vault.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("Kalshi API Key ID");
    ImGui::PopStyleColor();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##apiKeyId", apiKeyBuf_.data(), apiKeyBuf_.size());

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("Private Key PEM (Ed25519 or RSA-PSS)");
    ImGui::PopStyleColor();
    ImGui::Checkbox("Show private key##showPem", &showPem_);
    ImGui::InputTextMultiline("##privateKeyPem", pemBuf_.data(), pemBuf_.size(), ImVec2(-1.0f, 128.0f),
                              showPem_ ? ImGuiInputTextFlags_None : ImGuiInputTextFlags_Password);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("Kalshi Trade API v2 Base URL");
    ImGui::PopStyleColor();
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##baseUrl", baseUrlBuf_.data(), baseUrlBuf_.size());
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Primary: https://external-api.kalshi.com/trade-api/v2  |  automatic fallback: https://api.elections.kalshi.com/trade-api/v2");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    const bool configured = ctx_->state && ctx_->state->configured.load(std::memory_order_acquire);
    const bool connected = ctx_->state && ctx_->state->connected.load(std::memory_order_acquire);
    auto doTest = [&]() {
        if (!ctx_ || !ctx_->kalshi || !ctx_->state) return;
        applyBuffersToConfig();
        if (ctx_->config.apiKeyId.empty() || ctx_->config.privateKeyPem.empty()) {
            testOk_ = false;
            testMessage_ = "Enter both a Kalshi API Key ID and a private-key PEM before testing.";
            lastTestMs_ = App::nowMs();
            return;
        }
        std::string err;
        testOk_ = false;
        testMessage_.clear();
        if (!ctx_->kalshi->configure(ctx_->config.apiKeyId, ctx_->config.privateKeyPem, ctx_->config.baseUrl, &err)) {
            testMessage_ = "Configuration failed: " + err;
            lastTestMs_ = App::nowMs();
            ctx_->state->addLog("ERROR", "Kalshi configuration failed: " + err);
            return;
        }
        BalanceSnapshot bal;
        if (!ctx_->kalshi->testConnection(bal, &err)) {
            testMessage_ = "Live connection test failed: " + (err.empty() ? std::string("unknown error") : err);
            lastTestMs_ = App::nowMs();
            if (err.find("401") != std::string::npos || err.find("403") != std::string::npos) {
                ctx_->state->configured.store(false, std::memory_order_release);
                ctx_->state->connected.store(false, std::memory_order_release);
            }
            return;
        }
        FeeCache fees;
        {
            std::lock_guard<std::mutex> lk(ctx_->state->dataMutex);
            fees = ctx_->state->fees;
        }
        testOk_ = true;
        testMessage_ = fmt2("Connected. Live available cash $%.2f. Fee tier: %s (taker multiplier %.2fx).",
                            bal.availableCashUSD, fees.accountTier.c_str(),
                            fees.accountTakerMultiplier > 0.0 ? fees.accountTakerMultiplier : 1.0);
        lastTestMs_ = App::nowMs();
        std::string saveErr;
        if (saveCurrentConfig(&saveErr)) {
            saveOk_ = true;
            saveMessage_ = "Encrypted configuration saved.";
            lastSaveMs_ = lastTestMs_;
        } else {
            saveOk_ = false;
            saveMessage_ = "Connected, but vault save failed: " + saveErr;
            lastSaveMs_ = lastTestMs_;
        }
    };

    // SAVE ENCRYPTED
    if (ImGui::Button("SAVE ENCRYPTED##saveVault", ImVec2(178.0f, 36.0f))) {
        std::string err;
        saveOk_ = saveCurrentConfig(&err);
        lastSaveMs_ = App::nowMs();
        saveMessage_ = saveOk_ ? std::string("Encrypted configuration saved to the DPAPI vault.") : ("Vault save failed: " + err);
        if (ctx_->state) ctx_->state->addLog(saveOk_ ? "INFO" : "ERROR", saveMessage_);
    }
    ImGui::SameLine();
    PrimaryButtonStyle(p);
    if (ImGui::Button("TEST LIVE CONNECTION & FEE TIER##testKalshi", ImVec2(300.0f, 36.0f))) {
        doTest();
    }
    ImGui::PopStyleColor(4);

    if (!testMessage_.empty()) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, testOk_ ? p.buyGreen : p.accentRed);
        ImGui::TextWrapped("%s", testMessage_.c_str());
        ImGui::PopStyleColor();
    }
    if (ctx_->state && (configured || connected)) {
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted(fmt2("Current session: configured=%s, live connected=%s.", configured ? "yes" : "no", connected ? "yes" : "no").c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Signing: timestamp_ms + UPPER(method) + path_without_query, signed locally with OpenSSL (Ed25519 or RSA-PSS SHA-256, salt length = digest length). The private key never leaves this machine except inside the HTTPS Authorization header signature.");
    ImGui::PopStyleColor();
}

void SetupWizard::drawStepGuardrails(const ThemePalette& p) {
    ImGui::PushFont(ctx_->boldFont);
    ImGui::TextUnformatted("Smart Mode, Auto-Trade & $5.00 Cash Floor");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Guardrails apply to both Manual Coach actions and Guarded Auto-Trade. The protected floor can be raised, but it can never be disabled or set below $5.00.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    ImGui::PushFont(ctx_->boldFont);
    ImGui::TextUnformatted("Protected Cash Floor (USD)");
    ImGui::PopFont();
    ImGui::SetNextItemWidth(190.0f);
    if (ImGui::InputFloat("##floorInput", &floorInput_, 1.0f, 5.0f, "%.2f")) {
        if (floorInput_ < 5.0f) floorInput_ = 5.0f;
    }
    if (floorInput_ < 5.0f) floorInput_ = 5.0f;
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("Hard minimum $5.00");
    ImGui::PopStyleColor();

    ImGui::Spacing();
    ImGui::Checkbox("SMART MODE — scan all Kalshi categories and rank opportunities by net post-fee round-trip EV, spread tightness, top-of-book depth, favorite-longshot bias, and time-to-settlement velocity.", &smartMode_);

    bool autoPreview = false;
    ImGui::BeginDisabled(true);
    ImGui::Checkbox("AUTO-TRADE — always starts OFF on every launch; arm it explicitly in the Terminal top bar.", &autoPreview);
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Tradeable_Cash = max(0.00, Live_Available_Cash - Protected_Floor_USD - Open_Resting_Order_Cost). Every POST /portfolio/orders buy is hard-blocked when Live_Available_Cash <= Protected_Floor_USD or when Order_Cost + Worst_Case_Fees would leave cash below the floor. Even when cash is at or below $5.00, Auto-Sell / Profit-Lock / Bailout Stop-Loss on already-open positions remains active; sells are never blocked by the cash floor.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    if (ctx_->guard && ctx_->state) {
        const double tradeable = ctx_->guard->tradeableCashUsd();
        const double floor = std::max(kProtectedFloorDefaultUSD, static_cast<double>(floorInput_));
        ImGui::PushFont(ctx_->monoFont);
        ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
        ImGui::TextUnformatted(fmt2("Current floor setting: $%.2f  |  Live tradeable cash: $%.2f", floor, tradeable).c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    ImGui::Spacing();
    PrimaryButtonStyle(p);
    if (ImGui::Button("SAVE GUARDRAILS##saveGuardrails", ImVec2(230.0f, 36.0f))) {
        applyBuffersToConfig();
        std::string err;
        saveOk_ = saveCurrentConfig(&err);
        lastSaveMs_ = App::nowMs();
        saveMessage_ = saveOk_ ? std::string("Guardrails saved: Smart Mode and protected cash floor updated.")
                               : ("Guardrail save failed: " + err);
        if (ctx_->state) ctx_->state->addLog(saveOk_ ? "INFO" : "ERROR", saveMessage_);
        if (ctx_->state) ctx_->state->setNotice(saveMessage_, saveOk_ ? "INFO" : "ERROR");
    }
    ImGui::PopStyleColor(4);

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Auto-Trade also requires a fresh live balance above the floor before it can arm, defaults to resting maker-limit orders inside top-of-book spreads, uses a fresh UUIDv4 client_order_id on every POST, and auto-cancels unfilled entries on timeout, thin book, stale quote, or price invalidation.");
    ImGui::PopStyleColor();
}

void SetupWizard::drawStepWalkthrough(const ThemePalette& p) {
    ImGui::PushFont(ctx_->boldFont);
    ImGui::TextUnformatted("Interactive Workflow Walkthrough");
    ImGui::PopFont();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("Tick each workflow checkpoint you have reviewed, or jump straight into the Terminal. You can reopen Setup at any time to rotate keys or adjust guardrails.");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    int doneCount = 0;
    for (bool b : walkthrough_) if (b) ++doneCount;
    const float progress = static_cast<float>(doneCount) / static_cast<float>(walkthrough_.size());
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, p.primaryPurple);
    ImGui::ProgressBar(progress, ImVec2(-1.0f, 10.0f), "");
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted(fmt2("%d of 6 workflow checkpoints reviewed", doneCount).c_str());
    ImGui::PopStyleColor();
    ImGui::Spacing();

    static const char* titles[6] = {
        "Traffic Light Banner + Signal Card",
        "Fast 1m-7D Chart & Overlays",
        "Copy Limit Order with Floor Guard",
        "Strategy A / Strategy B Lock-In",
        "Smart Mode Top Picks",
        "Guarded Auto-Trade + Emergency Stop"
    };
    static const char* descs[6] = {
        "Green means a confirmed edge or lock-in, amber means wait/not locked, and red means bailout, offline, or an active kill switch. The Signal Card always shows fair value, net edge after fees, expiry countdown, and three plain-English bullets.",
        "Drag to pan and scroll to zoom with inertial motion; switch 1m, 5m, 15m, 1h, 4h, 1d, and 7D instantly. Toggle the Kalshi Target line, live Spot, rolling 60s Settlement Average, EMA(9/21), Bollinger Bands(20,2), RSI(14), MACD, 15m/1h/4h S/R zones, auto trendlines, and Prior Day High/Low. Use 10x Replay to step through history.",
        "Copy Limit Order optimizes a resting maker price (+1c/+2c penny jump inside the spread), requires a fresh two-sided book, spread <= 3c, adequate depth, and clears the hard $5.00 cash floor including worst-case round-trip fees. Every order uses a fresh UUIDv4 client_order_id.",
        "Strategy A needs spot at least $22 past strike, >= 0.02% 5-minute move in the trade direction, 32c-80c price, <= 3c spread, depth, 1h/4h S/R clearance, and a 3-window cooldown after any loss. Strategy B activates only in the final 120s-20s with $1.00/sec cushion and 60s-average confirmation, and fires an urgent bailout sell if cushion breaks below $1.00/sec.",
        "Smart Mode scans open Kalshi markets across every category with rate-limit pacing and TTL caching, ranking by net post-fee EV, spread, depth, favorite-longshot bias, and time-to-settlement velocity. In Manual Coach it powers the Top Picks drawer; in Auto-Trade it supplies the top-ranked candidates.",
        "Auto-Trade is OFF by default on every launch and can only arm when live cash is verified above the floor. The red EMERGENCY STOP / CANCEL ALL button forces Auto-Trade OFF immediately and cancels every resting order. Sells, profit-locks, and bailouts remain active even if cash falls below $5.00."
    };

    for (int i = 0; i < 6; ++i) {
        ImGui::PushID(i);
        if (ImGui::Checkbox(titles[i], &walkthrough_[static_cast<size_t>(i)])) {
            // no-op: the checkbox state itself is the interactive checklist
        }
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted(fmt2("#%d", i + 1).c_str());
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextWrapped("%s", descs[i]);
        ImGui::PopStyleColor();
        ImGui::Spacing();
        ImGui::PopID();
    }

    PrimaryButtonStyle(p);
    if (ImGui::Button("GO TO TERMINAL##goTerminal", ImVec2(230.0f, 38.0f))) {
        applyBuffersToConfig();
        ctx_->config.onboardingComplete = true;
        std::string err;
        if (!saveCurrentConfig(&err)) {
            saveOk_ = false;
            saveMessage_ = "Could not save onboarding state: " + err;
            lastSaveMs_ = App::nowMs();
        } else {
            saveOk_ = true;
            saveMessage_ = "Onboarding complete. Opening Terminal.";
            lastSaveMs_ = App::nowMs();
        }
        goToTerminal_ = true;
        if (ctx_->state) ctx_->state->addLog("INFO", "Setup wizard completed; opening Terminal.");
    }
    ImGui::PopStyleColor(4);
}

void SetupWizard::draw(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    const ThemePalette& p = ctx_->theme->palette();
    const bool anims = ctx_->animationsEnabled;

    contentFade_.setTarget(1.0f);
    const float fade = std::clamp(contentFade_.update(dt, anims), 0.0f, 1.0f);

    drawHeader(p);
    drawStepper(p, dt);

    const float availY = ImGui::GetContentRegionAvail().y;
    const float footerH = 52.0f;
    const float bodyH = std::max(200.0f, availY - footerH);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.cardBg);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 16.0f));
    if (ImGui::BeginChild("##wizardBody", ImVec2(0.0f, bodyH), ImGuiChildFlags_Borders, ImGuiWindowFlags_None)) {
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.35f + 0.65f * fade);
        switch (step_) {
            case 0: drawStepShortcut(p); break;
            case 1: drawStepKeys(p); break;
            case 2: drawStepGuardrails(p); break;
            default: drawStepWalkthrough(p); break;
        }
        if (!saveMessage_.empty() && App::nowMs() - lastSaveMs_ < 12000) {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, saveOk_ ? p.buyGreen : p.accentRed);
            ImGui::TextWrapped("%s", saveMessage_.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopStyleVar();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);

    ImGui::Spacing();
    ImGui::BeginDisabled(step_ == 0);
    if (ImGui::Button("< Back##wizardBack", ImVec2(112.0f, 36.0f))) {
        step_ = std::max(0, step_ - 1);
        contentFade_.snapTo(0.15f);
    }
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - 170.0f);
    if (step_ < 3) {
        PrimaryButtonStyle(p);
        if (ImGui::Button("Next >##wizardNext", ImVec2(150.0f, 36.0f))) {
            step_ = std::min(3, step_ + 1);
            contentFade_.snapTo(0.15f);
        }
        ImGui::PopStyleColor(4);
    } else {
        SuccessButtonStyle(p);
        if (ImGui::Button("FINISH##wizardFinish", ImVec2(150.0f, 36.0f))) {
            applyBuffersToConfig();
            ctx_->config.onboardingComplete = true;
            std::string err;
            saveOk_ = saveCurrentConfig(&err);
            lastSaveMs_ = App::nowMs();
            saveMessage_ = saveOk_ ? std::string("Setup complete. Opening Terminal.") : ("Save failed: " + err);
            goToTerminal_ = true;
            if (ctx_->state) ctx_->state->addLog("INFO", "Setup wizard finished; opening Terminal.");
        }
        ImGui::PopStyleColor(4);
    }
}

} // namespace XenosAI::UI
