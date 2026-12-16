#include "engine/ChartAnalytics.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace XenosAI::Engine {

using App::Candle;
using App::SrZone;
using App::Timeframe;

namespace {

struct Pivot {
    int idx = 0;
    int64_t t = 0;
    double price = 0.0;
};

double emaStep(double prev, double close, int period) {
    const double k = 2.0 / (static_cast<double>(period) + 1.0);
    return close * k + prev * (1.0 - k);
}

} // namespace

double ChartAnalytics::realizedVolAnnualized(const std::vector<Candle>& candles1m, int minutes) {
    if (candles1m.size() < 4 || minutes < 2) return 0.0;
    const size_t take = std::min(candles1m.size(), static_cast<size_t>(minutes) + 1);
    const size_t start = candles1m.size() - take;
    std::vector<double> rets;
    rets.reserve(take - 1);
    for (size_t i = start + 1; i < candles1m.size(); ++i) {
        const double a = candles1m[i - 1].c;
        const double b = candles1m[i].c;
        if (a > 0.0 && b > 0.0) rets.push_back(std::log(b / a));
    }
    if (rets.size() < 2) return 0.0;
    double mean = 0.0;
    for (double r : rets) mean += r;
    mean /= static_cast<double>(rets.size());
    double var = 0.0;
    for (double r : rets) {
        const double d = r - mean;
        var += d * d;
    }
    var /= static_cast<double>(rets.size() - 1);
    const double sd = std::sqrt(std::max(0.0, var));
    // 365 days * 24h * 60m = 525,600 one-minute intervals per year.
    return sd * std::sqrt(525600.0);
}

void ChartAnalytics::computeSrZones(const std::vector<Candle>& candles, Timeframe tf, std::vector<SrZone>& outZones) {
    outZones.clear();
    const int n = static_cast<int>(candles.size());
    if (n < 8) return;

    const int work = std::min(n, tf == Timeframe::M1 ? 2400 : 1600);
    const int begin = n - work;
    const int w = std::max(2, std::min(7, work / 45));
    const std::string source = App::timeframeLabel(tf);

    std::vector<Pivot> highs;
    std::vector<Pivot> lows;
    highs.reserve(static_cast<size_t>(work / 4 + 8));
    lows.reserve(static_cast<size_t>(work / 4 + 8));

    for (int i = begin + w; i < n - w; ++i) {
        bool isHigh = true;
        bool isLow = true;
        for (int j = i - w; j <= i + w; ++j) {
            if (j == i) continue;
            if (candles[static_cast<size_t>(j)].h >= candles[static_cast<size_t>(i)].h) isHigh = false;
            if (candles[static_cast<size_t>(j)].l <= candles[static_cast<size_t>(i)].l) isLow = false;
            if (!isHigh && !isLow) break;
        }
        if (isHigh) highs.push_back(Pivot{ i, candles[static_cast<size_t>(i)].t, candles[static_cast<size_t>(i)].h });
        if (isLow) lows.push_back(Pivot{ i, candles[static_cast<size_t>(i)].t, candles[static_cast<size_t>(i)].l });
    }

    struct Cluster {
        SrZone zone;
        int lastIdx = 0;
    };
    std::vector<Cluster> clusters;
    clusters.reserve(32);

    auto addPivot = [&](const Pivot& p) {
        const double pad = std::max(8.0, p.price * 0.00045);
        const double tol = std::max(16.0, p.price * 0.00085);
        Cluster* best = nullptr;
        double bestDist = 1.0e18;
        for (auto& cl : clusters) {
            const double dist = std::fabs(cl.zone.mid - p.price);
            if (dist <= tol && dist < bestDist) {
                bestDist = dist;
                best = &cl;
            }
        }
        if (!best) {
            Cluster cl;
            cl.zone.low = p.price - pad;
            cl.zone.high = p.price + pad;
            cl.zone.mid = p.price;
            cl.zone.touches = 1;
            cl.zone.source = source;
            cl.lastIdx = p.idx;
            clusters.push_back(std::move(cl));
        } else {
            const int oldTouches = best->zone.touches;
            best->zone.mid = (best->zone.mid * static_cast<double>(oldTouches) + p.price) / static_cast<double>(oldTouches + 1);
            best->zone.low = std::min(best->zone.low, p.price - pad);
            best->zone.high = std::max(best->zone.high, p.price + pad);
            best->zone.touches = oldTouches + 1;
            best->lastIdx = std::max(best->lastIdx, p.idx);
        }
    };

    for (const auto& p : highs) addPivot(p);
    for (const auto& p : lows) addPivot(p);

    std::sort(clusters.begin(), clusters.end(), [](const Cluster& a, const Cluster& b) {
        if (a.zone.touches != b.zone.touches) return a.zone.touches > b.zone.touches;
        return a.lastIdx > b.lastIdx;
    });

    const size_t maxZones = std::min<size_t>(clusters.size(), 8);
    for (size_t i = 0; i < maxZones; ++i) outZones.push_back(clusters[i].zone);

    if (outZones.empty()) {
        // Very short history fallback: last local high/low become provisional zones.
        double hi = -1.0e18, lo = 1.0e18;
        const int from = std::max(0, n - 30);
        for (int i = from; i < n; ++i) {
            hi = std::max(hi, candles[static_cast<size_t>(i)].h);
            lo = std::min(lo, candles[static_cast<size_t>(i)].l);
        }
        if (hi > lo) {
            SrZone z;
            const double pad = std::max(8.0, hi * 0.0004);
            z.low = hi - pad; z.high = hi + pad; z.mid = hi; z.touches = 1; z.source = source;
            outZones.push_back(z);
            z.low = lo - pad; z.high = lo + pad; z.mid = lo;
            outZones.push_back(z);
        }
    }
}

