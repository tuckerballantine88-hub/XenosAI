#include "ui/StatsView.hpp"

#include "engine/ChartAnalytics.hpp"
#include "imgui.h"
#include "implot.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace XenosAI::UI {

using namespace App;
using App::AppContext;
using App::Fill;
using App::Position;
using App::Timeframe;
using App::TradeCallout;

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

std::string fmtTime(int64_t ms, bool withDate = false) {
    if (ms <= 0) return "--";
    const time_t t = static_cast<time_t>(ms / 1000);
    std::tm tmv{};
    localtime_s(&tmv, &t);
    char buf[64];
    const char* fmt = withDate ? "%m/%d %H:%M" : "%H:%M:%S";
    const size_t n = std::strftime(buf, sizeof(buf), fmt, &tmv);
    return n > 0 ? std::string(buf, n) : std::string("--");
}

int FormatClockAxis(double value, char* buff, int size, void*) {
    if (!buff || size <= 0) return 0;
    const time_t t = static_cast<time_t>(std::llround(value));
    std::tm tmv{};
    localtime_s(&tmv, &t);
    const size_t n = std::strftime(buff, static_cast<size_t>(size), "%H:%M", &tmv);
    if (n == 0) return std::snprintf(buff, static_cast<size_t>(size), "%.0f", value);
    return static_cast<int>(n);
}

std::string truncate(std::string s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    if (maxLen > 3) { s.resize(maxLen - 3); s += "..."; }
    else s.resize(maxLen);
    return s;
}

float TextWidth(ImFont* font, float size, const std::string& text) {
    if (!font) return ImGui::CalcTextSize(text.c_str()).x;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

bool CardBeginSize(const char* id, ImVec2 size, const ThemePalette& p,
                   ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, p.cardBg);
    ImGui::PushStyleColor(ImGuiCol_Border, p.border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 11.0f));
    return ImGui::BeginChild(id, size, ImGuiChildFlags_Borders, flags);
}

void CardEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

void DrawTextAt(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const std::string& text) {
    if (!text.empty()) dl->AddText(font, size, pos, col, text.c_str());
}

void SectionLabel(const ThemePalette& p, const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

void EmptyMessage(const ThemePalette& p, const std::string& text) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

bool TabPill(const char* id, ImVec2 pos, ImVec2 size, const std::string& label, bool active, float weight,
             const ThemePalette& p, ImFont* font) {
    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 bg = hovered ? WithAlpha(p.primaryPurple, 0.18f + 0.25f * weight) : WithAlpha(p.primaryPurple, 0.06f + 0.28f * weight);
    const ImVec4 border = active ? p.primaryPurple : p.border;
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(bg), 9.0f);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(border), 9.0f);
    const float tw = TextWidth(font, 13.0f, label);
    DrawTextAt(dl, font, 13.0f, ImVec2(pos.x + (size.x - tw) * 0.5f, pos.y + (size.y - 13.0f) * 0.5f - 1.0f),
               ToU32(active ? p.textPrimary : p.textMuted), label);
    return clicked;
}

} // namespace

StatsView::StatsView(AppContext* ctx) : ctx_(ctx) {
    callouts_.reserve(2000);
    fills_.reserve(2000);
    positions_.reserve(128);
    equity_.reserve(5000);
    eqX_.reserve(5000);
    eqY_.reserve(5000);
    eqRealY_.reserve(5000);
    eqUnrealY_.reserve(5000);

    realizedAnim_.stiffness = 90.0f; realizedAnim_.damping = 18.0f;
    unrealizedAnim_.stiffness = 90.0f; unrealizedAnim_.damping = 18.0f;
    equityAnim_.stiffness = 90.0f; equityAnim_.damping = 18.0f;
    accuracyAnim_.stiffness = 140.0f; accuracyAnim_.damping = 22.0f;
    tabAnim_.stiffness = 230.0f; tabAnim_.damping = 26.0f;
    tabAnim_.snapTo(0.0f);
}

