# XenosAI

Native Windows 11 x64 C++20 desktop trading coach and guarded execution terminal for Kalshi.

Stack: Win32, Direct3D 11, DXGI flip-discard VSync, DWM dark/light sync, Dear ImGui (docking branch), ImPlot, WinHTTP, IXWebSocket + OpenSSL, GDI+, SQLite3 (WAL), Windows DPAPI.

Live-only: there is no practice mode, demo mode, preset balance, or simulated P&L. Until credentials are configured the UI shows `Not Connected — Complete Setup`.

## Prerequisites (Windows 11 x64)

1. Visual Studio 2022 with **Desktop development with C++** and the Windows 11 SDK.
2. CMake 3.24 or newer (bundled with VS 2022 is fine).
3. Git.
4. Static OpenSSL 3.x for MSVC x64. For a single self-contained `.exe`, do not use the OpenSSL DLLs. Recommended: vcpkg:

   ```powershell
   git clone https://github.com/microsoft/vcpkg.git C:\vcpkg
   C:\vcpkg\bootstrap-vcpkg.bat
   C:\vcpkg\vcpkg install openssl:x64-windows-static
   ```

   Or install Shining Light Productions Win64 OpenSSL and point `OPENSSL_ROOT_DIR` at the folder containing `libcrypto.lib` and `libssl.lib`.

## Build (Developer PowerShell for VS 2022)

From the repository root:

```powershell
cmake -B build -A x64 -DCMAKE_BUILD_TYPE=Release `
  -DOPENSSL_ROOT_DIR="C:/vcpkg/installed/x64-windows-static" `
  -DCMAKE_TOOLCHAIN_FILE="C:/vcpkg/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static
cmake --build build --config Release
```

If OpenSSL is installed elsewhere, omit the vcpkg options and set:

```powershell
cmake -B build -A x64 -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build build --config Release
```

Output: `build/Release/XenosAI.exe`.

The build uses `FetchContent` to fetch Dear ImGui `v1.91.9b-docking`, ImPlot `v0.17`, nlohmann/json `v3.11.3`, SQLite3 amalgamation `3.46.1`, and IXWebSocket `v11.4.5`. IXWebSocket is built static with OpenSSL (`USE_TLS=ON`, `USE_OPEN_SSL=ON`, `USE_ZLIB=OFF`). The MSVC runtime is static (`/MT`).

The `xenosai_icon_gen` build target compiles the same GDI+ logo code as the app and writes `resources/xenosai.ico` (16, 32, 48, 64, 128, 256 px) before `resources/xenosai.rc` is compiled. It is a build-time tool only and is not shipped.

## Runtime files

- `%LOCALAPPDATA%\XenosAI\config.vault` — DPAPI-encrypted configuration (Kalshi API Key ID, private-key PEM, base URL, protected floor, Smart Mode, theme). Plaintext is never written to disk.
- `%LOCALAPPDATA%\XenosAI\xenosai.db` — SQLite3 WAL database: 7 days of 1-minute candles, callouts, fills, equity snapshots.
- `XenosAI.exe` directory — `xenosai.ico` is regenerated at startup only if missing.

## First run

1. Open **Setup**.
2. Optional: create the Desktop shortcut with **Create Desktop Shortcut**.
3. On **Kalshi Keys**, paste the API Key ID and an unencrypted Ed25519 or RSA private-key PEM, then click **Test Live Connection & Fee Tier**. Keys are stored encrypted with Windows DPAPI.
4. On **Guardrails**, set the protected cash floor (minimum $5.00 hard-coded) and Smart Mode.
5. On **Walkthrough**, review the checkpoints and click **Go to Terminal**.

## Safety model

- Auto-Trade always starts **OFF** on every launch.
- `Tradeable_Cash = max(0, Live_Available_Cash - Protected_Floor_USD - Open_Resting_Order_Cost)`.
- Any `POST /portfolio/orders` buy is blocked if live cash is at or below the floor, or if order cost plus worst-case round-trip fees would leave cash below the floor.
- Sells, profit-locks, and bailouts are never blocked by the cash floor.
- **EMERGENCY STOP / CANCEL ALL** forces Auto-Trade OFF and cancels every resting order.
- Every order carries a fresh UUIDv4 `client_order_id`. Unfilled entry orders are auto-cancelled on timeout, stale quote, thin book, wide spread, or price invalidation.

## Windows 11 troubleshooting

- If `find_package(OpenSSL)` fails, confirm `OPENSSL_ROOT_DIR` points to the static OpenSSL folder with `libssl.lib` and `libcrypto.lib`.
- If `xenosai.ico` is not produced, build the `xenosai_icon` target explicitly (`cmake --build build --config Release --target xenosai_icon`).
- If WebSocket feeds sit in reconnecting state, verify `wss://` access to `ws-feed.exchange.coinbase.com`, `ws.kraken.com`, and `ws.bitstamp.net`; reconnect uses jittered exponential backoff.
