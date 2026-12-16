#pragma once

#include <cstdint>
#include <vector>

#include "app/AppState.hpp"
#include "app/ThemeEngine.hpp"

namespace XenosAI::UI {

using App::SpringFloat;

class StatsView {
public:
    explicit StatsView(App::AppContext* ctx);
    ~StatsView() = default;

    void draw(float dt);

private:
    struct Computed {
        int resolved = 0;
        int wins = 0;
        int losses = 0;
        int streak = 0;
        bool streakWin = false;
        double accuracy = 0.0;

        int resolvedA = 0;
        int winsA = 0;
        double accuracyA = 0.0;
        int resolvedB = 0;
        int winsB = 0;
        double accuracyB = 0.0;
        int resolvedSmart = 0;
        int winsSmart = 0;
        double accuracySmart = 0.0;
        int resolvedNonSmart = 0;
        int winsNonSmart = 0;

        double realized = 0.0;
        double unrealized = 0.0;
        double equity = 0.0;
        double cash = 0.0;

        double takerFees = 0.0;
        double makerFees = 0.0;
        double makerSavings = 0.0;
        int takerFills = 0;
        int makerFills = 0;
        double makerShare = 0.0;
    };

    App::AppContext* ctx_ = nullptr;

    std::vector<App::TradeCallout> callouts_;
    std::vector<App::Fill> fills_;
    std::vector<App::Position> positions_;
    std::vector<App::EquityPoint> equity_;
    App::WalkForwardReport wf_;
    App::BalanceSnapshot balance_;

    std::vector<double> eqX_;
    std::vector<double> eqY_;
    std::vector<double> eqRealY_;
    std::vector<double> eqUnrealY_;

    uint64_t lastRevision_ = 0;
    int64_t lastCopyMs_ = 0;
    uint64_t lastChartSizeKey_ = 0;
    Computed comp_;

    SpringFloat realizedAnim_;
    SpringFloat unrealizedAnim_;
    SpringFloat equityAnim_;
    SpringFloat accuracyAnim_;
    SpringFloat tabAnim_;

    int statsTab_ = 0;

    void refreshSnapshot();
    void computeStats();
    void rebuildChartArrays();
    void drawKpiCards(const App::ThemePalette& p, float dt);
    void drawPnlCurve(const App::ThemePalette& p);
    void drawLeakAndWalkForward(const App::ThemePalette& p);
    void drawPositionsAndLog(const App::ThemePalette& p, float dt);
};

} // namespace XenosAI::UI
