#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#include <vector>

namespace XenosAI::Icon {

// Renders the XenosAI logo as top-down RGBA8 pixels (size x size x 4).
// GDI+ must already be initialized by the caller.
bool renderLogoRGBA(int size, std::vector<unsigned char>& outRGBA);

// Writes a multi-resolution Windows .ico containing 16, 32, 48, 64, 128 and 256 px frames.
bool generateIcoFile(const std::wstring& path);

// Generates the .ico at path when it does not exist yet.
bool ensureIconFile(const std::wstring& path);

// Directory that contains the running executable.
std::wstring executableDir();

// Loads the embedded IDI_XENOSAI icon, falling back to <exeDir>\xenosai.ico.
HICON loadAppIcon(HINSTANCE instance, int cx, int cy);

// Creates XenosAI.lnk on the current user's Desktop via IShellLinkW + IPersistFile.
bool createDesktopShortcut(std::wstring* outPath = nullptr, std::string* error = nullptr);

// True when Windows client-area animations are enabled.
bool animationsEnabled();

} // namespace XenosAI::Icon
