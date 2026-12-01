#include "PCH.h"

#include "TargetMenu.h"

#include "Overrides.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Probe
{
	int                       TargetHotkey();
	bool                      GlobalExcludeElderly();
	Overrides::GlobalDefaults GetGlobalDefaults(RE::Actor* a_actor);
	void                      UpdateGlobalSetting(const std::string& a_key, const std::string& a_val);
	void                      ReprocessActorNow(RE::FormID a_id);
	void                      ReprocessByArmorNow(RE::FormID a_armorId);
}

namespace TargetMenu
{
	namespace
	{
		constexpr const char* kPluginName = "MiniSkirt.esp";
		constexpr RE::FormID  kAdjustPowerLocalId = 0x801;

		// ---- 翻訳ファイル読み込み（ゲームの sLanguage に連動） ----
		std::unordered_map<std::string, std::string> g_i18n;
		bool                                         g_i18nLoaded = false;

		struct StreamReader : RE::BSResourceNiBinaryStream
		{
			using RE::BSResourceNiBinaryStream::BSResourceNiBinaryStream;
			using RE::NiBinaryStream::binary_read;
		};

		std::string Upper(std::string a_s)
		{
			for (auto& c : a_s) {
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			}
			return a_s;
		}

		std::string WideToUtf8(const wchar_t* a_w, int a_len)
		{
			if (!a_w || a_len <= 0) {
				return {};
			}
			const int need = WideCharToMultiByte(CP_UTF8, 0, a_w, a_len, nullptr, 0, nullptr, nullptr);
			if (need <= 0) {
				return {};
			}
			std::string out(static_cast<std::size_t>(need), '\0');
			WideCharToMultiByte(CP_UTF8, 0, a_w, a_len, out.data(), need, nullptr, nullptr);
			return out;
		}

