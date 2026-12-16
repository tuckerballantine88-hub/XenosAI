#include "ui/ChartView.hpp"

#include "engine/CandleAggregator.hpp"
#include "imgui.h"
#include "implot.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <string>
#include <vector>

namespace XenosAI::UI {

using namespace App;
using App::AppContext;
using App::AppState;
using App::Candle;
using App::MarketQuote;
using App::SrZone;
using App::Timeframe;

namespace {

ImVec4 LerpColor(const ImVec4& a, const ImVec4& b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

void DrawTextAt(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const std::string& text) {
    if (text.empty()) return;
    dl->AddText(font, size, pos, col, text.c_str());
}

float TextWidth(ImFont* font, float size, const std::string& text) {
    if (!font) return ImGui::CalcTextSize(text.c_str()).x;
    return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str()).x;
}

bool AnimatedPillButton(const char* id, ImVec2 pos, ImVec2 size, const std::string& label,
                        const ImVec4& bg, const ImVec4& fg, const ImVec4& border,
                        ImFont* font, float fontSize, float rounding = 12.0f) {
    ImGui::SetCursorScreenPos(pos);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec4 bgUse = hovered ? ImVec4(std::min(1.0f, bg.x * 1.14f + 0.02f),
                                          std::min(1.0f, bg.y * 1.14f + 0.02f),
                                          std::min(1.0f, bg.z * 1.14f + 0.02f), bg.w) : bg;
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(bgUse), rounding);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y), ToU32(border), rounding, 0, 1.0f);
    const float tw = TextWidth(font, fontSize, label);
    const ImVec2 tp(pos.x + (size.x - tw) * 0.5f, pos.y + (size.y - fontSize) * 0.5f - 1.0f);
    DrawTextAt(dl, font, fontSize, tp, ToU32(fg), label);
    return clicked;
}

int FormatTimeAxis(double value, char* buff, int size, void* user_data) {
    if (!buff || size <= 0) return 0;
    const auto* view = static_cast<const ChartView*>(user_data);
    if (!view) return std::snprintf(buff, static_cast<size_t>(size), "%.0f", value);
    const time_t t = static_cast<time_t>(std::llround(value) + view->originTime());
    std::tm tmv{};
    localtime_s(&tmv, &t);
    const char* fmt = "%H:%M";
    switch (view->timeframe()) {
        case Timeframe::M1:
        case Timeframe::M5:
        case Timeframe::M15:
            fmt = "%H:%M";
            break;
        case Timeframe::H1:
        case Timeframe::H4:
            fmt = "%m/%d %H:%M";
            break;
        case Timeframe::D1:
        case Timeframe::W7:
            fmt = "%b %d";
            break;
        default:
            fmt = "%H:%M";
            break;
    }
    const size_t n = std::strftime(buff, static_cast<size_t>(size), fmt, &tmv);
    if (n == 0) return std::snprintf(buff, static_cast<size_t>(size), "%.0f", value);
    return static_cast<int>(n);
}

int DefaultVisibleBars(Timeframe tf) {
    switch (tf) {
        case Timeframe::M1: return 120;
        case Timeframe::M5: return 96;
        case Timeframe::M15: return 96;
        case Timeframe::H1: return 96;
        case Timeframe::H4: return 72;
        case Timeframe::D1: return 60;
        case Timeframe::W7: return 20;
        default: return 96;
    }
}

} // namespace

ChartView::ChartView(AppContext* ctx) : ctx_(ctx) {
    init();
}

void ChartView::init() {
    bars_.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    displayBars_.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    xs_.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.ema9.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.ema21.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.bbUpper.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.bbMid.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.bbLower.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.rsi.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.macd.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.macdSignal.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.macdHist.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.atr.reserve(App::timeframeMaxBars(Timeframe::M1) + 16);
    overlay_.zones.reserve(16);
    overlay_.trendlines.reserve(8);
    srZones_.reserve(24);

    tfIndicator_.stiffness = 230.0f;
    tfIndicator_.damping = 26.0f;
    viewStart_.stiffness = 420.0f;
    viewStart_.damping = 44.0f;
    viewCount_.stiffness = 320.0f;
    viewCount_.damping = 40.0f;
    yMinSpring_.stiffness = 170.0f;
    yMinSpring_.damping = 24.0f;
    yMaxSpring_.stiffness = 170.0f;
    yMaxSpring_.damping = 24.0f;
    tfIndicator_.snapTo(0.0f);
    viewStart_.snapTo(0.0f);
    viewCount_.snapTo(3600.0f);
}

void ChartView::setTimeframe(Timeframe tf) {
    if (tf_ == tf) return;
    tf_ = tf;
    resetViewPending_ = true;
    replayPlaying_ = false;
    refreshData(true);
}

void ChartView::toggleReplay() {
    const int64_t now = App::nowMs();
    if (!replay_) {
        replay_ = true;
        replayPlaying_ = true;
        const double base = !bars_.empty() ? static_cast<double>(bars_.back().t) : static_cast<double>(now / 1000);
        const double first = !bars_.empty() ? static_cast<double>(bars_.front().t) : base - 600.0;
        replayCursor_ = std::max(first, base - 900.0);
        if (replayCursor_ > base) replayCursor_ = base;
        replayLastTickMs_ = now;
        lastReplayBucket_ = -1;
        resetViewPending_ = true;
        followLatest_ = false;
    } else {
        replay_ = false;
        replayPlaying_ = false;
        followLatest_ = true;
        resetViewPending_ = true;
    }
    refreshData(true);
}