void StatsView::refreshSnapshot() {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    const int64_t now = App::nowMs();
    const uint64_t rev = st.dataRevision.load(std::memory_order_acquire);
    if (now - lastCopyMs_ < 220 && rev == lastRevision_) return;
    lastRevision_ = rev;
    lastCopyMs_ = now;

    std::vector<TradeCallout> callouts;
    std::vector<Fill> fills;
    std::vector<Position> positions;
    std::vector<EquityPoint> equity;
    WalkForwardReport wf;
    BalanceSnapshot bal;
    {
        std::lock_guard<std::mutex> lk(st.dataMutex);
        callouts.assign(st.callouts.begin(), st.callouts.end());
        fills.assign(st.fills.begin(), st.fills.end());
        positions.assign(st.positions.begin(), st.positions.end());
        equity.assign(st.equity.begin(), st.equity.end());
        wf = st.walkForward;
        bal = st.balance;
    }
    std::sort(callouts.begin(), callouts.end(), [](const TradeCallout& a, const TradeCallout& b) { return a.tsMs < b.tsMs; });
    std::sort(fills.begin(), fills.end(), [](const Fill& a, const Fill& b) { return a.createdMs > b.createdMs; });
    std::sort(equity.begin(), equity.end(), [](const EquityPoint& a, const EquityPoint& b) { return a.tsMs < b.tsMs; });

    callouts_.assign(callouts.begin(), callouts.end());
    fills_.assign(fills.begin(), fills.end());
    positions_.assign(positions.begin(), positions.end());
    equity_.assign(equity.begin(), equity.end());
    wf_ = wf;
    balance_ = bal;

    computeStats();
    rebuildChartArrays();
}

void StatsView::computeStats() {
    comp_ = Computed{};

    for (const auto& c : callouts_) {
        if (c.result != "WIN" && c.result != "LOSS") continue;
        const bool win = (c.result == "WIN");
        ++comp_.resolved;
        if (win) ++comp_.wins; else ++comp_.losses;
        if (c.strategy == "A") {
            ++comp_.resolvedA;
            if (win) ++comp_.winsA;
        } else if (c.strategy == "B") {
            ++comp_.resolvedB;
            if (win) ++comp_.winsB;
        }
        if (c.smartMode) {
            ++comp_.resolvedSmart;
            if (win) ++comp_.winsSmart;
        } else {
            ++comp_.resolvedNonSmart;
            if (win) ++comp_.winsNonSmart;
        }
    }
    comp_.accuracy = comp_.resolved > 0 ? static_cast<double>(comp_.wins) / static_cast<double>(comp_.resolved) : 0.0;
    comp_.accuracyA = comp_.resolvedA > 0 ? static_cast<double>(comp_.winsA) / static_cast<double>(comp_.resolvedA) : 0.0;
    comp_.accuracyB = comp_.resolvedB > 0 ? static_cast<double>(comp_.winsB) / static_cast<double>(comp_.resolvedB) : 0.0;
    comp_.accuracySmart = comp_.resolvedSmart > 0 ? static_cast<double>(comp_.winsSmart) / static_cast<double>(comp_.resolvedSmart) : 0.0;

    // Current win/loss streak from the newest resolved callouts.
    for (auto it = callouts_.rbegin(); it != callouts_.rend(); ++it) {
        if (it->result != "WIN" && it->result != "LOSS") continue;
        const bool win = (it->result == "WIN");
        if (comp_.streak == 0) {
            comp_.streak = 1;
            comp_.streakWin = win;
        } else if (win == comp_.streakWin) {
            ++comp_.streak;
        } else {
            break;
        }
    }

    // Live account P/L from the latest equity snapshot (recorded by OrderGuard from live balance/positions).
    if (!equity_.empty()) {
        const EquityPoint& last = equity_.back();
        comp_.equity = last.equityUSD;
        comp_.realized = last.realizedPnlUSD;
        comp_.unrealized = last.unrealizedPnlUSD;
        comp_.cash = last.cashUSD;
    } else {
        comp_.cash = balance_.valid ? balance_.availableCashUSD : 0.0;
        comp_.equity = comp_.cash;
        comp_.realized = 0.0;
        comp_.unrealized = 0.0;
    }
    if (balance_.valid) comp_.cash = balance_.availableCashUSD;

    // Execution leak detector: maker fills versus the standard taker fee benchmark.
    for (const auto& f : fills_) {
        const int contracts = std::max(1, static_cast<int>(std::lround(f.count)));
        if (f.isTaker) {
            ++comp_.takerFills;
            comp_.takerFees += std::max(0.0, f.feeUSD);
        } else {
            ++comp_.makerFills;
            comp_.makerFees += std::max(0.0, f.feeUSD);
            const double benchmark = FeeMath::benchmarkTakerFeeUSD(contracts, f.priceUSD);
            comp_.makerSavings += std::max(0.0, benchmark - std::max(0.0, f.feeUSD));
        }
    }
    const int totalFills = comp_.takerFills + comp_.makerFills;
    comp_.makerShare = totalFills > 0 ? static_cast<double>(comp_.makerFills) / static_cast<double>(totalFills) : 0.0;
}

