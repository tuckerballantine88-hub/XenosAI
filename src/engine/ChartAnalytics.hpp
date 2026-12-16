#pragma once

#include <cstdint>
#include <vector>

#include "app/AppState.hpp"

namespace XenosAI::Engine {

struct AutoTrendLine {
    int64_t t1 = 0;
    int64_t t2 = 0;
    double p1 = 0.0;
    double p2 = 0.0;
    bool support = true;
    double strength = 0.0;
};

struct ChartAnalyticsSnapshot {
    std::vector<double> ema9;
    std::vector<double> ema21;
    std::vector<double> bbUpper;
    std::vector<double> bbMid;
    std::vector<double> bbLower;
    std::vector<double> rsi;
    std::vector<double> macd;
    std::vector<double> macdSignal;
    std::vector<double> macdHist;
    std::vector<double> atr;
    std::vector<App::SrZone> zones;
    std::vector<AutoTrendLine> trendlines;

    double ema9Last = 0.0;
    double ema21Last = 0.0;
    double rsiLast = 50.0;
    double macdLast = 0.0;
    double macdSignalLast = 0.0;
    double macdHistLast = 0.0;
    double bbMidLast = 0.0;
    double bbUpperLast = 0.0;
    double bbLowerLast = 0.0;
    double atrLast = 0.0;
    double atrBaseline = 0.0;
    double atrRatio = 1.0;
    bool hasAtr = false;
    bool volShock = false;
    bool valid = false;
    size_t bars = 0;
    App::Timeframe timeframe = App::Timeframe::M1;
};

class ChartAnalytics {
public:
    // Fills out with overlays aligned to `candles` (same length for indicator arrays).
    void compute(const std::vector<App::Candle>& candles,
                 App::Timeframe tf,
                 ChartAnalyticsSnapshot& out,
                 bool includeZones = true,
                 bool includeTrendlines = true) const;

    // Annualized realized volatility from 1-minute closes over the last `minutes` returns.
    static double realizedVolAnnualized(const std::vector<App::Candle>& candles1m, int minutes);

private:
    static void computeSrZones(const std::vector<App::Candle>& candles,
                               App::Timeframe tf,
                               std::vector<App::SrZone>& outZones);
    static void computeTrendlines(const std::vector<App::Candle>& candles,
                                  std::vector<AutoTrendLine>& outLines);
};

} // namespace XenosAI::Engine