void ChartAnalytics::computeTrendlines(const std::vector<Candle>& candles, std::vector<AutoTrendLine>& outLines) {
    outLines.clear();
    const int n = static_cast<int>(candles.size());
    if (n < 12) return;
    const int work = std::min(n, 800);
    const int begin = n - work;
    const int w = std::max(2, std::min(6, work / 50));

    std::vector<Pivot> highs;
    std::vector<Pivot> lows;
    highs.reserve(static_cast<size_t>(work / 8 + 8));
    lows.reserve(static_cast<size_t>(work / 8 + 8));
    for (int i = begin + w; i < n - w; ++i) {
        bool isHigh = true;
        bool isLow = true;
        for (int j = i - w; j <= i + w; ++j) {
            if (j == i) continue;
            if (candles[static_cast<size_t>(j)].h >= candles[static_cast<size_t>(i)].h) isHigh = false;
            if (candles[static_cast<size_t>(j)].l <= candles[static_cast<size_t>(i)].l) isLow = false;
            if (!isHigh && !isLow) break;
        }
        if (isHigh) highs.push_back(Pivot{ i, candles[static_cast<size_t>(i)].t, candles[static_cast<size_t>(i)].h });
        if (isLow) lows.push_back(Pivot{ i, candles[static_cast<size_t>(i)].t, candles[static_cast<size_t>(i)].l });
    }

    auto findBest = [&](const std::vector<Pivot>& pivots, bool resistance, AutoTrendLine& out) -> bool {
        if (pivots.size() < 2) return false;
        const int m = static_cast<int>(pivots.size());
        const int first = std::max(0, m - 8);
        bool found = false;
        double bestScore = -1.0e18;
        const int64_t lastT = candles.back().t;

        for (int a = first; a < m - 1; ++a) {
            for (int b = a + 1; b < m; ++b) {
                const Pivot& pa = pivots[static_cast<size_t>(a)];
                const Pivot& pb = pivots[static_cast<size_t>(b)];
                if (pb.t <= pa.t) continue;
                const double slope = (pb.price - pa.price) / static_cast<double>(pb.t - pa.t);
                const double tol = std::max(14.0, pa.price * 0.0011);
                int touches = 0;
                int violations = 0;
                for (int k = pa.idx; k < n; ++k) {
                    const double line = pa.price + slope * static_cast<double>(candles[static_cast<size_t>(k)].t - pa.t);
                    const double h = candles[static_cast<size_t>(k)].h;
                    const double l = candles[static_cast<size_t>(k)].l;
                    if (resistance) {
                        if (h > line + tol) ++violations;
                        if (std::fabs(h - line) <= tol) ++touches;
                    } else {
                        if (l < line - tol) ++violations;
                        if (std::fabs(l - line) <= tol) ++touches;
                    }
                }
                const double score = static_cast<double>(touches) * 2.0 - static_cast<double>(violations) * 3.5 -
                                     static_cast<double>(m - 1 - b) * 0.35;
                if (!found || score > bestScore) {
                    found = true;
                    bestScore = score;
                    out.t1 = pa.t;
                    out.p1 = pa.price;
                    out.t2 = lastT;
                    out.p2 = (lastT == pa.t) ? pa.price : (pa.price + slope * static_cast<double>(lastT - pa.t));
                    out.support = !resistance;
                    out.strength = std::max(0.0, static_cast<double>(touches - violations));
                }
            }
        }
        return found;
    };

    AutoTrendLine line;
    if (findBest(highs, true, line)) outLines.push_back(line);
    if (findBest(lows, false, line)) outLines.push_back(line);
}