void ChartView::clampTargets() {
    const double tfSec = static_cast<double>(App::timeframeSeconds(tf_));
    const double minX = 0.0;
    double maxX = displayBars_.empty()
                      ? 3600.0
                      : static_cast<double>(displayBars_.back().t - originT_) + tfSec;
    if (maxX - minX < tfSec * 6.0) maxX = minX + tfSec * 6.0;

    const double minCount = tfSec * 6.0;
    const double maxCount = std::max(tfSec * 20.0, maxX - minX);
    targetCount_ = std::clamp(targetCount_, minCount, maxCount);

    const double minStart = minX - targetCount_ * 0.20;
    const double maxStart = maxX - targetCount_ * 0.20;
    targetStart_ = std::clamp(targetStart_, minStart, std::max(minStart, maxStart));
}

void ChartView::resetViewForTf() {
    const double tfSec = static_cast<double>(App::timeframeSeconds(tf_));
    targetCount_ = static_cast<double>(DefaultVisibleBars(tf_)) * tfSec;
    followLatest_ = !replay_;
    clampTargets();
    if (!displayBars_.empty()) {
        if (replay_) {
            targetStart_ = static_cast<double>(displayBars_.back().t - originT_) + tfSec - targetCount_ + tfSec * 0.25;
        } else {
            targetStart_ = static_cast<double>(displayBars_.back().t - originT_) + tfSec - targetCount_ + tfSec * 0.35;
        }
    } else {
        targetStart_ = 3600.0 - targetCount_ * 0.90;
    }
    clampTargets();
    viewStart_.snapTo(static_cast<float>(targetStart_));
    viewCount_.snapTo(static_cast<float>(targetCount_));
    tfIndicator_.setTarget(static_cast<float>(static_cast<int>(tf_)));
}

void ChartView::refreshData(bool force) {
    if (!ctx_ || !ctx_->state) return;
    AppState& st = *ctx_->state;
    const uint64_t rev = st.chartRevision.load(std::memory_order_acquire);
    const int64_t now = App::nowMs();
    const bool tfChanged = (tf_ != lastTf_);
    const bool needCopy = force || tfChanged || lastCopyMs_ == 0 ||
                          (rev != lastChartRev_ && (now - lastCopyMs_ >= 120) && !replayPlaying_) ||
                          (rev != lastChartRev_ && replayPlaying_ && (now - lastCopyMs_ >= 250));
    if (needCopy) {
        if (ctx_->aggregator) ctx_->aggregator->copyCandles(tf_, bars_, true);
        else bars_.clear();

        const int64_t oldOrigin = originT_;
        displayBars_.clear();
        if (replay_) {
            const int64_t cutoff = static_cast<int64_t>(std::floor(replayCursor_));
            for (const auto& c : bars_) {
                if (c.t <= cutoff) displayBars_.push_back(c);
                else break;
            }
        } else {
            displayBars_.assign(bars_.begin(), bars_.end());
        }

        int64_t newOrigin = oldOrigin;
        if (!displayBars_.empty()) {
            newOrigin = displayBars_.front().t;
        } else if (oldOrigin == 0) {
            newOrigin = (App::nowMs() / 1000) - 3600;
        }
        if (originT_ == 0) originT_ = newOrigin;
        if (oldOrigin != 0 && newOrigin != oldOrigin) {
            const double shift = static_cast<double>(oldOrigin - newOrigin);
            targetStart_ += shift;
            viewStart_.value += static_cast<float>(shift);
            viewStart_.target += static_cast<float>(shift);
        }
        originT_ = newOrigin;

        if (ctx_->analytics) {
            ctx_->analytics->compute(displayBars_, tf_, overlay_, false, true);
        }
        xs_.resize(displayBars_.size());
        for (size_t i = 0; i < displayBars_.size(); ++i) {
            xs_[i] = static_cast<double>(displayBars_[i].t - originT_);
        }

        lastTf_ = tf_;
        lastChartRev_ = rev;
        lastCopyMs_ = now;

        if (resetViewPending_ || (!initializedView_ && !displayBars_.empty() && !replay_)) {
            resetViewPending_ = false;
            initializedView_ = true;
            resetViewForTf();
        } else {
            clampTargets();
            if (followLatest_ && !replay_ && !displayBars_.empty()) {
                const double tfSec = static_cast<double>(App::timeframeSeconds(tf_));
                targetStart_ = static_cast<double>(displayBars_.back().t - originT_) + tfSec - targetCount_ + tfSec * 0.35;
                clampTargets();
            }
        }
    }

    const uint64_t drev = st.dataRevision.load(std::memory_order_acquire);
    if (now - lastSrCopyMs_ >= 500 || drev != lastDataRev_) {
        lastDataRev_ = drev;
        lastSrCopyMs_ = now;
        {
            std::lock_guard<std::mutex> lk(st.dataMutex);
            srZones_.assign(st.srZones.begin(), st.srZones.end());
        }
        hasPrior_ = ctx_->aggregator && ctx_->aggregator->copyPriorDay(priorHigh_, priorLow_);
        MarketQuote m;
        hasSelected_ = st.getSelectedMarket(m);
        if (hasSelected_) selected_ = m;
        else selected_ = MarketQuote{};
    }
}

