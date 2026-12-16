#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "app/AppState.hpp"
#include "app/ThemeEngine.hpp"

namespace XenosAI::UI {

using App::SpringFloat;

class SetupWizard {
public:
    explicit SetupWizard(App::AppContext* ctx);
    ~SetupWizard() = default;

    void draw(float dt);
    bool consumeGoToTerminal();

private:
    App::AppContext* ctx_ = nullptr;

    int step_ = 0;
    SpringFloat stepAnim_;
    SpringFloat contentFade_;
    bool goToTerminal_ = false;

    std::array<char, 256> apiKeyBuf_{};
    std::array<char, 16384> pemBuf_{};
    std::array<char, 256> baseUrlBuf_{};
    bool showPem_ = false;

    float floorInput_ = 5.0f;
    bool smartMode_ = true;

    bool testOk_ = false;
    std::string testMessage_;
    int64_t lastTestMs_ = 0;

    bool shortcutCreated_ = false;
    std::string shortcutMessage_;
    int64_t lastShortcutMs_ = 0;

    std::string saveMessage_;
    bool saveOk_ = false;
    int64_t lastSaveMs_ = 0;

    std::array<bool, 6> walkthrough_{ false, false, false, false, false, false };

    void applyBuffersToConfig();
    bool saveCurrentConfig(std::string* error);
    void drawHeader(const App::ThemePalette& p);
    void drawStepper(const App::ThemePalette& p, float dt);
    void drawStepShortcut(const App::ThemePalette& p);
    void drawStepKeys(const App::ThemePalette& p);
    void drawStepGuardrails(const App::ThemePalette& p);
    void drawStepWalkthrough(const App::ThemePalette& p);
};

} // namespace XenosAI::UI