void ChartAnalytics::compute(const std::vector<Candle>& candles,
                             Timeframe tf,
                             ChartAnalyticsSnapshot& out,
                             bool includeZones,
                             bool includeTrendlines) const {
    const size_t n = candles.size();
    out.timeframe = tf;
    out.bars = n;
    out.valid = n >= 2;
    out.ema9.resize(n);
    out.ema21.resize(n);
    out.bbUpper.resize(n);
    out.bbMid.resize(n);
    out.bbLower.resize(n);
    out.rsi.resize(n);
    out.macd.resize(n);
    out.macdSignal.resize(n);
    out.macdHist.resize(n);
    out.atr.resize(n);
    out.zones.clear();
    out.trendlines.clear();

    if (n == 0) {
        out.ema9Last = out.ema21Last = 0.0;
        out.rsiLast = 50.0;
        out.macdLast = out.macdSignalLast = out.macdHistLast = 0.0;
        out.bbMidLast = out.bbUpperLast = out.bbLowerLast = 0.0;
        out.atrLast = out.atrBaseline = 0.0;
        out.atrRatio = 1.0;
        out.hasAtr = false;
        out.volShock = false;
        return;
    }

    // EMA(9), EMA(21)
    out.ema9[0] = candles[0].c;
    out.ema21[0] = candles[0].c;
    for (size_t i = 1; i < n; ++i) {
        out.ema9[i] = emaStep(out.ema9[i - 1], candles[i].c, 9);
        out.ema21[i] = emaStep(out.ema21[i - 1], candles[i].c, 21);
    }

    // Bollinger Bands (20, 2)
    double sum = 0.0;
    double sumSq = 0.0;
    for (size_t i = 0; i < n; ++i) {
        sum += candles[i].c;
        sumSq += candles[i].c * candles[i].c;
        if (i >= 20) {
            sum -= candles[i - 20].c;
            sumSq -= candles[i - 20].c * candles[i - 20].c;
        }
        const double cnt = static_cast<double>(std::min<size_t>(i + 1, 20));
        const double mean = sum / cnt;
        const double var = std::max(0.0, sumSq / cnt - mean * mean);
        const double sd = std::sqrt(var);
        out.bbMid[i] = mean;
        out.bbUpper[i] = mean + 2.0 * sd;
        out.bbLower[i] = mean - 2.0 * sd;
    }

    // RSI(14), Wilder smoothing
    double avgGain = 0.0;
    double avgLoss = 0.0;
    for (size_t i = 0; i < n; ++i) {
        if (i == 0) {
            out.rsi[i] = 50.0;
            continue;
        }
        const double diff = candles[i].c - candles[i - 1].c;
        const double gain = std::max(0.0, diff);
        const double loss = std::max(0.0, -diff);
        if (i <= 14) {
            avgGain += gain;
            avgLoss += loss;
            if (i < 14) {
                out.rsi[i] = 50.0;
                continue;
            }
            avgGain /= 14.0;
            avgLoss /= 14.0;
        } else {
            avgGain = (avgGain * 13.0 + gain) / 14.0;
            avgLoss = (avgLoss * 13.0 + loss) / 14.0;
        }
        if (avgLoss <= 1e-12) out.rsi[i] = (avgGain > 1e-12) ? 100.0 : 50.0;
        else {
            const double rs = avgGain / avgLoss;
            out.rsi[i] = 100.0 - 100.0 / (1.0 + rs);
        }
    }

    // MACD(12, 26, 9)
    double ema12 = candles[0].c;
    double ema26 = candles[0].c;
    double signal = 0.0;
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) {
            ema12 = emaStep(ema12, candles[i].c, 12);
            ema26 = emaStep(ema26, candles[i].c, 26);
        }
        const double m = ema12 - ema26;
        out.macd[i] = m;
        signal = (i == 0) ? m : emaStep(signal, m, 9);
        out.macdSignal[i] = signal;
        out.macdHist[i] = m - signal;
    }

    // ATR(14), Wilder smoothing
    double atr = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double prevClose = (i > 0) ? candles[i - 1].c : candles[i].o;
        const double tr = std::max(candles[i].h - candles[i].l,
                                   std::max(std::fabs(candles[i].h - prevClose), std::fabs(candles[i].l - prevClose)));
        if (i == 0) atr = tr;
        else if (i < 14) atr = (atr * static_cast<double>(i) + tr) / static_cast<double>(i + 1);
        else atr = (atr * 13.0 + tr) / 14.0;
        out.atr[i] = atr;
    }

    out.ema9Last = out.ema9.back();
    out.ema21Last = out.ema21.back();
    out.rsiLast = out.rsi.back();
    out.macdLast = out.macd.back();
    out.macdSignalLast = out.macdSignal.back();
    out.macdHistLast = out.macdHist.back();
    out.bbMidLast = out.bbMid.back();
    out.bbUpperLast = out.bbUpper.back();
    out.bbLowerLast = out.bbLower.back();
    if (n >= 2) {
        out.hasAtr = true;
        out.atrLast = out.atr.back();
    } else {
        out.hasAtr = false;
        out.atrLast = 0.0;
    }

    if (n >= 2) {
        // Baseline ATR: mean of the prior 60 ATR values ending two bars back.
        const size_t lastBase = (n >= 3) ? (n - 2) : 0;
        const size_t firstBase = (lastBase > 60) ? (lastBase - 60) : 0;
        double bsum = 0.0;
        size_t bcount = 0;
        for (size_t i = firstBase; i <= lastBase && i < n; ++i) {
            bsum += out.atr[i];
            ++bcount;
        }
        out.atrBaseline = (bcount > 0) ? (bsum / static_cast<double>(bcount)) : out.atrLast;
        out.atrRatio = (out.atrBaseline > 1e-9) ? (out.atrLast / out.atrBaseline) : 1.0;
        out.volShock = out.atrRatio > 3.5;
    } else {
        out.atrBaseline = out.atrLast;
        out.atrRatio = 1.0;
        out.volShock = false;
    }

    if (includeZones) computeSrZones(candles, tf, out.zones);
    if (includeTrendlines) computeTrendlines(candles, out.trendlines);
}

} // namespace XenosAI::Engine