		bool LoadTranslationFile(const std::string& a_relPath)
		{
			StreamReader st(a_relPath);
			if (!st.good()) {
				return false;
			}
			std::vector<std::uint8_t> raw;
			std::uint8_t              buf[4096];
			std::uint32_t             comp = 1;
			while (true) {
				const auto n = st.binary_read(buf, sizeof(buf), &comp, 1);
				if (n == 0) {
					break;
				}
				raw.insert(raw.end(), buf, buf + n);
			}
			if (raw.size() < 4) {
				return false;
			}
			std::string text;
			if (raw[0] == 0xFF && raw[1] == 0xFE) {
				const auto* w = reinterpret_cast<const wchar_t*>(raw.data() + 2);
				const int   wlen = static_cast<int>((raw.size() - 2) / 2);
				text = WideToUtf8(w, wlen);
			} else {
				const std::size_t off = (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
				text.assign(reinterpret_cast<const char*>(raw.data() + off), raw.size() - off);
			}
			std::size_t pos = 0;
			while (pos < text.size()) {
				std::size_t nl = text.find('\n', pos);
				if (nl == std::string::npos) {
					nl = text.size();
				}
				std::string line = text.substr(pos, nl - pos);
				if (!line.empty() && line.back() == '\r') {
					line.pop_back();
				}
				if (const auto tab = line.find('\t'); tab != std::string::npos && tab > 0) {
					g_i18n[line.substr(0, tab)] = line.substr(tab + 1);
				}
				pos = nl + 1;
			}
			return !g_i18n.empty();
		}

		std::string DetectGameLanguage()
		{
			if (auto ini = RE::INISettingCollection::GetSingleton()) {
				if (auto s = ini->GetSetting("sLanguage:General")) {
					if (const char* v = s->GetString(); v && *v) {
						return Upper(v);
					}
				}
			}
			return "ENGLISH";
		}

		void EnsureTranslations()
		{
			if (g_i18nLoaded) {
				return;
			}
			g_i18nLoaded = true;
			const auto lang = DetectGameLanguage();
			const auto path = std::format("Interface\\Translations\\MiniSkirt_{}.txt", lang);
			if (LoadTranslationFile(path)) {
				logger::info("TargetMenu: 翻訳ファイルを読み込みました: {} ({} 件)", path, g_i18n.size());
				return;
			}
			if (lang != "ENGLISH" && LoadTranslationFile("Interface\\Translations\\MiniSkirt_ENGLISH.txt")) {
				logger::info("TargetMenu: {} の翻訳が無いため ENGLISH を読み込みました ({} 件)", lang, g_i18n.size());
			}
		}

		std::string Tr(const char* a_key, const char* a_fallback)
		{
			EnsureTranslations();
			if (auto it = g_i18n.find(a_key); it != g_i18n.end() && !it->second.empty()) {
				return it->second;
			}
			return a_fallback;
		}

		// ---- ネイティブ選択肢メッセージボックス（MiniSkirt のメニューだけ左寄せ表示＋選択位置維持） ----
		constexpr double           kMenuShiftLeft = 360.0;
		constexpr std::string_view kCursorHoldMenuName = "MiniSkirtCursorHold";
		std::atomic<bool>          g_ourMenuActive{ false };
		std::atomic<int>           g_initialFocus{ 0 };
		std::atomic<bool>          g_pauseHold{ false };
		std::atomic<bool>          g_cursorHold{ false };
		std::atomic<bool>          g_transitionExpected{ false };
		std::atomic<std::uint64_t> g_pauseGen{ 0 };
		double                     g_origMenuX = -99999.0;
		double                     g_origMenuY = 0.0;
		double                     g_origMenuScaleX = 100.0;
		double                     g_origMenuScaleY = 100.0;

		// メニュー切り替えの 1 フレーム間に CursorMenu が閉じて再生成（一瞬中央へ飛ぶ現象）されるのを防ぐ透明メニュー
		class CursorHoldMenu : public RE::IMenu
		{
		public:
			CursorHoldMenu()
			{
				depthPriority = 0;
				inputContext = Context::kNone;
				menuFlags.set(Flag::kUsesCursor);
			}

			static RE::IMenu* Create() { return new CursorHoldMenu(); }
		};

		void AcquirePauseHold()
		{
			if (!g_pauseHold.exchange(true)) {
				if (auto ui = RE::UI::GetSingleton()) {
					++ui->numPausesGame;
				}
			}
			if (!REL::Module::IsVR() && !g_cursorHold.load()) {
				auto idm = RE::BSInputDeviceManager::GetSingleton();
				if (!idm || !idm->IsGamepadEnabled()) {
					if (auto mq = RE::UIMessageQueue::GetSingleton()) {
						g_cursorHold.store(true);
						mq->AddMessage(kCursorHoldMenuName, RE::UI_MESSAGE_TYPE::kShow, nullptr);
					}
				}
			}
		}

		void ReleasePauseHold()
		{
			if (g_cursorHold.exchange(false)) {
				if (auto mq = RE::UIMessageQueue::GetSingleton()) {
					mq->AddMessage(kCursorHoldMenuName, RE::UI_MESSAGE_TYPE::kHide, nullptr);
				}
			}
			if (!g_pauseHold.exchange(false)) {
				return;
			}
			g_pauseGen.fetch_add(1);
			if (auto ui = RE::UI::GetSingleton(); ui && ui->numPausesGame > 0) {
				--ui->numPausesGame;
			}
		}

		void SchedulePauseFailsafe()
		{
			const auto gen = g_pauseGen.fetch_add(1) + 1;
			std::thread([gen] {
				std::this_thread::sleep_for(std::chrono::milliseconds(400));
				if (g_pauseHold.load() && g_pauseGen.load() == gen) {
					if (auto tasks = SKSE::GetTaskInterface()) {
						tasks->AddUITask([gen] {
							if (g_pauseHold.load() && g_pauseGen.load() == gen) {
								auto ui = RE::UI::GetSingleton();
								if (!ui || !ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) {
									ReleasePauseHold();
								}
							}
						});
					}
				}
			}).detach();
		}

		void ApplyMenuFocus(RE::GFxMovieView* a_movie, int a_idx)
		{
			if (!a_movie || a_idx <= 0) {
				return;
			}
			// MessageBoxMenu.swf: MessageButtons（実体配列）または Buttons の対象ボタンへ onRollOver を送る
			for (const char* path : { "_root.MessageMenu.MessageButtons", "_root.MessageMenu.Buttons" }) {
				RE::GFxValue btns;
				if (a_movie->GetVariable(&btns, path) && btns.IsArray()) {
					if (static_cast<std::uint32_t>(a_idx) < btns.GetArraySize()) {
						RE::GFxValue btn;
						if (btns.GetElement(static_cast<std::uint32_t>(a_idx), &btn) && btn.IsObject()) {
							btn.Invoke("onRollOver", nullptr, nullptr, 0);
							return;
						}
					}
				}
			}
		}

		// MiniSkirt のメニューを見えている範囲（ステージ座標）に収める。
		// 1) 箱が見える範囲（上下左右の余白を除く）より広い・高ければ、縦横同じ割合で縮め、縦は画面の中央に置く
		//    （UI・字体を置き換える MOD や長い訳文で箱が広がる。左右へずらすだけでは収まらない）。
		// 2) 横は（縮めた後も）望む位置（左寄せ。NPC を見ながら調整するため）から、左右どちらの端にもはみ出さない所へ寄せる。
		//    左へ寄せた結果が元の位置より右になることはしない（狭い画面では中央のまま）。
		struct MenuFit
		{
			double x;
			double y;
			double scale;  // 元の大きさに対する割合（1 = そのまま）
		};

		MenuFit FitMenu(RE::GFxMovieView* a_movie, RE::GFxValue& a_mc, double a_targetX)
		{
			constexpr double kEdgeMargin = 24.0;
			MenuFit          fit{ a_targetX, g_origMenuY, 1.0 };
			if (!a_movie) {
				return fit;
			}
			RE::GFxValue bounds;
			if (!a_mc.Invoke("getBounds", &bounds, nullptr, 0) || !bounds.IsObject()) {
				return fit;
			}
			RE::GFxValue xMinV, xMaxV, yMinV, yMaxV;
			if (!bounds.GetMember("xMin", &xMinV) || !bounds.GetMember("xMax", &xMaxV) || !xMinV.IsNumber() || !xMaxV.IsNumber() ||
				!bounds.GetMember("yMin", &yMinV) || !bounds.GetMember("yMax", &yMaxV) || !yMinV.IsNumber() || !yMaxV.IsNumber()) {
				return fit;
			}
			// getBounds() は自分の座標（拡大前）で返す。元の拡大率を掛けて画面上の幅にする
			const double sx = g_origMenuScaleX / 100.0;
			const double localMin = xMinV.GetNumber() * sx;
			const double localMax = xMaxV.GetNumber() * sx;
			const double sy = g_origMenuScaleY / 100.0;
			const double localTop = yMinV.GetNumber() * sy;
			const double localBottom = yMaxV.GetNumber() * sy;
			const auto   vis = a_movie->GetVisibleFrameRect();
			const double visL = vis.left;
			const double visR = vis.right;
			const double visT = vis.top;
			const double visB = vis.bottom;
			const double roomW = (visR - visL) - 2.0 * kEdgeMargin;
			const double roomH = (visB - visT) - 2.0 * kEdgeMargin;
			const double width = localMax - localMin;
			const double height = localBottom - localTop;
			if (roomW > 1.0 && roomH > 1.0 && ((width > roomW && width > 1.0) || (height > roomH && height > 1.0))) {
				fit.scale = (std::min)(width > 1.0 ? roomW / width : 1.0, height > 1.0 ? roomH / height : 1.0);
				fit.scale = (std::min)(fit.scale, 1.0);
				fit.y = (visT + visB) * 0.5 - (localTop + localBottom) * 0.5 * fit.scale;
			}
			const double left = localMin * fit.scale;
			const double right = localMax * fit.scale;
			double       x = a_targetX;
			if (x + left < visL + kEdgeMargin) {
				x = visL + kEdgeMargin - left;
			}
			if (x + right > visR - kEdgeMargin) {
				x = visR - kEdgeMargin - right;
			}
			fit.x = (std::min)(x, g_origMenuX);
			static double s_lastX = -99999.0, s_lastScale = -1.0;
			if (std::abs(s_lastX - fit.x) > 0.5 || std::abs(s_lastScale - fit.scale) > 0.001) {
				s_lastX = fit.x;
				s_lastScale = fit.scale;
				logger::info("TargetMenu: visible {:.0f}..{:.0f} x {:.0f}..{:.0f}, menu bounds {:.0f}..{:.0f} x {:.0f}..{:.0f}, origX {:.0f} -> x {:.0f} y {:.0f} scale {:.2f} (want {:.0f})",
					visL, visR, visT, visB, localMin, localMax, localTop, localBottom, g_origMenuX, fit.x, fit.y, fit.scale, a_targetX);
			}
			return fit;
		}

		void ApplyMenuOffset(bool a_left, int a_focusIdx = 0)
		{
			auto ui = RE::UI::GetSingleton();
			if (!ui) {
				return;
			}
			auto menu = ui->GetMenu<RE::MessageBoxMenu>();
			if (!menu || !menu->uiMovie) {
				return;
			}
			RE::GFxValue mc;
			if (!menu->uiMovie->GetVariable(&mc, "_root.MessageMenu") || !mc.IsDisplayObject()) {
				if (!menu->uiMovie->GetVariable(&mc, "_root") || !mc.IsDisplayObject()) {
					return;
				}
			}
			RE::GFxValue::DisplayInfo info;
			if (!mc.GetDisplayInfo(&info)) {
				return;
			}
			const double curX = info.GetX();
			const double curY = info.GetY();
			if (g_origMenuX < -90000.0) {
				g_origMenuX = curX;
				g_origMenuY = curY;
				g_origMenuScaleX = info.GetXScale();
				g_origMenuScaleY = info.GetYScale();
				if (!(g_origMenuScaleX > 1.0) || !(g_origMenuScaleY > 1.0)) {
					g_origMenuScaleX = g_origMenuScaleY = 100.0;
				}
			}
			MenuFit fit{ g_origMenuX, g_origMenuY, 1.0 };
			if (a_left) {
				// 画面の縦横比（16:10・4:3 等）・UI の拡大率・UI や字体の MOD・訳文の長さによっては、
				// 固定のずらし量で端からはみ出したり、箱そのものが画面より広くなったりするため、見えている範囲に収める
				fit = FitMenu(menu->uiMovie.get(), mc, g_origMenuX - kMenuShiftLeft);
			}
			const double scaleX = g_origMenuScaleX * fit.scale;
			const double scaleY = g_origMenuScaleY * fit.scale;
			if (std::abs(curX - fit.x) > 0.5 || std::abs(curY - fit.y) > 0.5 || std::abs(info.GetXScale() - scaleX) > 0.01 || std::abs(info.GetYScale() - scaleY) > 0.01) {
				info.SetX(fit.x);
				info.SetY(fit.y);
				info.SetScale(scaleX, scaleY);
				mc.SetDisplayInfo(info);
			}
			if (a_left && a_focusIdx > 0) {
				ApplyMenuFocus(menu->uiMovie.get(), a_focusIdx);
			}
		}

		void ScheduleApplyOffset(bool a_left, int a_focusIdx = 0)
		{
			auto apply = [a_left, a_focusIdx] {
				if (auto tasks = SKSE::GetTaskInterface()) {
					tasks->AddUITask([a_left, a_focusIdx] { ApplyMenuOffset(a_left, a_focusIdx); });
				}
			};
			apply();
			std::thread([apply] {
				std::this_thread::sleep_for(std::chrono::milliseconds(60));
				apply();
			}).detach();
		}

		class MenuOpenCloseSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (!a_event || a_event->menuName != RE::MessageBoxMenu::MENU_NAME) {
					return RE::BSEventNotifyControl::kContinue;
				}
				if (a_event->opening) {
					const bool ours = g_ourMenuActive.load();
					const int  focus = ours ? g_initialFocus.load() : 0;
					g_pauseGen.fetch_add(1);
					if (ours) {
						g_transitionExpected.store(false);
					}
					ScheduleApplyOffset(ours, focus);
				} else {
					g_ourMenuActive.store(false);
					g_initialFocus.store(0);
					ApplyMenuOffset(false, 0);
					if (g_pauseHold.load()) {
						if (auto tasks = SKSE::GetTaskInterface()) {
							tasks->AddUITask([] {
								if (g_pauseHold.load() && !g_transitionExpected.load() && !g_ourMenuActive.load()) {
									ReleasePauseHold();
								}
							});
						}
						SchedulePauseFailsafe();
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		class Callback : public RE::IMessageBoxCallback
		{
		public:
			explicit Callback(std::function<void(std::int32_t)> a_fn) : _fn(std::move(a_fn)) {}

			void Run(std::uint8_t a_button) override
			{
				g_transitionExpected.store(false);
				if (_fn) {
					_fn(static_cast<std::int32_t>(a_button));
				}
				if (!g_transitionExpected.load()) {
					ReleasePauseHold();
				} else {
					SchedulePauseFailsafe();
				}
			}

		private:
			std::function<void(std::int32_t)> _fn;
		};

		void ShowMenu(const std::string& a_body, const std::vector<std::string>& a_buttons, std::function<void(std::int32_t)> a_onSelect, int a_focusIdx = 0)
		{
			auto tasks = SKSE::GetTaskInterface();
			if (!tasks) {
				return;
			}
			g_transitionExpected.store(true);
			g_pauseGen.fetch_add(1);
			tasks->AddUITask([a_body, a_buttons, a_onSelect = std::move(a_onSelect), a_focusIdx]() mutable {
				auto factory = RE::MessageDataFactoryManager::GetSingleton();
				auto uiStr = RE::InterfaceStrings::GetSingleton();
				if (!factory || !uiStr) {
					g_transitionExpected.store(false);
					ReleasePauseHold();
					return;
				}
				auto creator = factory->GetCreator<RE::MessageBoxData>(uiStr->messageBoxData);
				if (!creator) {
					g_transitionExpected.store(false);
					ReleasePauseHold();
					return;
				}
				auto msg = creator->Create();
				if (!msg) {
					g_transitionExpected.store(false);
					ReleasePauseHold();
					return;
				}
				msg->bodyText = a_body;
				for (const auto& b : a_buttons) {
					msg->buttonText.push_back(RE::BSString(b));
				}
				msg->warningType = 25;
				msg->menuDepth = 10;
				msg->verticalButtons = true;
				msg->isCancellable = true;
				msg->cancelButtonIndex = static_cast<std::int32_t>(a_buttons.size()) - 1;
				msg->callback = RE::make_smart<Callback>(std::move(a_onSelect));
				AcquirePauseHold();
				g_ourMenuActive.store(true);
				g_initialFocus.store(a_focusIdx);
				RE::MessageBoxMenu::QueueMessage(msg);
				ScheduleApplyOffset(true, a_focusIdx);
			});
		}

		bool IsValidFemaleTarget(RE::Actor* a_actor)
		{
			if (!a_actor || a_actor->IsPlayerRef() || a_actor->IsChild() || a_actor->IsDead()) {
				return false;
			}
			auto base = a_actor->GetActorBase();
			return base && base->GetSex() == RE::SEX::kFemale;
		}

		RE::Actor* FindLookedAtFemale()
		{
			if (auto pick = RE::CrosshairPickData::GetSingleton()) {
				auto handle = pick->GetActiveTarget();
				if (auto ref = handle.get()) {
					if (auto actor = ref->As<RE::Actor>(); IsValidFemaleTarget(actor)) {
						return actor;
					}
				}
			}

			auto player = RE::PlayerCharacter::GetSingleton();
			auto pl = RE::ProcessLists::GetSingleton();
			if (!player || !pl) {
				return nullptr;
			}
			RE::NiPoint3 origin = player->GetPosition();
			float        yaw = player->GetAngleZ();
			if (!REL::Module::IsVR()) {
				if (auto cam = RE::PlayerCamera::GetSingleton(); cam && cam->IsInFreeCameraMode()) {
					if (auto st = static_cast<RE::FreeCameraState*>(cam->GetRuntimeData().cameraStates[RE::CameraState::kFree].get())) {
						origin = st->translation;
						yaw = st->rotation.y;
					}
				}
			}
			const float fwdX = std::sin(yaw);
			const float fwdY = std::cos(yaw);

			RE::Actor* best = nullptr;
			float      bestScore = 1e9f;
			for (auto& h : pl->highActorHandles) {
				auto a = h.get().get();
				if (!IsValidFemaleTarget(a) || !a->Get3D()) {
					continue;
				}
				const auto  pos = a->GetPosition();
				const float dx = pos.x - origin.x;
				const float dy = pos.y - origin.y;
				const float dz = pos.z - origin.z;
				const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
				if (dist < 10.0f || dist > 450.0f) {
					continue;
				}
				const float horiz = std::sqrt(dx * dx + dy * dy);
				if (horiz < 1.0f) {
					continue;
				}
				const float dot = (dx * fwdX + dy * fwdY) / horiz;
				if (dot < 0.80f) {
					continue;
				}
				const float score = dist * (1.5f - dot);
				if (score < bestScore) {
					bestScore = score;
					best = a;
				}
			}
			return best;
		}

		enum class Scope
		{
			kGlobal,
			kOutfit,
			kNpc,
		};

		std::string SourceLabel(Overrides::Source a_src)
		{
			switch (a_src) {
			case Overrides::Source::kNpc:
				return Tr("$MSK_MenuSrcNpc", "NPC");
			case Overrides::Source::kOutfit:
				return Tr("$MSK_MenuSrcOutfit", "Outfit");
			default:
				return Tr("$MSK_MenuSrcGlobal", "Global");
			}
		}

		std::string TargetHeader(RE::Actor* a_actor, RE::TESObjectARMO* a_armor, Scope a_scope)
		{
			if (a_scope == Scope::kGlobal) {
				return Tr("$MSK_MenuGlobalTitle", "Settings for All (Global)");
			}
			if (a_scope == Scope::kNpc && a_actor) {
				return std::format("{}: {}", Tr("$MSK_MenuTargetNpc", "NPC"), a_actor->GetDisplayFullName());
			}
			return std::format("{}: {}", Tr("$MSK_MenuTargetOutfit", "Outfit"),
				a_armor && a_armor->GetName() && *a_armor->GetName() ? a_armor->GetName() : "(Unnamed)");
		}

		void ApplyReprocess(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope)
		{
			if (a_scope == Scope::kNpc && a_actorId) {
				Probe::ReprocessActorNow(a_actorId);
			} else if (a_scope == Scope::kOutfit && a_armorId) {
				Probe::ReprocessByArmorNow(a_armorId);
			}
		}

		void OpenGlobalMenu(RE::FormID a_returnActorId);
		void OpenFlareSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope);
		void OpenDetailSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope);

		void OpenLengthSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope, int a_focusIdx = 0)
		{
			auto actor = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
			auto armor = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
			if (a_scope == Scope::kNpc && !actor) {
				return;
			}
			if (a_scope == Scope::kOutfit && !armor) {
				RE::SendHUDMessage::ShowHUDMessage(Tr("$MSK_MenuNoOutfit", "MiniSkirt: Target is not wearing a body outfit.").c_str());
				return;
			}

			int         curPct = 40;
			std::string srcStr = SourceLabel(Overrides::Source::kGlobal);
			if (a_scope == Scope::kGlobal) {
				const auto gdef = Probe::GetGlobalDefaults(nullptr);
				curPct = std::clamp(static_cast<int>(std::lround(gdef.lengthPct)), 10, 100);
			} else {
				const auto res = Overrides::Resolve(actor, armor, Probe::GetGlobalDefaults(actor));
				curPct = std::clamp(static_cast<int>(std::lround(res.lengthPct)), 10, 100);
				srcStr = SourceLabel(res.lengthSource);
			}

			const std::string body = std::format("{}\n{}\n{}: {}% ({})", Tr("$MSK_MenuLenTitle", "Adjust Skirt Length (10-100%)"),
				TargetHeader(actor, armor, a_scope), Tr("$MSK_MenuCurrentLabel", "Current"), curPct, srcStr);

			static constexpr int     kDeltas[] = { -10, -5, -1, +1, +5, +10 };
			std::vector<std::string> buttons = {
				"-10%",
				"-5%",
				"-1%",
				"+1%",
				"+5%",
				"+10%",
				Tr("$MSK_MenuBtnLen100", "100% (Original Length)"),
				Tr("$MSK_MenuBtnResetItem", "Reset to Default"),
				Tr("$MSK_MenuBtnBack", "Back"),
			};

			ShowMenu(
				body, buttons,
				[a_actorId, a_armorId, a_scope, curPct](std::int32_t a_idx) {
					auto act = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
					auto arm = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
					auto applyLen = [&](std::optional<float> v) {
						if (a_scope == Scope::kGlobal) {
							const float gval = v.value_or(40.0f);
							Probe::UpdateGlobalSetting("fSkirtLength", std::format("{:.6f}", gval));
						} else if (a_scope == Scope::kNpc && act) {
							Overrides::SetNpcLength(act, v);
							ApplyReprocess(a_actorId, a_armorId, a_scope);
						} else if (a_scope == Scope::kOutfit && arm) {
							Overrides::SetOutfitLength(arm, v);
							ApplyReprocess(a_actorId, a_armorId, a_scope);
						}
					};

					if (a_idx >= 0 && a_idx < 6) {
						const int nextPct = std::clamp(curPct + kDeltas[a_idx], 10, 100);
						if (nextPct != curPct) {
							applyLen(static_cast<float>(nextPct));
						}
						OpenLengthSubMenu(a_actorId, a_armorId, a_scope, a_idx);
					} else if (a_idx == 6) {
						if (curPct != 100) {
							applyLen(100.0f);
						}
						OpenLengthSubMenu(a_actorId, a_armorId, a_scope, a_idx);
					} else if (a_idx == 7) {
						applyLen(std::nullopt);
						OpenLengthSubMenu(a_actorId, a_armorId, a_scope, a_idx);
					} else {
						OpenFlareSubMenu(a_actorId, a_armorId, a_scope);
					}
				},
				a_focusIdx);
		}

