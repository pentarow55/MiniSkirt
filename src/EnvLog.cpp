#include "PCH.h"

#include "EnvLog.h"

#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>
#include <psapi.h>
#include <d3d11.h>
#include <dxgi.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace EnvLog
{
	namespace
	{
		std::string Lower(std::string a_s)
		{
			std::transform(a_s.begin(), a_s.end(), a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_s;
		}

		std::string Utf8(const std::wstring& a_w)
		{
			if (a_w.empty()) {
				return {};
			}
			const int n = WideCharToMultiByte(CP_UTF8, 0, a_w.c_str(), static_cast<int>(a_w.size()), nullptr, 0, nullptr, nullptr);
			std::string s(static_cast<std::size_t>(n), '\0');
			WideCharToMultiByte(CP_UTF8, 0, a_w.c_str(), static_cast<int>(a_w.size()), s.data(), n, nullptr, nullptr);
			return s;
		}

		// プロセスに読み込まれている DLL の場所（UTF-8）
		std::vector<std::string> Modules()
		{
			std::vector<std::string> out;
			std::vector<HMODULE>     mods(1024);
			DWORD                    need = 0;
			const auto               proc = GetCurrentProcess();
			if (!K32EnumProcessModules(proc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &need)) {
				return out;
			}
			mods.resize(std::min<std::size_t>(mods.size(), need / sizeof(HMODULE)));
			for (auto m : mods) {
				wchar_t path[MAX_PATH * 2]{};
				if (GetModuleFileNameW(m, path, static_cast<DWORD>(std::size(path)))) {
					out.push_back(Utf8(path));
				}
			}
			return out;
		}

		std::string FileName(const std::string& a_path)
		{
			const auto p = a_path.find_last_of("\\/");
			return p == std::string::npos ? a_path : a_path.substr(p + 1);
		}
	}

	void Write()
	{
		const auto mods = Modules();
		// SKSE プラグイン（Data\SKSE\Plugins の DLL。MO2 の仮想フォルダでも同じ形の場所になる）
		std::vector<std::string> plugins;
		std::string              gameDir;
		std::filesystem::path    dir;
		{
			wchar_t exe[MAX_PATH * 2]{};
			GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
			dir = std::filesystem::path(exe).parent_path();
			gameDir = Lower(Utf8(dir.wstring()));
			if (!gameDir.empty() && gameDir.back() != '\\') {
				gameDir += '\\';  // 「…\Skyrim」が「…\Skyrim Special Edition\」に一致しないように
			}
		}
		std::vector<std::string> gfx;  // ゲームのフォルダに置かれた描画の差し替え（ENB・ReShade など）
		for (const auto& m : mods) {
			const auto low = Lower(m);
			if (low.find("\\skse\\plugins\\") != std::string::npos) {
				plugins.push_back(FileName(m));
			}
			const auto name = Lower(FileName(m));
			if ((name == "d3d11.dll" || name == "dxgi.dll" || name == "d3d9.dll" || name == "d3dcompiler_46e.dll") && low.rfind(gameDir, 0) == 0) {
				gfx.push_back(FileName(m));
			}
		}
		std::sort(plugins.begin(), plugins.end(), [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });
		std::string list;
		for (const auto& p : plugins) {
			list += (list.empty() ? "" : ", ") + p;
		}
		logger::info("環境: SKSE プラグイン {} 個: {}", plugins.size(), list);

		// 読み込み順のプラグイン（esp・esm・esl）。名前だけを 1 行に（数百個でも 10 KB ほど、起動に 1 回）
		if (auto dh = RE::TESDataHandler::GetSingleton()) {
			std::string full, light;
			const auto  nFull = dh->GetLoadedModCount();
			const auto  nLight = dh->GetLoadedLightModCount();
			const auto  fullMods = dh->GetLoadedMods();
			const auto  lightMods = dh->GetLoadedLightMods();
			for (std::uint32_t i = 0; fullMods && i < nFull; ++i) {
				if (auto f = fullMods[i]) {
					full += std::format("{}{:02X} {}", full.empty() ? "" : ", ", i, f->GetFilename());
				}
			}
			for (std::uint32_t i = 0; lightMods && i < nLight; ++i) {
				if (auto f = lightMods[i]) {
					light += std::format("{}FE{:03X} {}", light.empty() ? "" : ", ", i, f->GetFilename());
				}
			}
			logger::info("環境: プラグイン 通常 {} 個: {}", nFull, full);
			logger::info("環境: プラグイン 軽量 {} 個: {}", nLight, light.empty() ? "なし" : light);
		}

		std::error_code ec;
		const bool enb = std::filesystem::exists(dir / "enbseries.ini", ec) || std::filesystem::exists(dir / "enblocal.ini", ec);
		const bool reshade = std::filesystem::exists(dir / "ReShade.ini", ec) || std::filesystem::exists(dir / "reshade-shaders", ec);
		std::string gfxList;
		for (const auto& g : gfx) {
			gfxList += (gfxList.empty() ? "" : ", ") + g;
		}
		logger::info("環境: 描画の差し替え: ゲームのフォルダの DLL {}、ENB の設定 {}、ReShade {}", gfxList.empty() ? "なし" : gfxList, enb ? "あり" : "なし", reshade ? "あり" : "なし");

		// GPU（表示の不具合の切り分け用）
		auto r = RE::BSGraphics::Renderer::GetSingleton();
		auto dev = r ? reinterpret_cast<ID3D11Device*>(r->GetRuntimeData().forwarder) : nullptr;
		IDXGIDevice* dxgi = nullptr;
		if (dev && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && dxgi) {
			IDXGIAdapter* ad = nullptr;
			if (SUCCEEDED(dxgi->GetAdapter(&ad)) && ad) {
				DXGI_ADAPTER_DESC d{};
				if (SUCCEEDED(ad->GetDesc(&d))) {
					logger::info("環境: GPU {}（専用メモリ {} MB）、D3D の機能レベル 0x{:X}", Utf8(d.Description), d.DedicatedVideoMemory >> 20, static_cast<unsigned>(dev->GetFeatureLevel()));
				}
				ad->Release();
			}
			dxgi->Release();
		}
	}
}
