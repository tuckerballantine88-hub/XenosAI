#pragma once

#include <array>
#include <cmath>

#include "imgui.h"

namespace XenosAI::App {

struct SpringFloat {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;
    float stiffness = 190.0f;
    float damping = 24.0f;

    SpringFloat() = default;
    explicit SpringFloat(float initial) : value(initial), target(initial) {}

    void snapTo(float v) {
        value = v;
        target = v;
        velocity = 0.0f;
    }

    void setTarget(float v) { target = v; }

    float update(float dt, bool animationsEnabled) {
        if (!animationsEnabled || dt <= 0.0f) {
            value = target;
            velocity = 0.0f;
            return value;
        }
        // Sub-step for stability at low frame rates.
        int steps = 1;
        float remaining = dt;
        const float maxStep = 1.0f / 120.0f;
        if (remaining > maxStep) steps = static_cast<int>(remaining / maxStep) + 1;
        const float h = remaining / static_cast<float>(steps);
        for (int i = 0; i < steps; ++i) {
            const float accel = -stiffness * (value - target) - damping * velocity;
            velocity += accel * h;
            value += velocity * h;
        }
        return value;
    }
};

inline float expoApproach(float current, float target, float rate, float dt) {
    if (dt <= 0.0f) return current;
    const float alpha = 1.0f - std::exp(-rate * dt);
    return current + (target - current) * alpha;
}

struct SpringColor {
    SpringFloat r, g, b, a;

    SpringColor() = default;
    explicit SpringColor(const ImVec4& c) { snapTo(c); }

    void snapTo(const ImVec4& c) {
        r.snapTo(c.x);
        g.snapTo(c.y);
        b.snapTo(c.z);
        a.snapTo(c.w);
    }

    void setTarget(const ImVec4& c) {
        r.setTarget(c.x);
        g.setTarget(c.y);
        b.setTarget(c.z);
        a.setTarget(c.w);
    }

    ImVec4 update(float dt, bool animationsEnabled) {
        return ImVec4(
            r.update(dt, animationsEnabled),
            g.update(dt, animationsEnabled),
            b.update(dt, animationsEnabled),
            a.update(dt, animationsEnabled));
    }

    ImVec4 value() const { return ImVec4(r.value, g.value, b.value, a.value); }
};

inline ImVec4 WithAlpha(const ImVec4& c, float alpha) { return ImVec4(c.x, c.y, c.z, alpha); }

inline ImU32 ToU32(const ImVec4& c) {
    return IM_COL32(
        static_cast<int>(c.x * 255.0f + 0.5f),
        static_cast<int>(c.y * 255.0f + 0.5f),
        static_cast<int>(c.z * 255.0f + 0.5f),
        static_cast<int>(c.w * 255.0f + 0.5f));
}

inline ImVec4 HexColor(unsigned int hex, float alpha = 1.0f) {
    return ImVec4(
        static_cast<float>((hex >> 16) & 0xFF) / 255.0f,
        static_cast<float>((hex >> 8) & 0xFF) / 255.0f,
        static_cast<float>(hex & 0xFF) / 255.0f,
        alpha);
}

struct ThemePalette {
    ImVec4 windowBg;
    ImVec4 cardBg;
    ImVec4 elevatedBg;
    ImVec4 border;
    ImVec4 primaryPurple;
    ImVec4 accentRed;
    ImVec4 textPrimary;
    ImVec4 textMuted;
    ImVec4 buyGreen;
    ImVec4 cautionAmber;
};

class ThemeEngine {
public:
    ThemeEngine();

    void setDark(bool dark, bool instant = false);
    void toggleDark(bool instant = false);
    bool isDarkTarget() const { return darkTarget_; }

    void update(float dt, bool animationsEnabled);
    void applyStyle();

    const ThemePalette& palette() const { return current_; }
    const ThemePalette& darkPalette() const { return dark_; }
    const ThemePalette& lightPalette() const { return light_; }

    // Animated global spring progress: 0 = dark, 1 = light.
    float blend() const { return darkMix_.value; }

private:
    enum Token : int {
        T_WindowBg = 0,
        T_CardBg,
        T_ElevatedBg,
        T_Border,
        T_PrimaryPurple,
        T_AccentRed,
        T_TextPrimary,
        T_TextMuted,
        T_BuyGreen,
        T_CautionAmber,
        T_Count
    };

    ThemePalette dark_;
    ThemePalette light_;
    ThemePalette current_;
    std::array<SpringColor, T_Count> springs_;
    SpringFloat darkMix_;
    bool darkTarget_ = true;

    static ThemePalette makeDark();
    static ThemePalette makeLight();
    static std::array<ImVec4, T_Count> flatten(const ThemePalette& p);
    void readPalette(const std::array<SpringColor, T_Count>& springs, ThemePalette& out) const;
};

} // namespace XenosAI::App
