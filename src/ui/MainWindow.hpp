#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "app/AppState.hpp"
#include "app/ThemeEngine.hpp"

namespace XenosAI::UI {

using App::SpringColor;
using App::SpringFloat;

class ChartView;
class CoachPanel;
class StatsView;
class SetupWizard;

void DrawBrandLogo(ImDrawList* drawList, ImVec2 topLeft, float size, ImTextureID texture);

class MainWindow {
public:
    explicit MainWindow(App::AppContext* ctx);
    ~MainWindow();

    void setHwnd(HWND hwnd);
    void init();
    void update(float dt);
    void draw(float dt);

    void requestTab(int tab);
    int activeTab() const { return activeTab_; }

private:
    enum class BannerTone { Offline, Setup, Wait, Bull, Bear, Caution, Danger };

    App::AppContext* ctx_ = nullptr;
    HWND hwnd_ = nullptr;

    std::unique_ptr<ChartView> chart_;
    std::unique_ptr<CoachPanel> coach_;
    std::unique_ptr<StatsView> stats_;
    std::unique_ptr<SetupWizard> wizard_;

    int activeTab_ = 0;
    int pendingTab_ = -1;
    float tabX_[3] = { 0.0f, 0.0f, 0.0f };
    float tabW_[3] = { 112.0f, 112.0f, 112.0f };

    SpringFloat tabIndicator_;
    SpringFloat contentFade_;
    SpringFloat autoTradeAnim_;
    SpringFloat smartModeAnim_;
    SpringFloat emergencyAnim_;
    SpringFloat toastAnim_;
    SpringColor bannerColor_;
    SpringColor bannerBorderColor_;
    BannerTone bannerTone_ = BannerTone::Setup;

    // UI-thread snapshots (pre-allocated; no per-frame heap growth)
    uint64_t lastDataRevision_ = 0;
    int64_t lastSnapshotMs_ = 0;
    int64_t lastAnimationPollMs_ = 0;
    App::Signal signalSnap_;
    App::BalanceSnapshot balanceSnap_;
    App::WalkForwardReport wfSnap_;
    std::array<App::WsStatus, App::kFeedCount> wsSnap_{};
    double spotSnap_ = 0.0;
    double avgSnap_ = 0.0;
    double latencySnap_ = 0.0;
    int64_t lastSpotUpdateMs_ = 0;
    bool hasSpotSnap_ = false;
    bool configuredSnap_ = false;
    bool connectedSnap_ = false;
    bool autoTradeSnap_ = false;
    bool smartModeSnap_ = false;
    bool emergencySnap_ = false;

    std::string noticeText_;
    std::string noticeLevel_;
    int64_t noticeUntil_ = 0;

    bool dwmInitialized_ = false;
    bool dwmDarkApplied_ = true;
    int64_t lastToastReadMs_ = 0;

    void switchTab(int tab);
    void refreshSnapshots(bool force);
    void applyDwmTheme(bool dark);
};

} // namespace XenosAI::UI
