#pragma once

#include <cstdint>
#include <vector>

#include "app/AppState.hpp"
#include "app/ThemeEngine.hpp"
#include "engine/ChartAnalytics.hpp"

namespace XenosAI::UI {

using App::SpringFloat;

class ChartView {
public:
    explicit ChartView(App::AppContext* ctx);
    ~ChartView() = default;

    void init();
    void draw(float dt);

    App::Timeframe timeframe() const { return tf_; }
    int64_t originTime() const { return originT_; }

private:
    App::AppContext* ctx_ = nullptr;

    App::Timeframe tf_ = App::Timeframe::M1;
    int64_t originT_ = 0;
    bool initializedView_ = false;
    App::Timeframe lastTf_ = App::Timeframe::M1;
    bool resetViewPending_ = false;

    SpringFloat viewStart_;
    SpringFloat viewCount_;
    SpringFloat yMinSpring_;
    SpringFloat yMaxSpring_;
    SpringFloat tfIndicator_;

    double targetStart_ = 0.0;
    double targetCount_ = 0.0;
    bool followLatest_ = true;
    double panVelocity_ = 0.0;
    int64_t lastDragMs_ = 0;
    bool dragging_ = false;

    std::vector<App::Candle> bars_;
    std::vector<App::Candle> displayBars_;
    Engine::ChartAnalyticsSnapshot overlay_;
    std::vector<double> xs_;
    std::vector<App::SrZone> srZones_;

    uint64_t lastChartRev_ = 0;
    uint64_t lastDataRev_ = 0;
    int64_t lastCopyMs_ = 0;
    int64_t lastSrCopyMs_ = 0;
    int64_t lastReplayRefreshMs_ = 0;
    int64_t lastReplayBucket_ = -1;

    bool hasSelected_ = false;
    App::MarketQuote selected_;

    double priorHigh_ = 0.0;
    double priorLow_ = 0.0;
    bool hasPrior_ = false;

    bool showTarget_ = true;
    bool showSpot_ = true;
    bool showAvg_ = true;
    bool showEma_ = true;
    bool showBB_ = false;
    bool showRsi_ = false;
    bool showMacd_ = false;
    bool showSr_ = true;
    bool showTrend_ = true;
    bool showPrior_ = true;

    bool replay_ = false;
    bool replayPlaying_ = false;
    double replayCursor_ = 0.0;
    int64_t replayLastTickMs_ = 0;

    void refreshData(bool force);
    void resetViewForTf();
    void clampTargets();
    void drawToolbar(float dt);
    void drawPriceChart(float dt, ImVec2 size);
    void drawIndicators(float dt, float totalIndicatorHeight);

    void setTimeframe(App::Timeframe tf);
    void toggleReplay();
};

} // namespace XenosAI::UI