void StatsView::rebuildChartArrays() {
    eqX_.clear();
    eqY_.clear();
    eqRealY_.clear();
    eqUnrealY_.clear();
    eqX_.reserve(equity_.size());
    eqY_.reserve(equity_.size());
    eqRealY_.reserve(equity_.size());
    eqUnrealY_.reserve(equity_.size());
    for (const auto& e : equity_) {
        eqX_.push_back(static_cast<double>(e.tsMs) / 1000.0);
        eqY_.push_back(e.equityUSD);
        eqRealY_.push_back(e.realizedPnlUSD);
        eqUnrealY_.push_back(e.unrealizedPnlUSD);
    }
}

void StatsView::drawKpiCards(const ThemePalette& p, float dt) {
    if (!ctx_ || !ctx_->state) return;
    const bool anims = ctx_->animationsEnabled;
    accuracyAnim_.setTarget(static_cast<float>(comp_.accuracy));
    realizedAnim_.setTarget(static_cast<float>(comp_.realized));
    unrealizedAnim_.setTarget(static_cast<float>(comp_.unrealized));
    equityAnim_.setTarget(static_cast<float>(comp_.equity));
    const float aAcc = accuracyAnim_.update(dt, anims);
    const float aReal = realizedAnim_.update(dt, anims);
    const float aUnreal = unrealizedAnim_.update(dt, anims);
    const float aEq = equityAnim_.update(dt, anims);

    const bool configured = ctx_->state->configured.load(std::memory_order_acquire);
    const bool connected = ctx_->state->connected.load(std::memory_order_acquire);
    const bool liveNumbers = connected && balance_.valid;
    const std::string unavailable = !configured ? "Not Connected — Complete Setup" : (!connected ? "Offline" : "Syncing live balance...");

    const float availW = ImGui::GetContentRegionAvail().x;
    const float gap = 10.0f;
    const float w = std::max(180.0f, (availW - gap * 3.0f) / 4.0f);
    const float h = 106.0f;

    auto cardValue = [&](const char* id, const char* label, const std::string& value, const ImVec4& valueCol,
                         const std::string& sub, float x) {
        ImGui::SetCursorPosX(x);
        if (!CardBeginSize(id, ImVec2(w, h), p)) { CardEnd(); return; }
        SectionLabel(p, label);
        ImGui::PushFont(ctx_->monoBoldFont);
        ImGui::PushStyleColor(ImGuiCol_Text, valueCol);
        ImGui::TextUnformatted(value.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextWrapped("%s", sub.c_str());
        ImGui::PopStyleColor();
        CardEnd();
    };

    const float startX = 0.0f; // in current window coordinates
    cardValue("##kpiAcc", "CALLOUT ACCURACY",
              comp_.resolved > 0 ? fmt2("%.1f%%", aAcc * 100.0) : std::string("--"),
              p.textPrimary,
              comp_.resolved > 0 ? fmt2("%d resolved callouts", comp_.resolved) : "Awaiting settled callouts",
              startX);
    ImGui::SameLine(0.0f, gap);
    cardValue("##kpiWL", "W/L RECORD & STREAK",
              fmt2("%d - %d", comp_.wins, comp_.losses),
              p.textPrimary,
              comp_.streak > 0 ? fmt2("Current streak: %d %s", comp_.streak, comp_.streakWin ? "WIN" : "LOSS")
                               : "No resolved callouts yet",
              ImGui::GetCursorPosX());
    ImGui::SameLine(0.0f, gap);
    cardValue("##kpiReal", "REALIZED P/L",
              liveNumbers ? fmt2("%+.2f USD", aReal) : unavailable,
              !liveNumbers ? p.textMuted : (aReal >= 0.0f ? p.buyGreen : p.accentRed),
              liveNumbers ? "From live account equity snapshots" : "Live-only mode: no simulated balances",
              ImGui::GetCursorPosX());
    ImGui::SameLine(0.0f, gap);
    cardValue("##kpiEq", "EQUITY / UNREALIZED",
              liveNumbers ? fmt2("$%.2f", aEq) : unavailable,
              liveNumbers ? p.textPrimary : p.textMuted,
              liveNumbers ? fmt2("Unrealized %+.2f  |  Cash $%.2f", aUnreal, comp_.cash)
                          : std::string("No preset, practice, or mock cash value"),
              ImGui::GetCursorPosX());
}

void StatsView::drawPnlCurve(const ThemePalette& p) {
    if (!CardBeginSize("##statsCurveCard", ImVec2(0.0f, 280.0f), p)) { CardEnd(); return; }
    SectionLabel(p, "REALIZED & UNREALIZED P/L + EQUITY CURVE");
    if (eqX_.size() < 2) {
        EmptyMessage(p, "No equity snapshots yet. Once the live Kalshi connection is active, OrderGuard records real equity, realized P/L, and unrealized P/L every few seconds. Nothing is simulated.");
    } else {
        const ImPlotFlags fl = ImPlotFlags_NoTitle | ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;
        if (ImPlot::BeginPlot("##EquityCurvePlot", ImVec2(-1.0f, -1.0f), fl)) {
            ImPlot::SetupAxes(nullptr, nullptr, 0, 0);
            ImPlot::SetupAxisFormat(ImAxis_X1, FormatClockAxis, nullptr);
            ImPlot::SetupLegend(ImPlotLocation_NorthWest, ImPlotLegendFlags_NoButtons | ImPlotLegendFlags_Horizontal);
            ImPlot::SetupFinish();
            const int n = static_cast<int>(eqX_.size());
            ImPlot::PushStyleColor(ImPlotCol_Line, p.primaryPurple);
            ImPlot::PlotLine("Equity", eqX_.data(), eqY_.data(), n);
            ImPlot::PopStyleColor();
            ImPlot::PushStyleColor(ImPlotCol_Line, p.buyGreen);
            ImPlot::PlotLine("Realized", eqX_.data(), eqRealY_.data(), n);
            ImPlot::PopStyleColor();
            ImPlot::PushStyleColor(ImPlotCol_Line, p.cautionAmber);
            ImPlot::PlotLine("Unrealized", eqX_.data(), eqUnrealY_.data(), n);
            ImPlot::PopStyleColor();
            ImPlot::EndPlot();
        }
    }
    CardEnd();
}

void StatsView::drawLeakAndWalkForward(const ThemePalette& p) {
    const float availW = ImGui::GetContentRegionAvail().x;
    const float gap = 10.0f;
    const bool sideBySide = availW >= 900.0f;
    const float cardW = sideBySide ? (availW - gap) * 0.5f : availW;
    const float cardH = 242.0f;

    auto leakCard = [&](float width) {
        if (!CardBeginSize("##leakCard", ImVec2(width, cardH), p)) { CardEnd(); return; }
        SectionLabel(p, "EXECUTION LEAK DETECTOR — MAKER SAVINGS VS TAKER FEES");
        ImGui::Spacing();
        auto line = [&](const char* label, const std::string& val, const ImVec4& col) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextUnformatted(label);
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::PushFont(ctx_->monoBoldFont);
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextUnformatted(val.c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
        };
        line("Taker fees paid", fmt2("$%.2f", comp_.takerFees), comp_.takerFees > 0.0 ? p.accentRed : p.textMuted);
        line("Maker fees paid", fmt2("$%.2f", comp_.makerFees), p.primaryPurple);
        line("Maker savings vs taker benchmark", fmt2("$%.2f", comp_.makerSavings), p.buyGreen);
        line("Maker share", fmt2("%.0f%%  (%d maker / %d taker fills)", comp_.makerShare * 100.0, comp_.makerFills, comp_.takerFills), p.textPrimary);

        // Tiny two-bar fee comparison
        const ImVec2 bp = ImGui::GetCursorScreenPos();
        const float bw = ImGui::GetContentRegionAvail().x;
        const float maxV = std::max(0.01, std::max(comp_.takerFees, comp_.makerSavings));
        const float wTaker = static_cast<float>(comp_.takerFees / maxV) * (bw - 104.0f);
        const float wSave = static_cast<float>(comp_.makerSavings / maxV) * (bw - 104.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddText(ctx_->monoFont, 11.0f, ImVec2(bp.x, bp.y), ToU32(p.textMuted), "Taker leak");
        dl->AddRectFilled(ImVec2(bp.x + 76.0f, bp.y + 2.0f), ImVec2(bp.x + 76.0f + std::max(2.0f, wTaker), bp.y + 12.0f),
                          ToU32(WithAlpha(p.accentRed, 0.75f)), 5.0f);
        dl->AddText(ctx_->monoFont, 11.0f, ImVec2(bp.x, bp.y + 20.0f), ToU32(p.textMuted), "Maker save");
        dl->AddRectFilled(ImVec2(bp.x + 76.0f, bp.y + 22.0f), ImVec2(bp.x + 76.0f + std::max(2.0f, wSave), bp.y + 32.0f),
                          ToU32(WithAlpha(p.buyGreen, 0.75f)), 5.0f);
        ImGui::Dummy(ImVec2(bw, 42.0f));

        ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
        ImGui::TextWrapped("Round-trip fees use cached account/series multipliers plus the standard taker benchmark ceil(M x 0.07 x C x P x (1 - P)). Maker fills are measured against that benchmark.");
        ImGui::PopStyleColor();
        CardEnd();
    };

    auto wfCard = [&](float width) {
        if (!CardBeginSize("##wfCard", ImVec2(width, cardH), p)) { CardEnd(); return; }
        SectionLabel(p, "WALK-FORWARD VALIDATION — DAYS 1-4 TRAIN vs DAYS 5-7 TEST");
        ImGui::Spacing();
        if (!wf_.valid) {
            EmptyMessage(p, wf_.noteA.empty()
                               ? "Walk-forward validation starts after the 7-day 1-minute history backfill completes. Negative post-fee test rules auto-mute automatically."
                               : wf_.noteA);
        } else {
            auto strategy = [&](const char* name, bool muted, double trainWin, double testWin,
                                double trainEv, double testEv, int testTrades, const std::string& note) {
                ImGui::PushStyleColor(ImGuiCol_Text, muted ? p.accentRed : p.buyGreen);
                ImGui::TextUnformatted(fmt2("%s  %s", name, muted ? "AUTO-MUTED" : "ACTIVE").c_str());
                ImGui::PopStyleColor();
                ImGui::PushFont(ctx_->monoFont);
                ImGui::PushStyleColor(ImGuiCol_Text, p.textPrimary);
                ImGui::TextUnformatted(fmt2("Train %.0f%% win / %+.1fc   ->   Test %.0f%% win / %+.1fc (%d trades)",
                                            trainWin * 100.0, trainEv, testWin * 100.0, testEv, testTrades).c_str());
                ImGui::PopStyleColor();
                ImGui::PopFont();
                if (!note.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
                    ImGui::TextWrapped("%s", truncate(note, 180).c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::Spacing();
            };
            strategy("Strategy A", wf_.mutedA, wf_.trainWinA, wf_.testWinA, wf_.trainEvA, wf_.testEvA, wf_.tradesA, wf_.noteA);
            strategy("Strategy B", wf_.mutedB, wf_.trainWinB, wf_.testWinB, wf_.trainEvB, wf_.testEvB, wf_.tradesB, wf_.noteB);
            ImGui::PushFont(ctx_->monoFont);
            ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
            ImGui::TextUnformatted(fmt2("Callout accuracy: A %.1f%% (%d)  |  B %.1f%% (%d)  |  Smart %.1f%% (%d)",
                                        comp_.accuracyA * 100.0, comp_.resolvedA, comp_.accuracyB * 100.0, comp_.resolvedB,
                                        comp_.accuracySmart * 100.0, comp_.resolvedSmart).c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
        }
        CardEnd();
    };

    leakCard(cardW);
    if (sideBySide) ImGui::SameLine(0.0f, gap);
    wfCard(cardW);
}

void StatsView::drawPositionsAndLog(const ThemePalette& p, float dt) {
    const bool anims = ctx_->animationsEnabled;
    tabAnim_.setTarget(static_cast<float>(statsTab_));
    tabAnim_.update(dt, anims);

    const ImVec2 start = ImGui::GetCursorScreenPos();
    static const char* kTabs[3] = { "Open Positions", "Closed / Resolved", "Execution Log" };
    float x = start.x;
    for (int i = 0; i < 3; ++i) {
        const std::string label = kTabs[i];
        const float w = std::max(108.0f, TextWidth(ctx_->boldFont, 13.0f, label) + 28.0f);
        const float weight = std::clamp(1.0f - std::fabs(tabAnim_.value - static_cast<float>(i)), 0.0f, 1.0f);
        if (TabPill(("##statsTab" + std::to_string(i)).c_str(), ImVec2(x, start.y), ImVec2(w, 30.0f), label, i == statsTab_, weight, p, ctx_->boldFont)) {
            statsTab_ = i;
        }
        x += w + 8.0f;
    }
    ImGui::SetCursorScreenPos(ImVec2(start.x, start.y + 38.0f));

    if (!CardBeginSize("##positionsLogCard", ImVec2(0.0f, 338.0f), p, ImGuiWindowFlags_NoScrollbar)) { CardEnd(); return; }
    const bool configured = ctx_->state && ctx_->state->configured.load(std::memory_order_acquire);
    const bool connected = ctx_->state && ctx_->state->connected.load(std::memory_order_acquire);

    const ImGuiTableFlags tf = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                               ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_NoSavedSettings;
    const ImVec2 tableSize(0.0f, std::max(60.0f, ImGui::GetContentRegionAvail().y));

    if (statsTab_ == 0) {
        if (!connected) {
            EmptyMessage(p, !configured ? "Not Connected — Complete Setup. No practice or preset positions exist."
                                        : "Kalshi live connection is offline. Open positions will sync after reconnecting.");
        } else if (positions_.empty()) {
            EmptyMessage(p, "No open live positions on the Kalshi account.");
        } else if (ImGui::BeginTable("##openPositionsTable", 7, tf, tableSize)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Ticker", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Side", ImGuiTableColumnFlags_WidthFixed, 48.0f);
            ImGui::TableSetupColumn("Qty", ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableSetupColumn("Avg", ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableSetupColumn("Exposure", ImGuiTableColumnFlags_WidthFixed, 88.0f);
            ImGui::TableSetupColumn("Realized", ImGuiTableColumnFlags_WidthFixed, 82.0f);
            ImGui::TableSetupColumn("Resting", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableHeadersRow();
            for (const auto& pos : positions_) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(truncate(pos.ticker, 34).c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::PushStyleColor(ImGuiCol_Text, pos.side == "yes" ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(pos.side == "yes" ? "YES" : "NO");
                ImGui::PopStyleColor();
                ImGui::PushFont(ctx_->monoFont);
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(fmt2("%.0f", pos.contracts).c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(fmt2("%.1fc", pos.avgPriceUSD * 100.0).c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(fmt2("$%.2f", pos.marketExposureUSD).c_str());
                ImGui::TableSetColumnIndex(5);
                ImGui::PushStyleColor(ImGuiCol_Text, pos.realizedPnlUSD >= 0.0 ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(fmt2("%+.2f", pos.realizedPnlUSD).c_str());
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(6);
                ImGui::TextUnformatted(fmt2("%d", pos.restingOrders).c_str());
                ImGui::PopFont();
            }
            ImGui::EndTable();
        }
    } else if (statsTab_ == 1) {
        int shown = 0;
        for (const auto& c : callouts_) {
            if (c.result == "WIN" || c.result == "LOSS") ++shown;
        }
        if (shown == 0) {
            EmptyMessage(p, "No resolved callouts yet. Actionable Strategy A/B signals persist in SQLite and resolve automatically when Kalshi settles the market.");
        } else if (ImGui::BeginTable("##closedCalloutsTable", 9, tf, tableSize)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 122.0f);
            ImGui::TableSetupColumn("Ticker", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Strat", ImGuiTableColumnFlags_WidthFixed, 50.0f);
            ImGui::TableSetupColumn("Side", ImGuiTableColumnFlags_WidthFixed, 46.0f);
            ImGui::TableSetupColumn("Entry", ImGuiTableColumnFlags_WidthFixed, 60.0f);
            ImGui::TableSetupColumn("Fair", ImGuiTableColumnFlags_WidthFixed, 60.0f);
            ImGui::TableSetupColumn("Edge", ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableSetupColumn("Result", ImGuiTableColumnFlags_WidthFixed, 58.0f);
            ImGui::TableSetupColumn("P&L", ImGuiTableColumnFlags_WidthFixed, 70.0f);
            ImGui::TableHeadersRow();
            int rows = 0;
            for (auto it = callouts_.rbegin(); it != callouts_.rend() && rows < 300; ++it) {
                const TradeCallout& c = *it;
                if (c.result != "WIN" && c.result != "LOSS") continue;
                ++rows;
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushFont(ctx_->monoFont);
                ImGui::TextUnformatted(fmtTime(c.tsMs, true).c_str());
                ImGui::PopFont();
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(truncate(c.ticker, 28).c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(c.strategy.c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::PushStyleColor(ImGuiCol_Text, c.side == "yes" ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(c.side == "yes" ? "YES" : "NO");
                ImGui::PopStyleColor();
                ImGui::PushFont(ctx_->monoFont);
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(fmt2("%.1fc", c.priceUSD * 100.0).c_str());
                ImGui::TableSetColumnIndex(5);
                ImGui::TextUnformatted(fmt2("%.1fc", c.fairValueUSD * 100.0).c_str());
                ImGui::TableSetColumnIndex(6);
                ImGui::TextUnformatted(fmt2("%+.1fc", c.edgeCents).c_str());
                ImGui::TableSetColumnIndex(7);
                ImGui::PushStyleColor(ImGuiCol_Text, c.result == "WIN" ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(c.result.c_str());
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(8);
                ImGui::PushStyleColor(ImGuiCol_Text, c.pnlUSD >= 0.0 ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(fmt2("%+.2f", c.pnlUSD).c_str());
                ImGui::PopStyleColor();
                ImGui::PopFont();
            }
            ImGui::EndTable();
        }
    } else {
        if (fills_.empty()) {
            EmptyMessage(p, "No live fills yet. Every Kalshi fill is stored in SQLite and shown here with maker/taker fee attribution.");
        } else if (ImGui::BeginTable("##executionLogTable", 9, tf, tableSize)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 122.0f);
            ImGui::TableSetupColumn("Ticker", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Side", ImGuiTableColumnFlags_WidthFixed, 44.0f);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 48.0f);
            ImGui::TableSetupColumn("Price", ImGuiTableColumnFlags_WidthFixed, 62.0f);
            ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, 54.0f);
            ImGui::TableSetupColumn("Fee", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 54.0f);
            ImGui::TableSetupColumn("Strategy", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableHeadersRow();
            int rows = 0;
            for (const auto& f : fills_) {
                if (rows++ >= 300) break;
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushFont(ctx_->monoFont);
                ImGui::TextUnformatted(fmtTime(f.createdMs, true).c_str());
                ImGui::PopFont();
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(truncate(f.ticker, 28).c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::PushStyleColor(ImGuiCol_Text, f.side == "yes" ? p.buyGreen : p.accentRed);
                ImGui::TextUnformatted(f.side == "yes" ? "YES" : "NO");
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(f.action.c_str());
                ImGui::PushFont(ctx_->monoFont);
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(fmt2("%.1fc", f.priceUSD * 100.0).c_str());
                ImGui::TableSetColumnIndex(5);
                ImGui::TextUnformatted(fmt2("%.0f", f.count).c_str());
                ImGui::TableSetColumnIndex(6);
                ImGui::TextUnformatted(fmt2("$%.2f", f.feeUSD).c_str());
                ImGui::PopFont();
                ImGui::TableSetColumnIndex(7);
                ImGui::PushStyleColor(ImGuiCol_Text, f.isTaker ? p.cautionAmber : p.buyGreen);
                ImGui::TextUnformatted(f.isTaker ? "TAKER" : "MAKER");
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(8);
                ImGui::TextUnformatted(f.strategy.empty() ? "-" : f.strategy.c_str());
            }
            ImGui::EndTable();
        }
    }
    CardEnd();
}

void StatsView::draw(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    refreshSnapshot();
    const ThemePalette& p = ctx_->theme->palette();

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 9.0f));
    if (ImGui::BeginChild("##statsScroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_None)) {
        drawKpiCards(p, dt);
        drawPnlCurve(p);
        drawLeakAndWalkForward(p);
        drawPositionsAndLog(p, dt);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

} // namespace XenosAI::UI