		enum class FloatField
		{
			kHipEase,
			kFlareAngle,
			kFlareStart,
			kFlareCurve,
			kFlareBias,
			kSkirtGap,
			kSkirtGapNoBone,
		};

		void OpenFloatSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope, FloatField a_field, int a_focusIdx = 0)
		{
			auto actor = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
			auto armor = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
			if ((a_scope == Scope::kNpc && !actor) || (a_scope == Scope::kOutfit && !armor)) {
				return;
			}
			const auto gdef = Probe::GetGlobalDefaults(actor);
			const auto res = (a_scope == Scope::kGlobal) ? Overrides::Resolve(nullptr, nullptr, gdef) : Overrides::Resolve(actor, armor, gdef);

			std::string       title;
			const char*       iniKey = "";
			float             curVal = 0.0f;
			float             defaultVal = 0.0f;
			float             minV = 0.0f, maxV = 8.0f, smallStep = 0.5f, bigStep = 1.0f;
			const char*       unit = "";
			bool              isInt = false;
			Overrides::Source src = Overrides::Source::kGlobal;

			switch (a_field) {
			case FloatField::kHipEase:
				title = Tr("$MSK_HipEaseText", "Hip Ease");
				iniKey = "fHipEase";
				curVal = res.hipEase;
				defaultVal = 1.0f;
				src = res.hipEaseSource;
				minV = 0.0f;
				maxV = 8.0f;
				smallStep = 0.5f;
				bigStep = 1.0f;
				break;
			case FloatField::kFlareAngle:
				title = Tr("$MSK_FlareText", "Skirt flare");
				iniKey = "fFlareAngle";
				curVal = res.flareAngle;
				defaultVal = 5.0f;
				src = res.flareAngleSource;
				minV = 0.0f;
				maxV = 60.0f;
				smallStep = 5.0f;
				bigStep = 15.0f;
				isInt = true;
				break;
			case FloatField::kFlareStart:
				title = Tr("$MSK_FlareStartText", "Flare start (%)");
				iniKey = "fFlareStart";
				curVal = res.flareStart;
				defaultVal = 20.0f;
				src = res.flareStartSource;
				minV = 0.0f;
				maxV = 100.0f;
				smallStep = 5.0f;
				bigStep = 20.0f;
				unit = "%";
				isInt = true;
				break;
			case FloatField::kFlareCurve:
				title = Tr("$MSK_FlareCurveText", "Curve shape");
				iniKey = "fFlareCurve";
				curVal = res.flareCurve;
				defaultVal = 0.0f;
				src = res.flareCurveSource;
				minV = -50.0f;
				maxV = 50.0f;
				smallStep = 5.0f;
				bigStep = 15.0f;
				isInt = true;
				break;
			case FloatField::kFlareBias:
				title = Tr("$MSK_FlareBiasText", "Curve bias");
				iniKey = "fFlareBias";
				curVal = res.flareBias;
				defaultVal = 0.0f;
				src = res.flareBiasSource;
				minV = -50.0f;
				maxV = 50.0f;
				smallStep = 5.0f;
				bigStep = 15.0f;
				isInt = true;
				break;
			case FloatField::kSkirtGap:
				title = Tr("$MSK_GapText", "Skirt / Leg Gap");
				iniKey = "fSkirtGap";
				curVal = res.skirtGap;
				defaultVal = 1.0f;
				src = res.skirtGapSource;
				minV = 0.0f;
				maxV = 8.0f;
				smallStep = 0.5f;
				bigStep = 1.0f;
				break;
			case FloatField::kSkirtGapNoBone:
				title = Tr("$MSK_GapStiffText", "Gap (Stiff Skirts)");
				iniKey = "fSkirtGapNoBone";
				curVal = res.skirtGapNoBone;
				defaultVal = 1.0f;
				src = res.skirtGapNoBoneSource;
				minV = 0.0f;
				maxV = 10.0f;
				smallStep = 0.5f;
				bigStep = 1.0f;
				break;
			}

			const std::string valStr = isInt ? std::format("{:.0f}{}", curVal, unit) : std::format("{:.1f}{}", curVal, unit);
			const std::string body = std::format("{} ({:.0f}..{:.0f}{})\n{}\n{}: {} ({})", title, minV, maxV, unit,
				TargetHeader(actor, armor, a_scope), Tr("$MSK_MenuCurrentLabel", "Current"), valStr, SourceLabel(src));

			std::vector<float> deltas;
			if (isInt) {
				deltas = { -bigStep, -smallStep, -1.0f, +1.0f, +smallStep, +bigStep };
			} else {
				deltas = { -bigStep, -smallStep, +smallStep, +bigStep };
			}
			std::vector<std::string> buttons;
			for (const float d : deltas) {
				if (isInt) {
					buttons.push_back(std::format("{:+.0f}{}", d, unit));
				} else {
					buttons.push_back(std::format("{:+.1f}{}", d, unit));
				}
			}
			buttons.push_back(Tr("$MSK_MenuBtnResetItem", "Reset to Default"));
			buttons.push_back(Tr("$MSK_MenuBtnBack", "Back"));

			ShowMenu(
				body, buttons,
				[a_actorId, a_armorId, a_scope, a_field, iniKey, curVal, defaultVal, minV, maxV, deltas](std::int32_t a_idx) {
					auto act = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
					auto arm = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
					const auto nDeltas = static_cast<std::int32_t>(deltas.size());
					auto       setField = [&](std::optional<float> v) {
                        if (a_scope == Scope::kGlobal) {
                            const float gval = v.value_or(defaultVal);
                            Probe::UpdateGlobalSetting(iniKey, std::format("{:.6f}", gval));
                            return;
                        }
                        auto fn = [&](Overrides::Rule& r) {
                            switch (a_field) {
                            case FloatField::kHipEase:
                                r.hipEase = v;
                                break;
                            case FloatField::kFlareAngle:
                                r.flareAngle = v;
                                break;
                            case FloatField::kFlareStart:
                                r.flareStart = v;
                                break;
                            case FloatField::kFlareCurve:
                                r.flareCurve = v;
                                break;
                            case FloatField::kFlareBias:
                                r.flareBias = v;
                                break;
                            case FloatField::kSkirtGap:
                                r.skirtGap = v;
                                break;
                            case FloatField::kSkirtGapNoBone:
                                r.skirtGapNoBone = v;
                                break;
                            }
                        };
                        if (a_scope == Scope::kNpc && act) {
                            Overrides::UpdateNpc(act, fn);
                        } else if (a_scope == Scope::kOutfit && arm) {
                            Overrides::UpdateOutfit(arm, fn);
                        }
                        ApplyReprocess(a_actorId, a_armorId, a_scope);
					};

					if (a_idx >= 0 && a_idx < nDeltas) {
						const float nextVal = std::clamp(curVal + deltas[static_cast<std::size_t>(a_idx)], minV, maxV);
						if (std::fabs(nextVal - curVal) > 1e-4f) {
							setField(nextVal);
						}
						OpenFloatSubMenu(a_actorId, a_armorId, a_scope, a_field, a_idx);
					} else if (a_idx == nDeltas) {
						setField(std::nullopt);
						OpenFloatSubMenu(a_actorId, a_armorId, a_scope, a_field, a_idx);
					} else {
						if (a_field == FloatField::kHipEase || a_field == FloatField::kFlareAngle || a_field == FloatField::kFlareStart ||
						    a_field == FloatField::kFlareCurve || a_field == FloatField::kFlareBias) {
							OpenFlareSubMenu(a_actorId, a_armorId, a_scope);
						} else {
							OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
						}
					}
				},
				a_focusIdx);
		}

