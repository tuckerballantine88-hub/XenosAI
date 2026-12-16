#include "app/ThemeEngine.hpp"

#include <cmath>

#include "implot.h"

namespace XenosAI::App {

ThemePalette ThemeEngine::makeDark() {
    ThemePalette p;
    p.windowBg = HexColor(0x0D0A14);
    p.cardBg = HexColor(0x161122);
    p.elevatedBg = HexColor(0x1E1730);
    p.border = HexColor(0x2E2147);
    p.primaryPurple = HexColor(0x9D4EDD);
    p.accentRed = HexColor(0xFF2E55);
    p.textPrimary = HexColor(0xF3EFFA);
    p.textMuted = HexColor(0x9E93B8);
    p.buyGreen = HexColor(0x00D68F);
    p.cautionAmber = HexColor(0xF59E0B);
    return p;
}

ThemePalette ThemeEngine::makeLight() {
    ThemePalette p;
    p.windowBg = HexColor(0xF6F3FA);
    p.cardBg = HexColor(0xFFFFFF);
    p.elevatedBg = HexColor(0xEFEAF6);
    p.border = HexColor(0xDDD3EC);
    p.primaryPurple = HexColor(0x7B2CBF);
    p.accentRed = HexColor(0xE11D48);
    p.textPrimary = HexColor(0x181226);
    p.textMuted = HexColor(0x64587C);
    p.buyGreen = HexColor(0x00D68F);
    p.cautionAmber = HexColor(0xF59E0B);
    return p;
}

std::array<ImVec4, ThemeEngine::T_Count> ThemeEngine::flatten(const ThemePalette& p) {
    return {
        p.windowBg, p.cardBg, p.elevatedBg, p.border, p.primaryPurple,
        p.accentRed, p.textPrimary, p.textMuted, p.buyGreen, p.cautionAmber
    };
}

ThemeEngine::ThemeEngine() {
    dark_ = makeDark();
    light_ = makeLight();
    current_ = dark_;
    const auto src = flatten(dark_);
    for (int i = 0; i < T_Count; ++i) {
        springs_[i].snapTo(src[i]);
        springs_[i].r.stiffness = 170.0f; springs_[i].r.damping = 24.0f;
        springs_[i].g.stiffness = 170.0f; springs_[i].g.damping = 24.0f;
        springs_[i].b.stiffness = 170.0f; springs_[i].b.damping = 24.0f;
        springs_[i].a.stiffness = 170.0f; springs_[i].a.damping = 24.0f;
    }
    darkMix_.snapTo(0.0f);
    darkTarget_ = true;
    applyStyle();
}

void ThemeEngine::readPalette(const std::array<SpringColor, T_Count>& springs, ThemePalette& out) const {
    out.windowBg = springs[T_WindowBg].value();
    out.cardBg = springs[T_CardBg].value();
    out.elevatedBg = springs[T_ElevatedBg].value();
    out.border = springs[T_Border].value();
    out.primaryPurple = springs[T_PrimaryPurple].value();
    out.accentRed = springs[T_AccentRed].value();
    out.textPrimary = springs[T_TextPrimary].value();
    out.textMuted = springs[T_TextMuted].value();
    out.buyGreen = springs[T_BuyGreen].value();
    out.cautionAmber = springs[T_CautionAmber].value();
}

void ThemeEngine::setDark(bool dark, bool instant) {
    darkTarget_ = dark;
    const auto target = flatten(dark ? dark_ : light_);
    if (instant) {
        for (int i = 0; i < T_Count; ++i) springs_[i].snapTo(target[i]);
        darkMix_.snapTo(dark ? 0.0f : 1.0f);
        readPalette(springs_, current_);
        applyStyle();
    } else {
        for (int i = 0; i < T_Count; ++i) springs_[i].setTarget(target[i]);
        darkMix_.setTarget(dark ? 0.0f : 1.0f);
    }
}

void ThemeEngine::toggleDark(bool instant) {
    setDark(!darkTarget_, instant);
}

void ThemeEngine::update(float dt, bool animationsEnabled) {
    for (int i = 0; i < T_Count; ++i) {
        springs_[i].update(dt, animationsEnabled);
    }
    darkMix_.update(dt, animationsEnabled);
    readPalette(springs_, current_);
    applyStyle();
}

void ThemeEngine::applyStyle() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 14.0f;
    st.ChildRounding = 12.0f;
    st.FrameRounding = 9.0f;
    st.PopupRounding = 12.0f;
    st.ScrollbarRounding = 10.0f;
    st.GrabRounding = 8.0f;
    st.TabRounding = 8.0f;
    st.WindowPadding = ImVec2(14.0f, 12.0f);
    st.FramePadding = ImVec2(10.0f, 7.0f);
    st.ItemSpacing = ImVec2(10.0f, 8.0f);
    st.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    st.CellPadding = ImVec2(8.0f, 6.0f);
    st.ScrollbarSize = 12.0f;
    st.GrabMinSize = 10.0f;
    st.WindowBorderSize = 1.0f;
    st.ChildBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.PopupBorderSize = 1.0f;

    const ThemePalette& p = current_;
    const bool dark = darkTarget_;

