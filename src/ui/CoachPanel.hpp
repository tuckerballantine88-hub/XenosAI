#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "app/AppState.hpp"
#include "app/ThemeEngine.hpp"

namespace XenosAI::UI {

using App::SpringColor;
using App::SpringFloat;

class CoachPanel {
public:
    explicit CoachPanel(App::AppContext* ctx);
    ~CoachPanel() = default;

    void draw(float dt);

private:
    App::AppContext* ctx_ = nullptr;

    App::Signal signal_;
    App::BalanceSnapshot balance_;
    App::MarketQuote selected_;
    App::OrderBook book_;
    App::FeeCache fees_;
    std::vector<App::Position> positions_;
    std::vector<App::MarketQuote> markets_;
    std::vector<App::ScanPick> picks_;

    bool hasSelected_ = false;
    bool hasBook_ = false;
    uint64_t lastRevision_ = 0;
    int64_t lastCopyMs_ = 0;

    int orderCount_ = 1;
    bool picksOpen_ = true;
    SpringFloat picksAnim_;
    SpringFloat gaugeAnim_;
    SpringColor gaugeColor_;

    std::string lastOrderMsg_;
    bool lastOrderOk_ = false;
    int64_t lastOrderMs_ = 0;

    void refreshSnapshot();
    void drawSignalCard(const App::ThemePalette& p);
    void drawGuide(const App::ThemePalette& p);
    void drawSettlementGauge(const App::ThemePalette& p, float dt);
    void drawOrderControls(const App::ThemePalette& p);
    void drawPicksDrawer(const App::ThemePalette& p, float dt);
    void selectMarket(const App::MarketQuote& m);
};

} // namespace XenosAI::UI