void ChartView::drawToolbar(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    const ThemePalette& p = ctx_->theme->palette();
    const bool anims = ctx_->animationsEnabled;

    tfIndicator_.setTarget(static_cast<float>(static_cast<int>(tf_)));
    tfIndicator_.update(dt, anims);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float availW = ImGui::GetContentRegionAvail().x;
    float x = start.x;
    const float y = start.y + 1.0f;
    const float h = 27.0f;
    const float gap = 6.0f;

    static const char* kLabels[App::kTimeframeUiCount] = { "1m", "5m", "15m", "1h", "4h", "1d", "7D" };
    const float animIndex = tfIndicator_.value;

    for (int i = 0; i < App::kTimeframeUiCount; ++i) {
        const std::string label = kLabels[i];
        const float tw = TextWidth(ctx_->boldFont ? ctx_->boldFont : ctx_->uiFont, 14.0f, label);
        const float w = std::max(42.0f, tw + 22.0f);
        if (x + w > start.x + availW) break;
        const float weight = std::clamp(1.0f - std::fabs(animIndex - static_cast<float>(i)), 0.0f, 1.0f);
        const ImVec4 bg = LerpColor(p.elevatedBg, p.primaryPurple, 0.08f + 0.30f * weight);
        const ImVec4 border = LerpColor(p.border, p.primaryPurple, 0.25f + 0.65f * weight);
        const ImVec4 fg = LerpColor(p.textMuted, p.textPrimary, 0.40f + 0.60f * weight);
        if (AnimatedPillButton(("##tf" + std::to_string(i)).c_str(), ImVec2(x, y), ImVec2(w, h), label, bg, fg, border,
                               ctx_->boldFont ? ctx_->boldFont : ctx_->uiFont, 14.0f, 10.0f)) {
            setTimeframe(static_cast<Timeframe>(i));
            x += w + gap;
            break;
        }
        x += w + gap;
    }

    // Replay controls (10x historical replay)
    x += 8.0f;
    {
        const std::string label = replay_ ? "Replay 10x: ON" : "10x Replay";
        const float w = 116.0f;
        if (x + w <= start.x + availW) {
            const ImVec4 bg = replay_ ? WithAlpha(p.accentRed, 0.34f) : p.elevatedBg;
            const ImVec4 border = replay_ ? p.accentRed : p.border;
            const ImVec4 fg = replay_ ? p.textPrimary : p.textMuted;
            if (AnimatedPillButton("##replayToggle", ImVec2(x, y), ImVec2(w, h), label, bg, fg, border, ctx_->boldFont, 13.0f, 10.0f)) {
                toggleReplay();
            }
            x += w + gap;
        }
        if (replay_) {
            const std::string playLabel = replayPlaying_ ? "Pause" : "Play";
            const float pw = 66.0f;
            if (x + pw <= start.x + availW) {
                if (AnimatedPillButton("##replayPlay", ImVec2(x, y), ImVec2(pw, h), playLabel, p.elevatedBg, p.textPrimary, p.border, ctx_->boldFont, 13.0f, 10.0f)) {
                    replayPlaying_ = !replayPlaying_;
                    replayLastTickMs_ = App::nowMs();
                }
                x += pw + gap;
            }
            const float sw = 42.0f;
            if (x + sw <= start.x + availW) {
                if (AnimatedPillButton("##replayBack", ImVec2(x, y), ImVec2(sw, h), "-1m", p.elevatedBg, p.textMuted, p.border, ctx_->monoFont, 12.0f, 10.0f)) {
                    replayCursor_ -= 60.0;
                    if (!bars_.empty()) replayCursor_ = std::max(static_cast<double>(bars_.front().t), replayCursor_);
                    replayPlaying_ = false;
                    lastReplayBucket_ = -1;
                    refreshData(true);
                }
                x += sw + 4.0f;
            }
            if (x + sw <= start.x + availW) {
                if (AnimatedPillButton("##replayFwd", ImVec2(x, y), ImVec2(sw, h), "+1m", p.elevatedBg, p.textMuted, p.border, ctx_->monoFont, 12.0f, 10.0f)) {
                    replayCursor_ += 60.0;
                    if (!bars_.empty()) replayCursor_ = std::min(static_cast<double>(bars_.back().t), replayCursor_);
                    replayPlaying_ = false;
                    lastReplayBucket_ = -1;
                    refreshData(true);
                }
                x += sw + gap;
            }
        }
    }

    // Overlay toggles row (wraps to a second row on narrower chart panes)
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 4.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, p.textMuted);
    float toggleX = start.x;
    float toggleY = start.y + 35.0f;
    auto overlayToggle = [&](const char* label, bool* value) {
        const float estWidth = ImGui::CalcTextSize(label).x + ImGui::GetFrameHeight() + 8.0f;
        if (toggleX + estWidth > start.x + availW && toggleX > start.x + 1.0f) {
            toggleX = start.x;
            toggleY += 24.0f;
        }
        ImGui::SetCursorScreenPos(ImVec2(toggleX, toggleY));
        ImGui::Checkbox(label, value);
        toggleX += ImGui::GetItemRectSize().x + 10.0f;
    };
    overlayToggle("Target", &showTarget_);
    overlayToggle("Spot", &showSpot_);
    overlayToggle("60s Avg", &showAvg_);
    overlayToggle("EMA 9/21", &showEma_);
    overlayToggle("BB 20,2", &showBB_);
    overlayToggle("RSI 14", &showRsi_);
    overlayToggle("MACD", &showMacd_);
    overlayToggle("S/R Zones", &showSr_);
    overlayToggle("Trendlines", &showTrend_);
    overlayToggle("PDH/PDL", &showPrior_);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);

    // Fixed cursor below the wrapped toolbar rows; draw() computes remaining height from here.
    ImGui::SetCursorScreenPos(ImVec2(start.x, toggleY + 27.0f));
}