		void OpenFlareSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope)
		{
			auto actor = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
			auto armor = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
			if (a_scope == Scope::kNpc && !actor) {
				return;
			}
			if (a_scope == Scope::kOutfit && !armor) {
				RE::SendHUDMessage::ShowHUDMessage(Tr("$MSK_MenuNoOutfit", "MiniSkirt: Target is not wearing a body outfit.").c_str());
				return;
			}

			const auto gdef = Probe::GetGlobalDefaults(actor);
			const auto res = (a_scope == Scope::kGlobal) ? Overrides::Resolve(nullptr, nullptr, gdef) : Overrides::Resolve(actor, armor, gdef);

			const std::string body = std::format("{}\n{}", Tr("$MSK_MenuShapeTitle", "Skirt Shape"), TargetHeader(actor, armor, a_scope));

			enum class SAct
			{
				kLen,
				kFlare,
				kFlareStart,
				kFlareCurve,
				kFlareBias,
				kHip,
				kReset,
				kBack,
			};
			std::vector<std::string> buttons;
			std::vector<SAct>        actions;

			buttons.push_back(std::format("{}: {:.0f}% ({})...", Tr("$MSK_MenuLenLabel", "Length"), res.lengthPct, SourceLabel(res.lengthSource)));
			actions.push_back(SAct::kLen);
			buttons.push_back(std::format("{}: {:.0f} ({})...", Tr("$MSK_MenuBtnFlare", "Skirt flare"), res.flareAngle, SourceLabel(res.flareAngleSource)));
			actions.push_back(SAct::kFlare);
			buttons.push_back(std::format("{}: {:.0f}% ({})...", Tr("$MSK_MenuBtnFlareStart", "Flare start"), res.flareStart, SourceLabel(res.flareStartSource)));
			actions.push_back(SAct::kFlareStart);
			buttons.push_back(std::format("{}: {:.0f} ({})...", Tr("$MSK_FlareCurveText", "Curve shape"), res.flareCurve, SourceLabel(res.flareCurveSource)));
			actions.push_back(SAct::kFlareCurve);
			buttons.push_back(std::format("{}: {:.0f} ({})...", Tr("$MSK_FlareBiasText", "Curve bias"), res.flareBias, SourceLabel(res.flareBiasSource)));
			actions.push_back(SAct::kFlareBias);
			buttons.push_back(std::format("{}: {:.1f} ({})...", Tr("$MSK_HipEaseText", "Room around the hips"), res.hipEase, SourceLabel(res.hipEaseSource)));
			actions.push_back(SAct::kHip);

			if (a_scope != Scope::kGlobal) {
				buttons.push_back(Tr("$MSK_MenuBtnResetShape", "Reset Skirt Settings"));
				actions.push_back(SAct::kReset);
			}
			buttons.push_back(Tr("$MSK_MenuBtnBack", "Back"));
			actions.push_back(SAct::kBack);

			ShowMenu(body, buttons, [a_actorId, a_armorId, a_scope, actions](std::int32_t a_idx) {
				if (a_idx < 0 || static_cast<std::size_t>(a_idx) >= actions.size()) {
					return;
				}
				auto act = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
				auto arm = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
				switch (actions[static_cast<std::size_t>(a_idx)]) {
				case SAct::kLen:
					OpenLengthSubMenu(a_actorId, a_armorId, a_scope);
					break;
				case SAct::kFlare:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kFlareAngle);
					break;
				case SAct::kFlareStart:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kFlareStart);
					break;
				case SAct::kFlareCurve:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kFlareCurve);
					break;
				case SAct::kFlareBias:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kFlareBias);
					break;
				case SAct::kHip:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kHipEase);
					break;
				case SAct::kReset: {
					auto fn = [](Overrides::Rule& r) {
						r.lengthPct.reset();
						r.hipEase.reset();
						r.flareAngle.reset();
						r.flareStart.reset();
						r.flareCurve.reset();
						r.flareBias.reset();
					};
					if (a_scope == Scope::kNpc && act) {
						Overrides::UpdateNpc(act, fn);
					} else if (a_scope == Scope::kOutfit && arm) {
						Overrides::UpdateOutfit(arm, fn);
					}
					ApplyReprocess(a_actorId, a_armorId, a_scope);
					OpenFlareSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				default:
					if (a_scope == Scope::kGlobal) {
						OpenGlobalMenu(a_actorId);
					} else if (act) {
						OpenForActor(act);
					}
					break;
				}
			});
		}

		void OpenDetailSubMenu(RE::FormID a_actorId, RE::FormID a_armorId, Scope a_scope)
		{
			auto actor = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
			auto armor = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
			if (a_scope == Scope::kNpc && !actor) {
				return;
			}
			if (a_scope == Scope::kOutfit && !armor) {
				RE::SendHUDMessage::ShowHUDMessage(Tr("$MSK_MenuNoOutfit", "MiniSkirt: Target is not wearing a body outfit.").c_str());
				return;
			}

			const auto gdef = Probe::GetGlobalDefaults(actor);
			const auto res = (a_scope == Scope::kGlobal) ? Overrides::Resolve(nullptr, nullptr, gdef) : Overrides::Resolve(actor, armor, gdef);
			const auto cutStr = res.hemStyle == 0 ? Tr("$MSK_CutOptRoughText", "Rough") : Tr("$MSK_CutOptLevelText", "Level");
			const bool elderlyExcl = Probe::GlobalExcludeElderly();

			bool scopeEnabled = gdef.enabled;
			if (a_scope == Scope::kOutfit) {
				const auto r = Overrides::GetOutfitRule(armor);
				scopeEnabled = !r || !r->enabled.has_value() || *r->enabled;
			} else if (a_scope == Scope::kNpc) {
				const auto r = Overrides::GetNpcRule(actor);
				scopeEnabled = (r && r->enabled.has_value()) ? *r->enabled : res.enabled;
			}

			const std::string body = std::format("{}\n{}", Tr("$MSK_MenuMoreTitle", "More Settings"), TargetHeader(actor, armor, a_scope));

			enum class DAct
			{
				kEnableMod,
				kCut,
				kReplaceLegs,
				kUnderwear,
				kGap,
				kGapStiff,
				kElderly,
				kReset,
				kBack,
			};
			std::vector<std::string> buttons;
			std::vector<DAct>        actions;

			buttons.push_back(std::format("[{}] {}", scopeEnabled ? "x" : " ", Tr("$MSK_MenuBtnApply", "Enable MiniSkirt Mod")));
			actions.push_back(DAct::kEnableMod);

			if (scopeEnabled) {
				buttons.push_back(std::format("{}: {} ({})", Tr("$MSK_CutStyleText", "Hem cut"), cutStr, SourceLabel(res.hemStyleSource)));
				actions.push_back(DAct::kCut);
				buttons.push_back(std::format("[{}] {} ({})", res.replaceLegs ? "x" : " ", Tr("$MSK_MenuBtnLegs", "Own body legs"), SourceLabel(res.replaceLegsSource)));
				actions.push_back(DAct::kReplaceLegs);
				if (res.replaceLegs) {
					buttons.push_back(std::format("[{}] {} ({})", res.underwear ? "x" : " ", Tr("$MSK_UnderwearText", "Wear underwear"), SourceLabel(res.underwearSource)));
					actions.push_back(DAct::kUnderwear);
					buttons.push_back(std::format("{}: {:.1f} ({})...", Tr("$MSK_MenuBtnGap", "Skirt/leg gap"), res.skirtGap, SourceLabel(res.skirtGapSource)));
					actions.push_back(DAct::kGap);
					buttons.push_back(std::format("{}: {:.1f} ({})...", Tr("$MSK_MenuBtnGapStiff", "Gap (stiff skirts)"), res.skirtGapNoBone, SourceLabel(res.skirtGapNoBoneSource)));
					actions.push_back(DAct::kGapStiff);
				}

				if (a_scope == Scope::kGlobal) {
					buttons.push_back(std::format("[{}] {}", elderlyExcl ? "x" : " ", Tr("$MSK_ElderlyText", "Exclude elderly women")));
					actions.push_back(DAct::kElderly);
				} else {
					buttons.push_back(Tr("$MSK_MenuBtnResetMore", "Reset Detail Settings"));
					actions.push_back(DAct::kReset);
				}
			}
			buttons.push_back(Tr("$MSK_MenuBtnBack", "Back"));
			actions.push_back(DAct::kBack);

			ShowMenu(body, buttons, [a_actorId, a_armorId, a_scope, scopeEnabled, curCut = res.hemStyle, curRL = res.replaceLegs, curUw = res.underwear, elderlyExcl, actions](std::int32_t a_idx) {
				if (a_idx < 0 || static_cast<std::size_t>(a_idx) >= actions.size()) {
					return;
				}
				auto act = a_actorId ? RE::TESForm::LookupByID<RE::Actor>(a_actorId) : nullptr;
				auto arm = a_armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(a_armorId) : nullptr;
				switch (actions[static_cast<std::size_t>(a_idx)]) {
				case DAct::kEnableMod: {
					const bool nextEn = !scopeEnabled;
					if (a_scope == Scope::kGlobal) {
						Probe::UpdateGlobalSetting("bEnabled", nextEn ? "1" : "0");
					} else if (a_scope == Scope::kNpc && act) {
						Overrides::SetNpcEnabled(act, nextEn);
						ApplyReprocess(a_actorId, a_armorId, a_scope);
					} else if (a_scope == Scope::kOutfit && arm) {
						Overrides::SetOutfitEnabled(arm, nextEn);
						ApplyReprocess(a_actorId, a_armorId, a_scope);
					}
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				case DAct::kCut: {
					const int nextCut = curCut == 0 ? 1 : 0;
					if (a_scope == Scope::kGlobal) {
						Probe::UpdateGlobalSetting("iHemStyle", std::to_string(nextCut));
					} else {
						auto fn = [nextCut](Overrides::Rule& r) { r.hemStyle = nextCut; };
						if (a_scope == Scope::kNpc && act) {
							Overrides::UpdateNpc(act, fn);
						} else if (a_scope == Scope::kOutfit && arm) {
							Overrides::UpdateOutfit(arm, fn);
						}
						ApplyReprocess(a_actorId, a_armorId, a_scope);
					}
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				case DAct::kReplaceLegs: {
					const bool nextRL = !curRL;
					if (a_scope == Scope::kGlobal) {
						Probe::UpdateGlobalSetting("bReplaceLegs", nextRL ? "1" : "0");
					} else {
						auto fn = [nextRL](Overrides::Rule& r) { r.replaceLegs = nextRL; };
						if (a_scope == Scope::kNpc && act) {
							Overrides::UpdateNpc(act, fn);
						} else if (a_scope == Scope::kOutfit && arm) {
							Overrides::UpdateOutfit(arm, fn);
						}
						ApplyReprocess(a_actorId, a_armorId, a_scope);
					}
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				case DAct::kUnderwear: {
					const bool nextUw = !curUw;
					if (a_scope == Scope::kGlobal) {
						Probe::UpdateGlobalSetting("bUnderwear", nextUw ? "1" : "0");
					} else {
						auto fn = [nextUw](Overrides::Rule& r) { r.underwear = nextUw; };
						if (a_scope == Scope::kNpc && act) {
							Overrides::UpdateNpc(act, fn);
						} else if (a_scope == Scope::kOutfit && arm) {
							Overrides::UpdateOutfit(arm, fn);
						}
						ApplyReprocess(a_actorId, a_armorId, a_scope);
					}
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				case DAct::kGap:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kSkirtGap);
					break;
				case DAct::kGapStiff:
					OpenFloatSubMenu(a_actorId, a_armorId, a_scope, FloatField::kSkirtGapNoBone);
					break;
				case DAct::kElderly:
					Probe::UpdateGlobalSetting("bExcludeElderly", elderlyExcl ? "0" : "1");
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				case DAct::kReset: {
					auto fn = [](Overrides::Rule& r) {
						r.hemStyle.reset();
						r.replaceLegs.reset();
						r.underwear.reset();
						r.skirtGap.reset();
						r.skirtGapNoBone.reset();
					};
					if (a_scope == Scope::kNpc && act) {
						Overrides::UpdateNpc(act, fn);
					} else if (a_scope == Scope::kOutfit && arm) {
						Overrides::UpdateOutfit(arm, fn);
					}
					ApplyReprocess(a_actorId, a_armorId, a_scope);
					OpenDetailSubMenu(a_actorId, a_armorId, a_scope);
					break;
				}
				default:
					if (a_scope == Scope::kGlobal) {
						OpenGlobalMenu(a_actorId);
					} else if (act) {
						OpenForActor(act);
					}
					break;
				}
			});
		}

		void OpenGlobalMenu(RE::FormID a_returnActorId)
		{
			const auto        gdef = Probe::GetGlobalDefaults(nullptr);
			const std::string status = gdef.enabled ?
			                               std::format("{}: {:.0f}%", Tr("$MSK_MenuLenLabel", "Length"), gdef.lengthPct) :
			                               Tr("$MSK_MenuExcluded", "Off");
			const std::string body = std::format("{}\n{}", Tr("$MSK_MenuGlobalTitle", "Settings for All (Global)"), status);

			enum class GAct
			{
				kShape,
				kMore,
				kExit,
			};
			std::vector<std::string> buttons;
			std::vector<GAct>        actions;

			if (gdef.enabled) {
				buttons.push_back(Tr("$MSK_MenuBtnSubShape", "Adjust Skirt..."));
				actions.push_back(GAct::kShape);
			}
			buttons.push_back(Tr("$MSK_MenuBtnSubMore", "More Settings..."));
			actions.push_back(GAct::kMore);
			buttons.push_back(a_returnActorId ? Tr("$MSK_MenuBtnBack", "Back") : Tr("$MSK_MenuBtnClose", "Close"));
			actions.push_back(GAct::kExit);

			ShowMenu(body, buttons, [a_returnActorId, actions](std::int32_t a_idx) {
				if (a_idx < 0 || static_cast<std::size_t>(a_idx) >= actions.size()) {
					return;
				}
				switch (actions[static_cast<std::size_t>(a_idx)]) {
				case GAct::kShape:
					OpenFlareSubMenu(a_returnActorId, 0, Scope::kGlobal);
					break;
				case GAct::kMore:
					OpenDetailSubMenu(a_returnActorId, 0, Scope::kGlobal);
					break;
				default:
					if (a_returnActorId) {
						if (auto act = RE::TESForm::LookupByID<RE::Actor>(a_returnActorId)) {
							OpenForActor(act);
						}
					}
					break;
				}
			});
		}

		class InputSink : public RE::BSTEventSink<RE::InputEvent*>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
			{
				if (!a_event) {
					return RE::BSEventNotifyControl::kContinue;
				}
				const int hotkey = Probe::TargetHotkey();
				if (hotkey <= 0) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto ui = RE::UI::GetSingleton();
				if (!ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::Console::MENU_NAME) || ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				for (auto* ev = *a_event; ev; ev = ev->next) {
					if (ev->eventType != RE::INPUT_EVENT_TYPE::kButton) {
						continue;
					}
					auto* btn = ev->AsButtonEvent();
					if (!btn || !btn->IsDown()) {
						continue;
					}
					if (btn->GetDevice() == RE::INPUT_DEVICE::kKeyboard && static_cast<int>(btn->GetIDCode()) == hotkey) {
						OpenForLookedAt();
						break;
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		class SpellCastSink : public RE::BSTEventSink<RE::TESSpellCastEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event, RE::BSTEventSource<RE::TESSpellCastEvent>*) override
			{
				if (!a_event || !a_event->object || !a_event->object->IsPlayerRef()) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto dh = RE::TESDataHandler::GetSingleton();
				auto power = dh ? dh->LookupForm<RE::SpellItem>(kAdjustPowerLocalId, kPluginName) : nullptr;
				if (power && a_event->spell == power->GetFormID()) {
					OpenForLookedAt();
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};

		InputSink         g_inputSink;
		SpellCastSink     g_spellSink;
		MenuOpenCloseSink g_menuSink;
		bool              g_installed = false;
	}

	void Install()
	{
		if (g_installed) {
			return;
		}
		g_installed = true;

		EnsureTranslations();

		if (auto ui = RE::UI::GetSingleton()) {
			if (!REL::Module::IsVR()) {
				ui->Register(kCursorHoldMenuName, CursorHoldMenu::Create);
			}
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_menuSink);
		}
		if (auto idm = RE::BSInputDeviceManager::GetSingleton()) {
			idm->AddEventSink(&g_inputSink);
			logger::info("TargetMenu: ホットキー入力を購読しました");
		}
		if (auto src = RE::ScriptEventSourceHolder::GetSingleton()) {
			src->AddEventSink<RE::TESSpellCastEvent>(&g_spellSink);
			logger::info("TargetMenu: 調整パワー（VR/パッド向け）の詠唱イベントを購読しました");
		}
	}

	void OpenForLookedAt()
	{
		auto actor = FindLookedAtFemale();
		if (!actor) {
			// 目の前に女性 NPC がいなくても、全体設定メニューをそのまま開けるようにする
			OpenGlobalMenu(0);
			return;
		}
		OpenForActor(actor);
	}

	void OpenForActor(RE::Actor* a_actor)
	{
		if (!IsValidFemaleTarget(a_actor)) {
			OpenGlobalMenu(0);
			return;
		}
		const auto actorId = a_actor->GetFormID();
		auto       armor = a_actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
		const auto armorId = armor ? armor->GetFormID() : 0u;

		const auto        gdef = Probe::GetGlobalDefaults(a_actor);
		const std::string npcName = a_actor->GetDisplayFullName();
		const std::string armName = armor && armor->GetName() && *armor->GetName() ? armor->GetName() : "(None)";

		if (!gdef.enabled) {
			const std::string body = std::format("MiniSkirt: {}\n{}: {}\n\n{}", npcName, Tr("$MSK_MenuOutfitLabel", "Outfit"), armName,
				Tr("$MSK_MenuGlobalDisabled", "MiniSkirt is disabled in MCM. Enable it in MCM to adjust settings."));
			std::vector<std::string> buttons = {
				Tr("$MSK_MenuBtnGlobal", "Settings for All (Global)..."),
				Tr("$MSK_MenuBtnClose", "Close"),
			};
			ShowMenu(body, buttons, [actorId](std::int32_t a_idx) {
				if (a_idx == 0) {
					OpenGlobalMenu(actorId);
				}
			});
			return;
		}

		const auto        res = Overrides::Resolve(a_actor, armor, gdef);
		const std::string status = res.enabled ?
		                               std::format("{}: {:.0f}% ({})", Tr("$MSK_MenuLenLabel", "Length"), res.lengthPct, SourceLabel(res.lengthSource)) :
		                               std::format("{} ({})", Tr("$MSK_MenuExcluded", "Off"), SourceLabel(res.enabledSource));

		const std::string body = std::format("MiniSkirt: {}\n{}: {}\n{}", npcName, Tr("$MSK_MenuOutfitLabel", "Outfit"), armName, status);

		const auto npcRule = Overrides::GetNpcRule(a_actor);
		const auto armRule = Overrides::GetOutfitRule(armor);
		const bool npcOverride = npcRule.has_value();
		const bool armOverride = armRule.has_value();
		const bool npcApply = (npcOverride && npcRule->enabled.has_value()) ? *npcRule->enabled : res.enabled;
		const bool armApply = armOverride ? (!armRule->enabled.has_value() || *armRule->enabled) : true;

		enum class Act
		{
			kGlobal,
			kOutOverride,
			kOutShape,
			kOutMore,
			kNpcOverride,
			kNpcShape,
			kNpcMore,
			kClose,
		};
		std::vector<std::string> buttons;
		std::vector<Act>         actions;

		const std::string subShape = std::format("    - {}", Tr("$MSK_MenuBtnSubShape", "Adjust Skirt..."));
		const std::string subMore = std::format("    - {}", Tr("$MSK_MenuBtnSubMore", "More Settings..."));

		// 広い範囲 → 狭い範囲の順（全体 → この衣装 → この NPC）
		buttons.push_back(Tr("$MSK_MenuBtnGlobal", "Settings for All (Global)..."));
		actions.push_back(Act::kGlobal);

		if (armor) {
			buttons.push_back(std::format("[{}] {}", armOverride ? "x" : " ", Tr("$MSK_MenuBtnOutOverride", "Override for this Outfit")));
			actions.push_back(Act::kOutOverride);
			if (armOverride) {
				if (armApply) {
					buttons.push_back(subShape);
					actions.push_back(Act::kOutShape);
				}
				buttons.push_back(subMore);
				actions.push_back(Act::kOutMore);
			}
		}

		buttons.push_back(std::format("[{}] {}", npcOverride ? "x" : " ", Tr("$MSK_MenuBtnNpcOverride", "Override for this NPC")));
		actions.push_back(Act::kNpcOverride);
		if (npcOverride) {
			if (npcApply) {
				buttons.push_back(subShape);
				actions.push_back(Act::kNpcShape);
			}
			buttons.push_back(subMore);
			actions.push_back(Act::kNpcMore);
		}

		buttons.push_back(Tr("$MSK_MenuBtnClose", "Close"));
		actions.push_back(Act::kClose);

		const bool curEffective = res.enabled;
		ShowMenu(body, buttons, [actorId, armorId, npcOverride, armOverride, curEffective, actions](std::int32_t a_idx) {
			if (a_idx < 0 || static_cast<std::size_t>(a_idx) >= actions.size()) {
				return;
			}
			auto act = RE::TESForm::LookupByID<RE::Actor>(actorId);
			auto arm = armorId ? RE::TESForm::LookupByID<RE::TESObjectARMO>(armorId) : nullptr;
			if (!act) {
				return;
			}
			switch (actions[static_cast<std::size_t>(a_idx)]) {
			case Act::kGlobal:
				OpenGlobalMenu(actorId);
				break;
			case Act::kOutOverride:
				if (arm) {
					if (armOverride) {
						Overrides::ClearOutfit(arm);
						Probe::ReprocessByArmorNow(armorId);
					} else {
						Overrides::SetOutfitEnabled(arm, true);
					}
				}
				OpenForActor(act);
				break;
			case Act::kOutShape:
				OpenFlareSubMenu(actorId, armorId, Scope::kOutfit);
				break;
			case Act::kOutMore:
				OpenDetailSubMenu(actorId, armorId, Scope::kOutfit);
				break;
			case Act::kNpcOverride:
				if (npcOverride) {
					Overrides::ClearNpc(act);
					Probe::ReprocessActorNow(actorId);
				} else {
					Overrides::SetNpcEnabled(act, curEffective);
				}
				OpenForActor(act);
				break;
			case Act::kNpcShape:
				OpenFlareSubMenu(actorId, armorId, Scope::kNpc);
				break;
			case Act::kNpcMore:
				OpenDetailSubMenu(actorId, armorId, Scope::kNpc);
				break;
			default:
				break;
			}
		});
	}
}