    auto col = [&](ImGuiCol idx, const ImVec4& c) { st.Colors[idx] = c; };
    col(ImGuiCol_Text, p.textPrimary);
    col(ImGuiCol_TextDisabled, p.textMuted);
    col(ImGuiCol_WindowBg, p.windowBg);
    col(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    col(ImGuiCol_PopupBg, p.elevatedBg);
    col(ImGuiCol_Border, p.border);
    col(ImGuiCol_BorderShadow, ImVec4(0, 0, 0, 0));
    col(ImGuiCol_FrameBg, p.elevatedBg);
    col(ImGuiCol_FrameBgHovered, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, dark ? 0.26f : 0.18f));
    col(ImGuiCol_FrameBgActive, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, dark ? 0.38f : 0.26f));
    col(ImGuiCol_TitleBg, p.cardBg);
    col(ImGuiCol_TitleBgActive, p.elevatedBg);
    col(ImGuiCol_TitleBgCollapsed, p.cardBg);
    col(ImGuiCol_MenuBarBg, p.cardBg);
    col(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0));
    col(ImGuiCol_ScrollbarGrab, WithAlpha(p.border, 0.95f));
    col(ImGuiCol_ScrollbarGrabHovered, WithAlpha(p.primaryPurple, 0.75f));
    col(ImGuiCol_ScrollbarGrabActive, p.primaryPurple);
    col(ImGuiCol_CheckMark, p.primaryPurple);
    col(ImGuiCol_SliderGrab, p.primaryPurple);
    col(ImGuiCol_SliderGrabActive, p.accentRed);
    col(ImGuiCol_Button, p.elevatedBg);
    col(ImGuiCol_ButtonHovered, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.30f));
    col(ImGuiCol_ButtonActive, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.46f));
    col(ImGuiCol_Header, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, dark ? 0.24f : 0.16f));
    col(ImGuiCol_HeaderHovered, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, dark ? 0.34f : 0.24f));
    col(ImGuiCol_HeaderActive, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.48f));
    col(ImGuiCol_Separator, p.border);
    col(ImGuiCol_SeparatorHovered, p.primaryPurple);
    col(ImGuiCol_SeparatorActive, p.accentRed);
    col(ImGuiCol_ResizeGrip, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.15f));
    col(ImGuiCol_ResizeGripHovered, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.45f));
    col(ImGuiCol_ResizeGripActive, p.accentRed);
    col(ImGuiCol_Tab, p.elevatedBg);
    col(ImGuiCol_TabHovered, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.36f));
    col(ImGuiCol_TabSelected, ImVec4(p.primaryPurple.x, p.primaryPurple.y, p.primaryPurple.z, 0.42f));
    col(ImGuiCol_TabSelectedOverline, p.primaryPurple);
    col(ImGuiCol_TabDimmed, p.cardBg);
    col(ImGuiCol_TabDimmedSelected, p.elevatedBg);
    col(ImGuiCol_TableHeaderBg, p.elevatedBg);
    col(ImGuiCol_TableBorderStrong, p.border);
    col(ImGuiCol_TableBorderLight, WithAlpha(p.border, 0.55f));
    col(ImGuiCol_TableRowBg, ImVec4(0, 0, 0, 0));
    col(ImGuiCol_TableRowBgAlt, dark ? ImVec4(1, 1, 1, 0.025f) : ImVec4(0, 0, 0, 0.025f));
    col(ImGuiCol_PlotLines, p.primaryPurple);
    col(ImGuiCol_PlotLinesHovered, p.accentRed);
    col(ImGuiCol_PlotHistogram, p.buyGreen);
    col(ImGuiCol_PlotHistogramHovered, p.cautionAmber);
    col(ImGuiCol_NavCursor, p.primaryPurple);
    col(ImGuiCol_ModalWindowDimBg, ImVec4(0, 0, 0, 0.55f));

    // ImPlot theme tokens
    if (dark) ImPlot::StyleColorsDark(); else ImPlot::StyleColorsLight();
    ImPlotStyle& ps = ImPlot::GetStyle();
    ps.PlotPadding = ImVec2(10.0f, 10.0f);
    ps.LabelPadding = ImVec2(6.0f, 4.0f);
    ps.LegendPadding = ImVec2(8.0f, 6.0f);
    ps.LegendInnerPadding = ImVec2(6.0f, 4.0f);
    ps.PlotBorderSize = 1.0f;
    ps.MinorGridSize = ImVec2(1.0f, 1.0f);
    ps.MajorGridSize = ImVec2(1.0f, 1.0f);
    ps.PlotDefaultSize = ImVec2(500.0f, 320.0f);
    ps.Colors[ImPlotCol_FrameBg] = p.cardBg;
    ps.Colors[ImPlotCol_PlotBg] = dark ? ImVec4(p.windowBg.x + 0.012f, p.windowBg.y + 0.012f, p.windowBg.z + 0.018f, 1.0f) : p.cardBg;
    ps.Colors[ImPlotCol_PlotBorder] = p.border;
    ps.Colors[ImPlotCol_LegendBg] = WithAlpha(p.cardBg, 0.92f);
    ps.Colors[ImPlotCol_LegendBorder] = p.border;
    ps.Colors[ImPlotCol_LegendText] = p.textPrimary;
    ps.Colors[ImPlotCol_TitleText] = p.textPrimary;
    ps.Colors[ImPlotCol_InlayText] = p.textPrimary;
    ps.Colors[ImPlotCol_AxisText] = p.textMuted;
    ps.Colors[ImPlotCol_AxisGrid] = WithAlpha(p.border, dark ? 0.65f : 0.70f);
    ps.Colors[ImPlotCol_AxisTick] = p.border;
    ps.Colors[ImPlotCol_AxisBg] = ImVec4(0, 0, 0, 0);
    ps.Colors[ImPlotCol_AxisBgHovered] = WithAlpha(p.primaryPurple, 0.15f);
    ps.Colors[ImPlotCol_AxisBgActive] = WithAlpha(p.primaryPurple, 0.28f);
    ps.Colors[ImPlotCol_Selection] = WithAlpha(p.cautionAmber, 0.30f);
    ps.Colors[ImPlotCol_Crosshairs] = WithAlpha(p.textPrimary, 0.55f);
}

} // namespace XenosAI::App