void ChartView::drawPriceChart(float dt, ImVec2 size) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    const ThemePalette& p = ctx_->theme->palette();
    const bool anims = ctx_->animationsEnabled;
    const double tfSec = static_cast<double>(App::timeframeSeconds(tf_));

    viewStart_.setTarget(static_cast<float>(targetStart_));
    viewCount_.setTarget(static_cast<float>(targetCount_));
    viewStart_.update(dt, anims);
    viewCount_.update(dt, anims);
    double xMin = static_cast<double>(viewStart_.value);
    double xMax = xMin + std::max(static_cast<double>(viewCount_.value), tfSec * 6.0);

    // Determine visible candle price range for auto-scaling the y-axis.
    double lo = std::numeric_limits<double>::max();
    double hi = -std::numeric_limits<double>::max();
    const int64_t absMin = originT_ + static_cast<int64_t>(std::floor(xMin - tfSec));
    const int64_t absMax = originT_ + static_cast<int64_t>(std::ceil(xMax + tfSec));
    for (const auto& c : displayBars_) {
        if (c.t < absMin) continue;
        if (c.t > absMax) break;
        lo = std::min(lo, c.l);
        hi = std::max(hi, c.h);
    }
    AppState& st = *ctx_->state;
    const bool hasSpot = st.hasSpot.load(std::memory_order_acquire);
    const double spotNow = st.spot.load(std::memory_order_acquire);
    const bool hasAvg = st.hasRolling60.load(std::memory_order_acquire);
    const double avgNow = st.rolling60Avg.load(std::memory_order_acquire);
    if (lo > hi) {
        const double base = hasSpot ? spotNow : 100.0;
        lo = base * 0.995;
        hi = base * 1.005;
    }
    if (showSpot_ && hasSpot && spotNow > 0.0 && spotNow > lo * 0.9 && spotNow < hi * 1.1) {
        lo = std::min(lo, spotNow);
        hi = std::max(hi, spotNow);
    }
    if (showAvg_ && hasAvg && avgNow > 0.0 && avgNow > lo * 0.9 && avgNow < hi * 1.1) {
        lo = std::min(lo, avgNow);
        hi = std::max(hi, avgNow);
    }
    if (showTarget_ && hasSelected_ && selected_.hasStrike && selected_.strike > 0.0) {
        const double range = std::max(1e-6, hi - lo);
        if (selected_.strike >= lo - range * 0.5 && selected_.strike <= hi + range * 0.5) {
            lo = std::min(lo, selected_.strike);
            hi = std::max(hi, selected_.strike);
        }
    }
    if (hi - lo < 1e-9) {
        const double base = std::max(1.0, std::fabs(hi));
        lo -= base * 0.002;
        hi += base * 0.002;
    }
    const double pad = std::max(0.25, (hi - lo) * 0.08);
    const double targetYMin = lo - pad;
    const double targetYMax = hi + pad;
    yMinSpring_.setTarget(static_cast<float>(targetYMin));
    yMaxSpring_.setTarget(static_cast<float>(targetYMax));
    if (yMinSpring_.value == 0.0f && yMaxSpring_.value == 0.0f) {
        yMinSpring_.snapTo(static_cast<float>(targetYMin));
        yMaxSpring_.snapTo(static_cast<float>(targetYMax));
    }
    yMinSpring_.update(dt, anims);
    yMaxSpring_.update(dt, anims);
    const double yMinCur = static_cast<double>(yMinSpring_.value);
    const double yMaxCur = static_cast<double>(yMaxSpring_.value);

    const ImPlotFlags plotFlags = ImPlotFlags_NoTitle | ImPlotFlags_NoLegend | ImPlotFlags_NoMenus |
                                  ImPlotFlags_NoBoxSelect | ImPlotFlags_Crosshairs | ImPlotFlags_NoMouseText;
    if (!ImPlot::BeginPlot("##PriceCanvas", size, plotFlags)) return;

    ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoLabel, ImPlotAxisFlags_NoLabel);
    ImPlot::SetupAxisFormat(ImAxis_X1, FormatTimeAxis, this);
    ImPlot::SetupAxisLimits(ImAxis_X1, xMin, xMax, ImPlotCond_Always);
    ImPlot::SetupAxisLimits(ImAxis_Y1, yMinCur, yMaxCur, ImPlotCond_Always);
    ImPlot::SetupFinish();

    ImDrawList* dl = ImPlot::GetPlotDrawList();
    const ImVec2 plotPos = ImPlot::GetPlotPos();
    const ImVec2 plotSize = ImPlot::GetPlotSize();
    const ImPlotPoint mouse = ImPlot::GetPlotMousePos();
    const bool hovered = ImPlot::IsPlotHovered();

    // Inertial zoom / pan input.
    if (hovered) {
        const float wheel = ImGui::GetIO().MouseWheel;
        if (std::fabs(wheel) > 1e-4f) {
            const double factor = std::pow(0.86, static_cast<double>(wheel));
            const double minCount = tfSec * 6.0;
            const double maxCount = std::max(tfSec * 20.0, displayBars_.empty() ? 3600.0 :
                                             static_cast<double>(displayBars_.back().t - originT_) + tfSec);
            const double newCount = std::clamp(targetCount_ * factor, minCount, maxCount);
            const double rel = std::clamp((mouse.x - targetStart_) / std::max(1e-6, targetCount_), 0.0, 1.0);
            targetStart_ = mouse.x - rel * newCount;
            targetCount_ = newCount;
            followLatest_ = false;
            panVelocity_ = 0.0;
            clampTargets();
        }
    }
    const bool mouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    if (mouseDown && (hovered || dragging_)) {
        const float dx = ImGui::GetIO().MouseDelta.x;
        if (!dragging_ && hovered) {
            dragging_ = true;
        }
        if (dragging_ && std::fabs(dx) > 0.01f && plotSize.x > 1.0f) {
            const double deltaSec = -static_cast<double>(dx) / static_cast<double>(plotSize.x) * targetCount_;
            targetStart_ += deltaSec;
            followLatest_ = false;
            panVelocity_ = (dt > 1e-4f) ? (deltaSec / dt) : 0.0;
            lastDragMs_ = App::nowMs();
            clampTargets();
        }
    } else {
        if (dragging_) {
            dragging_ = false;
            lastDragMs_ = App::nowMs();
        }
        if (std::fabs(panVelocity_) > 0.5 && App::nowMs() - lastDragMs_ > 30) {
            targetStart_ += panVelocity_ * dt;
            panVelocity_ *= std::exp(-4.2 * dt);
            followLatest_ = false;
            clampTargets();
        } else if (std::fabs(panVelocity_) <= 0.5) {
            panVelocity_ = 0.0;
        }
    }

    // Helper: draw horizontal price line with a right-aligned tag.
    auto drawHorizontal = [&](double price, const ImVec4& col, const std::string& label) {
        if (!(price > 0.0) || price < yMinCur || price > yMaxCur) return;
        const ImVec2 pPix = ImPlot::PlotToPixels(xMin, price);
        if (pPix.y < plotPos.y || pPix.y > plotPos.y + plotSize.y) return;
        ImPlot::PushPlotClipRect();
        dl->AddLine(ImVec2(plotPos.x, pPix.y), ImVec2(plotPos.x + plotSize.x, pPix.y), ToU32(WithAlpha(col, 0.86f)), 1.25f);
        const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
        float tx = plotPos.x + plotSize.x - ts.x - 9.0f;
        if (tx < plotPos.x + 4.0f) tx = plotPos.x + 4.0f;
        float ty = std::clamp(pPix.y - ts.y - 4.0f, plotPos.y + 3.0f, plotPos.y + plotSize.y - ts.y - 3.0f);
        dl->AddRectFilled(ImVec2(tx - 4.0f, ty - 1.0f), ImVec2(tx + ts.x + 4.0f, ty + ts.y + 1.0f),
                          ToU32(WithAlpha(p.cardBg, 0.86f)), 4.0f);
        DrawTextAt(dl, ctx_->monoFont, 12.0f, ImVec2(tx, ty), ToU32(col), label);
        ImPlot::PopPlotClipRect();
    };

    // 1) Support & resistance zones (auto-detected on 15m/1h/4h)
    if (showSr_ && !srZones_.empty()) {
        ImPlot::PushPlotClipRect();
        for (const auto& z : srZones_) {
            if (z.high < yMinCur || z.low > yMaxCur) continue;
            const double hiZ = std::min(z.high, yMaxCur);
            const double loZ = std::max(z.low, yMinCur);
            const ImVec2 pTop = ImPlot::PlotToPixels(xMin, hiZ);
            const ImVec2 pBot = ImPlot::PlotToPixels(xMin, loZ);
            const float yTop = std::min(pTop.y, pBot.y);
            const float yBot = std::max(pTop.y, pBot.y);
            dl->AddRectFilled(ImVec2(plotPos.x, yTop), ImVec2(plotPos.x + plotSize.x, yBot), ToU32(WithAlpha(p.cautionAmber, 0.065f)));
            dl->AddLine(ImVec2(plotPos.x, yTop), ImVec2(plotPos.x + plotSize.x, yTop), ToU32(WithAlpha(p.cautionAmber, 0.20f)), 1.0f);
            dl->AddLine(ImVec2(plotPos.x, yBot), ImVec2(plotPos.x + plotSize.x, yBot), ToU32(WithAlpha(p.cautionAmber, 0.20f)), 1.0f);
            if (yBot - yTop > 15.0f) {
                const std::string tag = z.source + " S/R";
                DrawTextAt(dl, ctx_->monoFont, 11.0f, ImVec2(plotPos.x + plotSize.x - 58.0f, yTop + 2.0f),
                           ToU32(WithAlpha(p.cautionAmber, 0.75f)), tag);
            }
        }
        ImPlot::PopPlotClipRect();
    }

    const int nPts = static_cast<int>(std::min(xs_.size(), overlay_.ema9.size()));

    // 2) Bollinger Bands behind candles
    if (showBB_ && nPts >= 2 && overlay_.bbUpper.size() == xs_.size() && overlay_.bbLower.size() == xs_.size()) {
        ImPlot::PushStyleColor(ImPlotCol_Line, WithAlpha(p.primaryPurple, 0.45f));
        ImPlot::PlotLine("BB Upper", xs_.data(), overlay_.bbUpper.data(), nPts);
        ImPlot::PopStyleColor();
        ImPlot::PushStyleColor(ImPlotCol_Line, WithAlpha(p.textMuted, 0.55f));
        ImPlot::PlotLine("BB Mid", xs_.data(), overlay_.bbMid.data(), nPts);
        ImPlot::PopStyleColor();
        ImPlot::PushStyleColor(ImPlotCol_Line, WithAlpha(p.primaryPurple, 0.45f));
        ImPlot::PlotLine("BB Lower", xs_.data(), overlay_.bbLower.data(), nPts);
        ImPlot::PopStyleColor();
    }

    // 3) Candlesticks (custom draw list geometry for crisp 60 FPS bodies and wicks)
    {
        const double absMinD = originT_ + static_cast<int64_t>(std::floor(xMin - tfSec));
        const double absMaxD = originT_ + static_cast<int64_t>(std::ceil(xMax + tfSec));
        size_t first = 0;
        size_t last = displayBars_.size();
        while (first < last && static_cast<double>(displayBars_[first].t) < absMinD) ++first;
        while (last > first && static_cast<double>(displayBars_[last - 1].t) > absMaxD) --last;
        const size_t visCount = (last > first) ? (last - first) : 0;
        const size_t step = (visCount > 1500) ? (visCount / 1500) : 1;
        const ImU32 upCol = ToU32(WithAlpha(p.buyGreen, 0.95f));
        const ImU32 upWick = ToU32(WithAlpha(p.buyGreen, 0.78f));
        const ImU32 dnCol = ToU32(WithAlpha(p.accentRed, 0.95f));
        const ImU32 dnWick = ToU32(WithAlpha(p.accentRed, 0.78f));

        ImPlot::PushPlotClipRect();
        for (size_t i = first; i < last; i += std::max<size_t>(1, step)) {
            const Candle& c = displayBars_[i];
            const double xRel = static_cast<double>(c.t - originT_);
            const ImVec2 p1 = ImPlot::PlotToPixels(xRel, yMinCur);
            const ImVec2 p2 = ImPlot::PlotToPixels(xRel + tfSec * 0.72, yMinCur);
            const float xc = (p1.x + p2.x) * 0.5f;
            const float halfW = std::max(0.8f, (p2.x - p1.x) * 0.5f);
            const float yH = ImPlot::PlotToPixels(xRel, c.h).y;
            const float yL = ImPlot::PlotToPixels(xRel, c.l).y;
            const float yO = ImPlot::PlotToPixels(xRel, c.o).y;
            const float yC = ImPlot::PlotToPixels(xRel, c.c).y;
            const bool bull = c.c >= c.o;
            const ImU32 body = bull ? upCol : dnCol;
            const ImU32 wick = bull ? upWick : dnWick;
            dl->AddLine(ImVec2(xc, yH), ImVec2(xc, yL), wick, std::max(1.0f, halfW * 0.16f));
            float yTop = std::min(yO, yC);
            float yBot = std::max(yO, yC);
            if (yBot - yTop < 1.0f) yBot = yTop + 1.0f;
            dl->AddRectFilled(ImVec2(xc - halfW, yTop), ImVec2(xc + halfW, yBot), body, 0.0f);
        }
        ImPlot::PopPlotClipRect();
    }

    // 4) EMA(9) / EMA(21) overlays
    if (showEma_ && nPts >= 2 && overlay_.ema9.size() == xs_.size() && overlay_.ema21.size() == xs_.size()) {
        ImPlot::PushStyleColor(ImPlotCol_Line, p.buyGreen);
        ImPlot::PlotLine("EMA 9", xs_.data(), overlay_.ema9.data(), nPts);
        ImPlot::PopStyleColor();
        ImPlot::PushStyleColor(ImPlotCol_Line, p.cautionAmber);
        ImPlot::PlotLine("EMA 21", xs_.data(), overlay_.ema21.data(), nPts);
        ImPlot::PopStyleColor();
    }

    // 5) Prior day high / low
    if (showPrior_ && hasPrior_) {
        drawHorizontal(priorHigh_, WithAlpha(p.textMuted, 0.9f), "PDH  $" + std::string(std::to_string(priorHigh_).substr(0, 8)));
        drawHorizontal(priorLow_, WithAlpha(p.textMuted, 0.9f), "PDL  $" + std::string(std::to_string(priorLow_).substr(0, 8)));
    }

    // 6) Kalshi target line with live $ and % cushion
    if (showTarget_ && hasSelected_ && selected_.hasStrike && selected_.strike > 0.0) {
        std::string label = "Target $" + std::to_string(selected_.strike).substr(0, 8);
        if (hasSpot) {
            const double cushion = spotNow - selected_.strike;
            const double pct = selected_.strike > 0.0 ? (cushion / selected_.strike * 100.0) : 0.0;
            char buf[96];
            std::snprintf(buf, sizeof(buf), "  %+.2f (%+.2f%%)", cushion, pct);
            label += buf;
        }
        drawHorizontal(selected_.strike, p.cautionAmber, label);
    }
    // 7) Live spot and rolling 60s settlement average
    if (showSpot_ && hasSpot && spotNow > 0.0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Spot $%.2f", spotNow);
        drawHorizontal(spotNow, p.primaryPurple, buf);
    }
    if (showAvg_ && hasAvg && avgNow > 0.0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "60s Avg $%.2f", avgNow);
        drawHorizontal(avgNow, WithAlpha(p.textPrimary, 0.86f), buf);
    }

    // 8) Auto trendlines
    if (showTrend_ && !overlay_.trendlines.empty()) {
        ImPlot::PushPlotClipRect();
        for (const auto& tl : overlay_.trendlines) {
            const double x1 = static_cast<double>(tl.t1 - originT_);
            const double x2 = static_cast<double>(tl.t2 - originT_);
            if (x2 <= x1) continue;
            if (x2 < xMin || x1 > xMax) continue;
            const ImVec4 col = tl.support ? p.buyGreen : p.accentRed;
            const ImVec2 a = ImPlot::PlotToPixels(x1, tl.p1);
            const ImVec2 b = ImPlot::PlotToPixels(x2, tl.p2);
            dl->AddLine(a, b, ToU32(WithAlpha(col, 0.62f)), 1.6f);
            if (x2 >= xMin && x2 <= xMax) {
                const std::string tag = tl.support ? "S trend" : "R trend";
                DrawTextAt(dl, ctx_->monoFont, 11.0f, ImVec2(b.x + 4.0f, b.y - 14.0f), ToU32(WithAlpha(col, 0.85f)), tag);
            }
        }
        ImPlot::PopPlotClipRect();
    }

    // 9) Last price label
    if (!displayBars_.empty()) {
        const Candle& lastBar = displayBars_.back();
        if (lastBar.t >= originT_ + static_cast<int64_t>(xMin) && lastBar.t <= originT_ + static_cast<int64_t>(xMax)) {
            const ImVec2 lp = ImPlot::PlotToPixels(static_cast<double>(lastBar.t - originT_), lastBar.c);
            ImPlot::PushPlotClipRect();
            dl->AddCircleFilled(lp, 3.2f, ToU32(p.textPrimary));
            char buf[48];
            std::snprintf(buf, sizeof(buf), "%.2f", lastBar.c);
            DrawTextAt(dl, ctx_->monoBoldFont ? ctx_->monoBoldFont : ctx_->monoFont, 12.0f,
                       ImVec2(lp.x + 7.0f, lp.y - 8.0f), ToU32(p.textPrimary), buf);
            ImPlot::PopPlotClipRect();
        }
    }

    // 10) Replay badge
    if (replay_) {
        const std::string tag = replayPlaying_ ? "REPLAY 10x" : "REPLAY PAUSED";
        const ImVec2 ts = ImGui::CalcTextSize(tag.c_str());
        const ImVec2 bp(plotPos.x + 10.0f, plotPos.y + 8.0f);
        dl->AddRectFilled(bp, ImVec2(bp.x + ts.x + 16.0f, bp.y + ts.y + 8.0f), ToU32(WithAlpha(p.accentRed, 0.35f)), 6.0f);
        dl->AddRect(bp, ImVec2(bp.x + ts.x + 16.0f, bp.y + ts.y + 8.0f), ToU32(WithAlpha(p.accentRed, 0.9f)), 6.0f);
        DrawTextAt(dl, ctx_->boldFont, 12.5f, ImVec2(bp.x + 8.0f, bp.y + 3.0f), ToU32(p.textPrimary), tag);
    }

    ImPlot::EndPlot();
}

