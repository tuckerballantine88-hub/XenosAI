#include "ui/CoachPanel.hpp"

#include "engine/OrderGuard.hpp"
#include "net/KalshiClient.hpp"
#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace XenosAI::UI {

using namespace App;
using App::AppContext;
using App::MarketQuote;
using App::OrderBook;
using App::OrderResult;
using App::ScanPick;

namespace {

void DrawTextAt(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const std::string& text) {
    if (!text.empty()) dl->AddText(font, size, pos, col, text.c_str());
}

float TextWidth(ImFont* font, float size, const std::string& text) {
    if (!font) return ImGui::CalcTextSize(text.c_str()).x;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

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

std::string truncate(std::string s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    if (maxLen > 3) {
        s.resize(maxLen - 3);
        s += "...";
    } else {
        s.resize(maxLen);
    }
    return s;
}

bool CardBegin(const char* id, float height, const ThemePalette& p, ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.cardBg);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    return ImGui::BeginChild(id, ImVec2(0.0f, height), ImGuiChildFlags_Borders, flags);
}

void CardEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

ImVec4 ActionColor(SignalAction action, const ThemePalette& p, bool connected) {
    switch (action) {
        case SignalAction::BuyYes:
        case SignalAction::BuyNo:
        case SignalAction::HoldLock:
        case SignalAction::ExitProfit:
            return p.buyGreen;
        case SignalAction::BailoutSell:
            return p.accentRed;
        default:
            return connected ? p.cautionAmber : p.textMuted;
    }
}

void SectionHeader(const ThemePalette& p, const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

} // namespace

CoachPanel::CoachPanel(AppContext* ctx) : ctx_(ctx) {
    markets_.reserve(2000);
    picks_.reserve(32);
    positions_.reserve(64);
    picksAnim_.stiffness = 240.0f;
    picksAnim_.damping = 28.0f;
    picksAnim_.snapTo(1.0f);
    gaugeAnim_.stiffness = 160.0f;
    gaugeAnim_.damping = 22.0f;
    gaugeAnim_.snapTo(0.0f);
    gaugeColor_ = SpringColor(ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
}

void CoachPanel::refreshSnapshot() {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    const int64_t now = App::nowMs();
    const uint64_t rev = st.dataRevision.load(std::memory_order_acquire);
    if (now - lastCopyMs_ < 180 && rev == lastRevision_) return;
    lastRevision_ = rev;
    lastCopyMs_ = now;

    Signal sig;
    BalanceSnapshot bal;
    std::vector<ScanPick> picks;
    std::vector<MarketQuote> markets;
    std::vector<Position> positions;
    FeeCache fees;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        sig = st.currentSignal;
        bal = st.balance;
        picks.assign(st.scanPicks.begin(), st.scanPicks.end());
        markets.assign(st.markets.begin(), st.markets.end());
        positions.assign(st.positions.begin(), st.positions.end());
        fees = st.fees;
    }
    signal_ = std::move(sig);
    balance_ = bal;
    picks_.assign(picks.begin(), picks.end());
    markets_.assign(markets.begin(), markets.end());
    positions_.assign(positions.begin(), positions.end());
    fees_ = fees;

    hasSelected_ = st.getSelectedMarket(selected_);
    hasBook_ = hasSelected_ && ctx_->kalshi && !selected_.ticker.empty() &&
               ctx_->kalshi->getCachedOrderbook(selected_.ticker, 5000, book_);

    if (!hasSelected_) {
        if (signal_.ticker.empty()) {
            if (!st.configured.load(std::memory_order_acquire)) {
                signal_.headline = "Not Connected — Complete Setup";
                signal_.bullets[0] = "Open Setup to save your Kalshi API key and private-key PEM in the DPAPI vault.";
                signal_.bullets[1] = "Live-only mode: there is no practice balance, demo order, or simulated P&L.";
                signal_.bullets[2] = "After the live connection test passes, select a market from Smart Mode Top Picks.";
            }
        }
    } else if (signal_.ticker != selected_.ticker) {
        signal_ = Signal{};
        signal_.tsMs = now;
        signal_.ticker = selected_.ticker;
        signal_.title = selected_.title;
        signal_.strike = selected_.strike;
        signal_.expiryMs = selected_.closeTimeMs;
        signal_.connected = st.connected.load(std::memory_order_acquire);
        signal_.headline = "Evaluating Live Signal...";
        signal_.bullets[0] = "Quant engine is computing N(d2) digital fair value from live spot and realized volatility.";
        signal_.bullets[1] = "Strategy A momentum and Strategy B $1/sec cushion gates are being checked.";
        signal_.bullets[2] = "No stale signal is shown for a newly selected market.";
    }
}

void CoachPanel::selectMarket(const MarketQuote& m) {
    if (!ctx_ || !ctx_->state) return;
    ctx_->state->selectMarket(m);
    selected_ = m;
    hasSelected_ = true;
    hasBook_ = ctx_->kalshi && ctx_->kalshi->getCachedOrderbook(m.ticker, 5000, book_);
    lastCopyMs_ = 0;
    refreshSnapshot();
}

void CoachPanel::drawSignalCard(const ThemePalette& p) {
    if (!CardBegin("##coachSignalCard", 250.0f, p)) { CardEnd(); return; }
    const bool connected = ctx_->state && ctx_->state->connected.load(std::memory_order_acquire);

    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("LIVE SIGNAL CARD");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    const char* statusText = !ctx_->state->configured.load() ? "SETUP" : (connected ? "LIVE" : "OFFLINE");
    const ImVec4 statusCol = !ctx_->state->configured.load() ? p.cautionAmber : (connected ? p.buyGreen : p.accentRed);
    const float sw = TextWidth(ctx_->boldFont, 12.0f, statusText);
    ImGui::SetCursorPosX(ImGui::GetWindowWidth() - sw - 22.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, statusCol);
    ImGui::TextUnformatted(statusText);
    ImGui::PopStyleColor();

    // Market selector
    std::string preview = hasSelected_ ? (truncate(selected_.ticker, 28) + "  " + truncate(selected_.title, 30))
                                       : std::string("Select live market...");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##coachMarketCombo", preview.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (markets_.empty()) {
            ImGui::Selectable("No live markets loaded", false, ImGuiSelectableFlags_Disabled);
        } else {
            size_t shown = 0;
            bool chosen = false;
            for (size_t i = 0; i < markets_.size() && shown < 400; ++i) {
                const MarketQuote& m = markets_[i];
                if (m.ticker.empty()) continue;
                ++shown;
                const std::string label = m.ticker + "  |  " + truncate(m.title, 42);
                const bool sel = hasSelected_ && m.ticker == selected_.ticker;
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(label.c_str(), sel)) {
                    MarketQuote copy = m;
                    chosen = true;
                    ImGui::CloseCurrentPopup();
                    ImGui::PopID();
                    selectMarket(copy);
                    break;
                }
                ImGui::PopID();
            }
            (void)chosen;
        }
        ImGui::EndCombo();
    }

    // Action badge
    const ImVec4 ac = ActionColor(signal_.action, p, connected);
    const ImVec2 bpos = ImGui::GetCursorScreenPos();
    const float bw = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(bpos, ImVec2(bpos.x + bw, bpos.y + 42.0f), ToU32(WithAlpha(ac, 0.20f)), 10.0f);
    dl->AddRect(bpos, ImVec2(bpos.x + bw, bpos.y + 42.0f), ToU32(WithAlpha(ac, 0.80f)), 10.0f, 0, 1.2f);
    DrawTextAt(dl, ctx_->boldFont, 20.0f, ImVec2(bpos.x + 12.0f, bpos.y + 7.0f), ToU32(ac), signalActionLabel(signal_.action));
    if (signal_.strategy != StrategyKind::None) {
        const std::string st = strategyLabel(signal_.strategy);
        const float stw = TextWidth(ctx_->monoFont, 11.5f, st);
        DrawTextAt(dl, ctx_->monoFont, 11.5f, ImVec2(bpos.x + bw - stw - 10.0f, bpos.y + 14.0f), ToU32(p.textMuted), st);
    }
    ImGui::Dummy(ImVec2(bw, 44.0f));

    if (hasSelected_) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
        ImGui::TextWrapped("%s", truncate(selected_.title, 64).c_str());
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted(truncate(selected_.ticker, 42).c_str());
        ImGui::PopStyleColor();
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted("No live market selected");
        ImGui::PopStyleColor();
    }

    if (ImGui::BeginTable("##signalStats", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings)) {
        ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 112.0f);
        ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
        auto row = [&](const char* key, const std::string& val, const ImVec4& valCol) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextUnformatted(key);
            ImGui::PopStyleColor();
            ImGui::TableSetColumnIndex(1);
            ImGui::PushFont(ctx_->monoFont);
            ImGui::PushStyleColor(ImGuiCol_Text, valCol);
            ImGui::TextUnformatted(val.c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
        };
        row("Fair YES / NO", fmt2("%.1fc / %.1fc", signal_.fairYes * 100.0, signal_.fairNo * 100.0), p.textPrimary);
        row("Net edge", fmt2("%+.1fc after %.1fc fees", signal_.netEdgeCents, signal_.roundTripFeeCents),
            signal_.netEdgeCents > 0.0 ? p.buyGreen : p.textMuted);
        row("Entry / Spread", fmt2("%.1fc / %.1fc", signal_.entryPriceCents, signal_.spreadCents), p.textPrimary);
        row("Expires / Cushion", fmt2("%s / $%.2f/s", fmtDuration(signal_.secondsRemaining).c_str(), signal_.cushionPerSecond), p.textPrimary);
        ImGui::EndTable();
    }
    CardEnd();
}

void CoachPanel::drawGuide(const ThemePalette& p) {
    if (!CardBegin("##coachGuideCard", 176.0f, p)) { CardEnd(); return; }
    SectionHeader(p, "3-BULLET PLAIN-ENGLISH GUIDE");
    ImGui::Spacing();
    for (int i = 0; i < 3; ++i) {
        const std::string& text = signal_.bullets[static_cast<size_t>(i)];
        ImGui::PushStyleColor(ImGuiCol_Text, i == 0 ? p.textPrimary : p.textPrimary);
        ImGui::TextWrapped("- %s", text.c_str());
        ImGui::PopStyleColor();
        if (i < 2) ImGui::Spacing();
    }
    CardEnd();
}

void CoachPanel::drawSettlementGauge(const ThemePalette& p, float dt) {
    if (!CardBegin("##coachGaugeCard", 170.0f, p)) { CardEnd(); return; }
    SectionHeader(p, "60s SETTLEMENT LOCK-IN GAUGE");

    const bool anims = ctx_->animationsEnabled;
    const double cushion = signal_.cushionPerSecond;
    const float targetGauge = static_cast<float>(std::clamp(cushion / 3.0, 0.0, 1.0));
    gaugeAnim_.setTarget(targetGauge);
    gaugeAnim_.update(dt, anims);

    ImVec4 targetCol = p.cautionAmber;
    if (signal_.action == SignalAction::BailoutSell) targetCol = p.accentRed;
    else if (signal_.action == SignalAction::BuyYes || signal_.action == SignalAction::BuyNo ||
             signal_.action == SignalAction::HoldLock || signal_.action == SignalAction::ExitProfit) targetCol = p.buyGreen;
    else if (cushion >= 1.0) targetCol = p.buyGreen;
    else if (cushion > 0.0) targetCol = p.cautionAmber;
    gaugeColor_.setTarget(targetCol);
    const ImVec4 gcol = gaugeColor_.update(dt, anims);

    ImGui::PushFont(ctx_->monoBoldFont);
    ImGui::PushStyleColor(ImGuiCol_Text, gcol);
    ImGui::TextUnformatted(fmt2("$%.2f / sec", cushion).c_str());
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("lock-in floor $1.00/sec");
    ImGui::PopStyleColor();

    const ImVec2 gpos = ImGui::GetCursorScreenPos();
    const float gw = ImGui::GetContentRegionAvail().x;
    const float gh = 15.0f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(gpos, ImVec2(gpos.x + gw, gpos.y + gh), ToU32(p.elevatedBg), 7.5f);
    const float fillW = std::max(0.0f, std::min(gw, gw * gaugeAnim_.value));
    if (fillW > 1.0f) {
        dl->AddRectFilled(gpos, ImVec2(gpos.x + fillW, gpos.y + gh), ToU32(WithAlpha(gcol, 0.88f)), 7.5f);
    }
    const float floorX = gpos.x + gw * (1.0f / 3.0f);
    dl->AddLine(ImVec2(floorX, gpos.y - 2.0f), ImVec2(floorX, gpos.y + gh + 2.0f), ToU32(WithAlpha(p.textPrimary, 0.8f)), 1.5f);
    dl->AddRect(gpos, ImVec2(gpos.x + gw, gpos.y + gh), ToU32(p.border), 7.5f);
    ImGui::Dummy(ImVec2(gw, gh + 6.0f));

    const double secs = signal_.secondsRemaining;
    const bool inWindow = secs <= 120.0 && secs >= 20.0;
    std::string status;
    ImVec4 statusCol = p.textMuted;
    if (signal_.action == SignalAction::BailoutSell) {
        status = "BAILOUT: cushion broke below $1.00/sec";
        statusCol = p.accentRed;
    } else if (inWindow && cushion >= 1.0 && signal_.connected) {
        status = "LOCKED IN: bailout armed if cushion falls under $1.00/sec";
        statusCol = p.buyGreen;
    } else if (inWindow) {
        status = "NOT LOCKED: waiting for >= $1.00/sec";
        statusCol = p.cautionAmber;
    } else if (secs > 120.0) {
        status = fmt2("Window opens in %s (final 120s-20s).", fmtDuration(secs - 120.0).c_str());
    } else {
        status = "Final 20s: Strategy B window closed; settlement is imminent.";
    }
    ImGui::PushStyleColor(ImGuiCol_Text, statusCol);
    ImGui::TextWrapped("%s", status.c_str());
    ImGui::PopStyleColor();

    const bool avgConfirms = signal_.rolling60Avg > 0.0 && signal_.strike > 0.0 &&
                             ((signal_.spot >= signal_.strike) ? (signal_.rolling60Avg > signal_.strike)
                                                               : (signal_.rolling60Avg < signal_.strike));
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted(fmt2("60s Avg $%.2f vs Strike $%.2f  (%s)", signal_.rolling60Avg, signal_.strike,
                                avgConfirms ? "confirms" : "not confirmed").c_str());
    ImGui::PopStyleColor();
    CardEnd();
}