void ChartView::drawIndicators(float dt, float totalIndicatorHeight) {
    if (!ctx_ || !ctx_->theme) return;
    const bool showR = showRsi_;
    const bool showM = showMacd_;
    if (!showR && !showM) return;
    const ThemePalette& p = ctx_->theme->palette();
    const double xMin = static_cast<double>(viewStart_.value);
    const double xMax = xMin + std::max(6.0, static_cast<double>(viewCount_.value));
    const int panels = (showR ? 1 : 0) + (showM ? 1 : 0);
    const float eachH = std::max(60.0f, (totalIndicatorHeight - static_cast<float>(panels - 1) * 4.0f) / static_cast<float>(panels));
    const int nPts = static_cast<int>(std::min(xs_.size(), overlay_.rsi.size()));

    if (showR) {
        const ImPlotFlags fl = ImPlotFlags_NoTitle | ImPlotFlags_NoLegend | ImPlotFlags_NoMenus |
                               ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText | ImPlotFlags_NoInputs;
        if (ImPlot::BeginPlot("##RSI14", ImVec2(-1, eachH), fl)) {
            ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoLabel, ImPlotAxisFlags_NoLabel);
            ImPlot::SetupAxisLimits(ImAxis_X1, xMin, xMax, ImPlotCond_Always);
            ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, 100.0, ImPlotCond_Always);
            ImPlot::SetupFinish();
            const double refs[2] = { 30.0, 70.0 };
            ImPlot::PushStyleColor(ImPlotCol_Line, WithAlpha(p.cautionAmber, 0.45f));
            ImPlot::PlotInfLines("##rsiRefs", refs, 2, ImPlotInfLinesFlags_Horizontal);
            ImPlot::PopStyleColor();
            if (nPts >= 2) {
                ImPlot::PushStyleColor(ImPlotCol_Line, p.primaryPurple);
                ImPlot::PlotLine("RSI 14", xs_.data(), overlay_.rsi.data(), nPts);
                ImPlot::PopStyleColor();
            }
            const ImVec2 pp = ImPlot::GetPlotPos();
            ImDrawList* dl = ImPlot::GetPlotDrawList();
            DrawTextAt(dl, ctx_->monoFont, 11.0f, ImVec2(pp.x + 8.0f, pp.y + 4.0f), ToU32(p.textMuted),
                       "RSI(14)  " + std::string(nPts > 0 ? std::to_string(static_cast<int>(std::lround(overlay_.rsi.back()))) : "--"));
            ImPlot::EndPlot();
        }
    }
    if (showM) {
        double yMin = 0.0, yMax = 0.0;
        bool any = false;
        const int nm = static_cast<int>(std::min(xs_.size(), overlay_.macd.size()));
        for (int i = 0; i < nm; ++i) {
            const double m = overlay_.macd[static_cast<size_t>(i)];
            const double s = (static_cast<size_t>(i) < overlay_.macdSignal.size()) ? overlay_.macdSignal[static_cast<size_t>(i)] : m;
            const double h = (static_cast<size_t>(i) < overlay_.macdHist.size()) ? overlay_.macdHist[static_cast<size_t>(i)] : 0.0;
            const double mn = std::min({ m, s, h });
            const double mx = std::max({ m, s, h });
            if (!any) { yMin = mn; yMax = mx; any = true; }
            else { yMin = std::min(yMin, mn); yMax = std::max(yMax, mx); }
        }
        if (!any) { yMin = -1.0; yMax = 1.0; }
        const double pad = std::max(0.1, (yMax - yMin) * 0.12);
        yMin -= pad; yMax += pad;
        const ImPlotFlags fl = ImPlotFlags_NoTitle | ImPlotFlags_NoLegend | ImPlotFlags_NoMenus |
                               ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText | ImPlotFlags_NoInputs;
        if (ImPlot::BeginPlot("##MACD", ImVec2(-1, eachH), fl)) {
            ImPlot::SetupAxes(nullptr, nullptr, ImPlotAxisFlags_NoLabel, ImPlotAxisFlags_NoLabel);
            ImPlot::SetupAxisLimits(ImAxis_X1, xMin, xMax, ImPlotCond_Always);
            ImPlot::SetupAxisLimits(ImAxis_Y1, yMin, yMax, ImPlotCond_Always);
            ImPlot::SetupFinish();
            if (nm >= 2) {
                const double tfSec = static_cast<double>(App::timeframeSeconds(tf_));
                ImPlot::PushStyleColor(ImPlotCol_Fill, WithAlpha(p.primaryPurple, 0.40f));
                ImPlot::PlotBars("MACD Hist", xs_.data(), overlay_.macdHist.data(), nm, tfSec * 0.62);
                ImPlot::PopStyleColor();
                ImPlot::PushStyleColor(ImPlotCol_Line, p.primaryPurple);
                ImPlot::PlotLine("MACD", xs_.data(), overlay_.macd.data(), nm);
                ImPlot::PopStyleColor();
                if (overlay_.macdSignal.size() == xs_.size()) {
                    ImPlot::PushStyleColor(ImPlotCol_Line, p.cautionAmber);
                    ImPlot::PlotLine("Signal", xs_.data(), overlay_.macdSignal.data(), nm);
                    ImPlot::PopStyleColor();
                }
            }
            const ImVec2 pp = ImPlot::GetPlotPos();
            ImDrawList* dl = ImPlot::GetPlotDrawList();
            DrawTextAt(dl, ctx_->monoFont, 11.0f, ImVec2(pp.x + 8.0f, pp.y + 4.0f), ToU32(p.textMuted),
                       "MACD(12,26,9)  " + std::string(overlay_.macd.empty() ? "--" : std::to_string(overlay_.macd.back()).substr(0, 6)));
            ImPlot::EndPlot();
        }
    }
}