void CoachPanel::drawOrderControls(const ThemePalette& p) {
    if (!CardBegin("##coachOrderCard", 236.0f, p)) { CardEnd(); return; }
    SectionHeader(p, "COPY LIMIT ORDER & EXIT CONTROLS");

    const bool isBuy = (signal_.action == SignalAction::BuyYes || signal_.action == SignalAction::BuyNo);
    const std::string side = (signal_.action == SignalAction::BuyYes) ? "yes" : ((signal_.action == SignalAction::BuyNo) ? "no" : "");
    const bool bookFresh = hasBook_ && book_.valid && (App::nowMs() - book_.fetchedAtMs <= 3000);
    bool canCopy = isBuy && bookFresh && ctx_->guard != nullptr;

    double suggestedPrice = 0.0;
    double liveSpread = 0.0;
    double liveDepth = 0.0;
    if (isBuy && bookFresh) {
        liveSpread = std::max(0.0, book_.yesAsk - book_.yesBid);
        liveDepth = (side == "yes") ? book_.yesAskSize : book_.noAskSize;
        const double fair = (side == "yes") ? signal_.fairYes : signal_.fairNo;
        suggestedPrice = static_cast<double>(Engine::OrderGuard::optimizeMakerPriceCents(side, book_, fair, true));
        if (liveSpread > 3.0 + 1e-6 || liveDepth < 10.0) canCopy = false;
    }

    // Quantity stepper
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted("Qty");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (ImGui::Button("-##qtyMinus", ImVec2(28.0f, 26.0f))) orderCount_ = std::max(1, orderCount_ - 1);
    ImGui::SameLine();
    ImGui::PushFont(ctx_->monoBoldFont);
    ImGui::TextUnformatted(fmt2("%d", orderCount_).c_str());
    ImGui::PopFont();
    ImGui::SameLine();
    if (ImGui::Button("+##qtyPlus", ImVec2(28.0f, 26.0f))) orderCount_ = std::min(10000, orderCount_ + 1);

    const double mult = fees_.takerMultiplier(selected_.seriesTicker) > 0.0 ? fees_.takerMultiplier(selected_.seriesTicker) : 1.0;
    const double orderCost = suggestedPrice > 0.0 ? (suggestedPrice / 100.0) * static_cast<double>(orderCount_) : 0.0;
    const double worstFees = suggestedPrice > 0.0 ? App::FeeMath::worstCaseBuyFeeUSD(orderCount_, suggestedPrice / 100.0, mult) : 0.0;
    const double tradeable = ctx_->guard ? ctx_->guard->tradeableCashUsd() : 0.0;
    const double floor = ctx_->guard ? ctx_->guard->protectedFloorUsd() : App::kProtectedFloorDefaultUSD;

    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    if (isBuy && bookFresh) {
        ImGui::TextUnformatted(fmt2("Maker limit %.0fc  |  spread %.1fc  |  ask depth %.0f", suggestedPrice, liveSpread, liveDepth).c_str());
    } else {
        ImGui::TextUnformatted(isBuy ? "Waiting for a fresh two-sided orderbook..." : "No active BUY signal to copy.");
    }
    ImGui::TextUnformatted(fmt2("Cost $%.2f + worst fees $%.2f  |  tradeable $%.2f  |  floor $%.2f",
                                orderCost, worstFees, tradeable, floor).c_str());
    ImGui::PopStyleColor();

    if (signal_.hasPosition) {
        ImGui::PushFont(ctx_->monoFont);
        ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
        ImGui::TextUnformatted(fmt2("Open %.0f %s @ %.1fc  |  gain %+.1fc",
                                    signal_.positionContracts, signal_.positionSideSign >= 0 ? "YES" : "NO",
                                    signal_.positionAvgEntryCents, signal_.positionGainCents).c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
    } else {
        ImGui::Dummy(ImVec2(1.0f, 17.0f));
    }

    ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(p.primaryPurple, canCopy ? 0.85f : 0.25f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, WithAlpha(p.primaryPurple, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, p.primaryPurple);
    ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
    ImGui::BeginDisabled(!canCopy);
    if (ImGui::Button("COPY LIMIT ORDER##copyLimit", ImVec2(-1.0f, 32.0f))) {
        OrderResult res;
        const bool ok = ctx_->guard && ctx_->guard->placeManualLimit(signal_, orderCount_, &res);
        lastOrderOk_ = ok;
        lastOrderMsg_ = ok ? ("Limit order placed: " + res.orderId) : (res.error.empty() ? std::string("Order failed.") : res.error);
        lastOrderMs_ = App::nowMs();
    }
    ImGui::EndDisabled();
    ImGui::PopStyleColor(4);

    if (signal_.action == SignalAction::BailoutSell || signal_.action == SignalAction::ExitProfit) {
        const bool bailout = (signal_.action == SignalAction::BailoutSell);
        const ImVec4 btnCol = bailout ? p.accentRed : p.buyGreen;
        ImGui::PushStyleColor(ImGuiCol_Button, WithAlpha(btnCol, 0.80f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, btnCol);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, WithAlpha(btnCol, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        const char* label = bailout ? "BAILOUT SELL NOW##bailoutSell" : "PROFIT-LOCK SELL NOW##profitSell";
        if (ImGui::Button(label, ImVec2(-1.0f, 32.0f))) {
            OrderResult res;
            const bool ok = bailout ? (ctx_->guard && ctx_->guard->placeBailoutSell(selected_.ticker, &res))
                                    : (ctx_->guard && ctx_->guard->placeProfitLockSell(selected_.ticker, &res));
            lastOrderOk_ = ok;
            lastOrderMsg_ = ok ? ("Exit order placed: " + res.orderId) : (res.error.empty() ? std::string("Exit order failed.") : res.error);
            lastOrderMs_ = App::nowMs();
        }
        ImGui::PopStyleColor(4);
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextUnformatted("Exits: strategy B bailout or early profit-lock only.");
        ImGui::PopStyleColor();
    }

    if (!lastOrderMsg_.empty() && App::nowMs() - lastOrderMs_ < 10000) {
        ImGui::PushStyleColor(ImGuiCol_Text, lastOrderOk_ ? p.buyGreen : p.accentRed);
        ImGui::TextWrapped("%s", truncate(lastOrderMsg_, 120).c_str());
        ImGui::PopStyleColor();
    }
    CardEnd();
}

void CoachPanel::drawPicksDrawer(const ThemePalette& p, float dt) {
    const bool anims = ctx_->animationsEnabled;
    picksAnim_.setTarget(picksOpen_ ? 1.0f : 0.0f);
    picksAnim_.update(dt, anims);
    const float drawerH = 46.0f + picksAnim_.value * 304.0f;

    MarketQuote pendingMarket;
    bool hasPendingMarket = false;

    if (!CardBegin("##coachPicksCard", drawerH, p, ImGuiWindowFlags_NoScrollbar)) {
        CardEnd();
        return;
    }
    const ImVec2 headerPos = ImGui::GetCursorScreenPos();
    const float headerW = ImGui::GetContentRegionAvail().x;
    ImGui::SetCursorScreenPos(headerPos);
    if (ImGui::InvisibleButton("##picksHeaderBtn", ImVec2(headerW, 32.0f))) {
        picksOpen_ = !picksOpen_;
    }
    const bool headerHovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 hbg = headerHovered ? WithAlpha(p.primaryPurple, 0.20f) : p.elevatedBg;
    dl->AddRectFilled(headerPos, ImVec2(headerPos.x + headerW, headerPos.y + 32.0f), ToU32(hbg), 8.0f);
    dl->AddRect(headerPos, ImVec2(headerPos.x + headerW, headerPos.y + 32.0f), ToU32(p.border), 8.0f);
    DrawTextAt(dl, ctx_->monoBoldFont, 13.0f, ImVec2(headerPos.x + 9.0f, headerPos.y + 8.0f), ToU32(p.textPrimary),
               std::string(picksOpen_ ? "v  " : ">  ") + "SMART MODE TOP PICKS");
    const std::string countLabel = fmt2("%zu", picks_.size());
    const float clw = TextWidth(ctx_->monoFont, 12.0f, countLabel);
    DrawTextAt(dl, ctx_->monoFont, 12.0f, ImVec2(headerPos.x + headerW - clw - 12.0f, headerPos.y + 9.0f), ToU32(p.textMuted), countLabel);
    ImGui::SetCursorScreenPos(ImVec2(headerPos.x, headerPos.y + 38.0f));

    if (picksAnim_.value > 0.04f) {
        const bool smart = ctx_->state && ctx_->state->smartModeEnabled.load(std::memory_order_acquire);
        if (!smart) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextWrapped("SMART MODE is OFF. Toggle it ON in the top bar to scan every open Kalshi market by net post-fee EV, spread, depth, favorite-longshot bias, and time-to-settlement velocity.");
            ImGui::PopStyleColor();
        } else if (picks_.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextWrapped("Scanning live Kalshi markets with rate-limit pacing and an 8-second orderbook TTL. Picks appear when a positive post-fee edge exists and spot is fresh.");
            ImGui::PopStyleColor();
        } else {
            const float listH = std::max(50.0f, drawerH - 52.0f);
            std::string pendingTicker;
            if (ImGui::BeginChild("##picksList", ImVec2(0.0f, listH), ImGuiChildFlags_None, ImGuiWindowFlags_None)) {
                const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                           ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY |
                                           ImGuiTableFlags_NoSavedSettings;
                if (ImGui::BeginTable("##picksTable", 4, tf)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Market", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableSetupColumn("Side", ImGuiTableColumnFlags_WidthFixed, 44.0f);
                    ImGui::TableSetupColumn("Net", ImGuiTableColumnFlags_WidthFixed, 62.0f);
                    ImGui::TableSetupColumn("Score", ImGuiTableColumnFlags_WidthFixed, 54.0f);
                    ImGui::TableHeadersRow();
                    for (size_t i = 0; i < picks_.size(); ++i) {
                        const ScanPick& pick = picks_[i];
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        const bool selected = hasSelected_ && selected_.ticker == pick.ticker;
                        const std::string mLabel = truncate(pick.ticker, 24);
                        if (ImGui::Selectable(mLabel.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
                            pendingTicker = pick.ticker;
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s\n%s\nExpires in %s\nSpread %.1fc, depth %.0f\nNet edge %+.1fc after %.1fc fees",
                                              pick.title.c_str(), pick.ticker.c_str(),
                                              fmtDuration(pick.secondsToExpiry).c_str(), pick.spreadCents, pick.depth,
                                              pick.netEdgeCents, pick.roundTripFeeCents);
                        }
                        ImGui::TableSetColumnIndex(1);
                        ImGui::PushStyleColor(ImGuiCol_Text, pick.side == "yes" ? p.buyGreen : p.accentRed);
                        ImGui::TextUnformatted(pick.side == "yes" ? "YES" : "NO");
                        ImGui::PopStyleColor();
                        ImGui::TableSetColumnIndex(2);
                        ImGui::PushFont(ctx_->monoFont);
                        ImGui::TextUnformatted(fmt2("%+.1fc", pick.netEdgeCents).c_str());
                        ImGui::PopFont();
                        ImGui::TableSetColumnIndex(3);
                        ImGui::PushFont(ctx_->monoFont);
                        ImGui::TextUnformatted(fmt2("%.1f", pick.score).c_str());
                        ImGui::PopFont();
                    }
                    ImGui::EndTable();
                }
            }
            ImGui::EndChild();

            if (!pendingTicker.empty()) {
                for (const auto& m : markets_) {
                    if (m.ticker == pendingTicker) {
                        pendingMarket = m;
                        hasPendingMarket = true;
                        break;
                    }
                }
            }
        }
    }
    CardEnd();
    if (hasPendingMarket) {
        selectMarket(pendingMarket);
    }
}

void CoachPanel::draw(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    refreshSnapshot();
    const ThemePalette& p = ctx_->theme->palette();

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 8.0f));
    if (ImGui::BeginChild("##coachScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_None)) {
        drawSignalCard(p);
        drawGuide(p);
        drawSettlementGauge(p, dt);
        drawOrderControls(p);
        drawPicksDrawer(p, dt);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

} // namespace XenosAI::UI