void ChartView::draw(float dt) {
    if (!ctx_ || !ctx_->state || !ctx_->theme) return;
    AppState& st = *ctx_->state;

    // 10x replay cursor advance
    if (replay_ && replayPlaying_) {
        const int64_t now = App::nowMs();
        const double dtSec = std::clamp(static_cast<double>(now - replayLastTickMs_) / 1000.0, 0.0, 0.5);
        replayLastTickMs_ = now;
        replayCursor_ += dtSec * 10.0; // 10x historical speed
        const double maxCursor = !bars_.empty() ? static_cast<double>(bars_.back().t) : replayCursor_;
        if (replayCursor_ >= maxCursor) {
            replayCursor_ = maxCursor;
            replayPlaying_ = false;
        }
        const int64_t tfSec = App::timeframeSeconds(tf_);
        const int64_t bucket = static_cast<int64_t>(std::floor(replayCursor_)) / std::max<int64_t>(1, tfSec);
        if (bucket != lastReplayBucket_ || now - lastReplayRefreshMs_ >= 250) {
            lastReplayBucket_ = bucket;
            lastReplayRefreshMs_ = now;
            refreshData(true);
        }
    }

    refreshData(false);

    drawToolbar(dt);
    const float availW = ImGui::GetContentRegionAvail().x;
    const float availH = ImGui::GetContentRegionAvail().y;
    const float indicatorH = (showRsi_ ? 82.0f : 0.0f) + (showMacd_ ? 82.0f : 0.0f) + ((showRsi_ || showMacd_) ? 4.0f : 0.0f);
    const float priceH = std::max(160.0f, availH - indicatorH);
    drawPriceChart(dt, ImVec2(availW, priceH));
    if (showRsi_ || showMacd_) {
        drawIndicators(dt, indicatorH);
    }
}

} // namespace XenosAI::UI
