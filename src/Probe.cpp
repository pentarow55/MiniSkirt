// 実験: 女性 NPC の 3D が読み込まれたら、着ている物のスキン頂点（NiSkinPartition）を読み、
// スカートと判定したら腰より下を縮めて書き戻す。何が読めて何が書けるかを MiniSkirt.log に出す。

#include "PCH.h"

#include "Band.h"
#include "DevFlags.h"
#include "Layout.h"
#include "Overrides.h"
#include "Skirt.h"
#include "TargetMenu.h"
#include "Underwear.h"
#include "Verts.h"

#include <d3d11.h>
#include <set>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <deque>
#include <mutex>
#include <fstream>
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <functional>
#include <unordered_map>

namespace Probe
{
	namespace
	{
		struct Cfg
		{
			bool  apply{ true };
			bool  enabled{ true };         // MCM の「有効」。無効にすると全員を元のロングに戻して帯を外す
			float waist{ 70.0f };
			float lengthPct{ 40.0f };      // スカート丈（ウエストバンドの上端を 0、標準の長いドレスのすそ（高さ 6）を 100 とした %。100 は元の長さのまま）
			float hem{ 65.0f };            // 縮めたあとのすその高さ（足元 0・頭のてっぺん ≒ 128）。lengthPct から求める
			bool  excludeElderly{ false }; // 年配の女性（種族が Elder）は何もしない
			float hipEase{ 1.0f };         // A ライン: お尻まわりのゆとり（帯の体のいちばん外からの幅）
			float flareAngle{ 5.0f };      // A ライン: 裾の広がり角度（度。0 でまっすぐ下）
			float flareStart{ 20.0f };     // 広がり開始位置（0=ハイウエスト..20=標準ウエスト..100=太もも寄り）
			float flareCurve{ 0.0f };      // カーブの形（-50..+50）
			float flareBias{ 0.0f };       // 張り出す位置（-50=上寄り..+50=下寄り）
			float bandTop{ 78.0f };      // 帯（足首から）の上端。全 NPC 共通（体 nif ごとにファイル 1 個）
			bool  remapWeights{ true };  // 縮めた頂点の骨の重みを、動かした先の高さの重みに写し替える
			float skirtGap{ 1.0f };        // スカートを帯の体から離す幅（スカートにお尻の揺れ骨があるとき）
			float skirtGapNoBone{ 1.0f };  // 同（お尻の揺れ骨が無く、お尻の揺れに追従できないとき）
			bool  freezeJiggle{ false };   // 帯の揺れ骨を止める（最後の手段。全 NPC 共通）
			bool  replaceLegs{ true };     // 本人の脚（帯）に置き換える。オフなら服の元の脚を残す
			bool  underwear{ true };       // スカートの中に下着を着ける（帯の元を下着つきの体にする）
			bool  bodyWeights{ true };     // お尻の揺れ骨が無い服で、体に近いスカートの頂点に体の重みを混ぜる（姿勢でお尻が突き抜けない）
			bool  weldCeiling{ true };     // スカートの中の「下向きの水平な面」（覗くと黒い天井になる）を面積 0 にする
			bool  twoSided{ true };        // スカートの shape を両面描画にする（裏側の布が見えるように）
			bool  cutCloth{ true };        // 裾より下の布を縮めず切る（縮めると布が腰に溜まり、覗くと黒い塊になる）
			int   hemStyle{ 1 };           // 裾の切り方: 0 = ラフ / 1 = 水平（既定）
			int   targetHotkey{ 87 };      // 目の前の NPC の個別設定メニューを開くキー（DXScanCode。既定 87 = F11、0 で無効）
			bool  learnAdjustPower{ false };  // VR・パッド向けの調整パワーを習得する
#ifdef MINISKIRT_DEVTOOLS
			bool  debugLog{ true };        // 詳しいログ（NPC ごとの判定・帯・時間の内訳）も出す。開発用のビルドでは既定で出す
#else
			bool  debugLog{ false };       // 詳しいログ（NPC ごとの判定・帯・時間の内訳）も出す（ini debug_log）
#endif
		};
		Cfg g_cfg;
		float g_curLengthPct{ 40.0f };  // 現在処理中の NPC に適用するスカート丈（%）
		float g_curHem{ 65.0f };        // 現在処理中の NPC に適用するすその高さ
		int   g_curHemStyle{ 1 };       // 現在処理中の NPC に適用する裾の切り方

		std::string Trim(std::string a_s)
		{
			const auto b = a_s.find_first_not_of(" \t\r");
			const auto e = a_s.find_last_not_of(" \t\r");
			return b == std::string::npos ? std::string() : a_s.substr(b, e - b + 1);
		}

		// 「キー=値」の ini を読む（[節] と ; のコメントは飛ばす）。読めたら true
		bool ReadIni(const char* a_path, const std::function<void(const std::string&, const std::string&)>& a_fn)
		{
			std::ifstream f(a_path);
			if (!f) {
				return false;
			}
			std::string line;
			while (std::getline(f, line)) {
				line = Trim(line);
				if (line.empty() || line[0] == ';' || line[0] == '[') {
					continue;
				}
				const auto eq = line.find('=');
				if (eq == std::string::npos) {
					continue;
				}
				a_fn(Trim(line.substr(0, eq)), Trim(line.substr(eq + 1)));
			}
			return true;
		}

		float F(const std::string& a_v) { return static_cast<float>(std::atof(a_v.c_str())); }

		// スカート丈（%）→ すその高さ。ウエストバンドの上端（高さ 78）を 0%、バニラの長いドレスの標準のすそ（高さ 6、床から約 8 cm）を 100% とする。
		// バニラでスカートと判定した服 123 着のすその高さは中央値 6.1、104 着が 5〜10（床まで届く服は無い）。床を 100% にすると 92% 前後から上が効かなかった。
		// 物差しは身長 165 cm（= 頭のてっぺん 128）の標準の体で、1% = 0.72 単位 ≒ 0.93 cm。
		// 目安: 10% → 70.8（最短）、17 → 65.8（お尻がぎりぎり隠れる。1.0 の最短 16 cm とほぼ同じ）、27 → 58.6（太ももの付け根の下）、43 → 47（太ももの真ん中）、
		// 49 → 42.7（ひざの少し上）、56 → 37.7（ひざ）。
		// 100% はどのスカートも元の長さのまま（床まで届く服でも切らず、形も変えない。脚だけ体の脚にする。FullLength）
		// 1.0 の cm の値（MCM の fSkirtLength）はそのまま % として読む（少し長めになるだけ。ユーザーの判断）
		constexpr float kWaistbandZ = 78.0f;
		constexpr float kFullHemZ = 6.0f;
		constexpr float kLengthMinPct = 10.0f;
		constexpr float kLengthMaxPct = 100.0f;
		constexpr float kCmPerUnit = 165.0f / 128.0f;
		float           HemFromLength(float a_pct)
		{
			return kWaistbandZ - (kWaistbandZ - kFullHemZ) * (std::clamp)(a_pct, kLengthMinPct, kLengthMaxPct) / 100.0f;
		}
		bool FullLength() { return g_curLengthPct >= kLengthMaxPct; }
		bool  B(const std::string& a_v) { return std::atoi(a_v.c_str()) != 0 || a_v == "true" || a_v == "True"; }

		// MCM Helper がユーザーの変えた値を書くファイル（MCM が無い環境では無い）
		const char* kMcmSettings = "Data/MCM/Settings/MiniSkirt.ini";

		// 既定の ini（SKSE\Plugins\MiniSkirt.ini）を読み、そのあと MCM の設定ファイルがあれば上書きする
		void LoadCfg()
		{
			g_cfg = Cfg{};
			ReadIni("Data/SKSE/Plugins/MiniSkirt.ini", [](const std::string& key, const std::string& val) {
				if (key == "apply") {
					g_cfg.apply = B(val);
				} else if (key == "waist") {
					g_cfg.waist = F(val);
				} else if (key == "skirt_length") {
					g_cfg.lengthPct = F(val);
				} else if (key == "skirt_length_cm") {  // 1.0 の ini（cm）。% に換算する
					g_cfg.lengthPct = F(val) / kCmPerUnit / (kWaistbandZ - kFullHemZ) * 100.0f;
				} else if (key == "exclude_elderly") {
					g_cfg.excludeElderly = B(val);
				} else if (key == "hip_ease") {
					g_cfg.hipEase = (std::max)(0.0f, F(val));
				} else if (key == "flare_angle") {
					g_cfg.flareAngle = (std::clamp)(F(val), 0.0f, 60.0f);
				} else if (key == "flare_start") {
					g_cfg.flareStart = (std::clamp)(F(val), 0.0f, 100.0f);
				} else if (key == "flare_curve") {
					g_cfg.flareCurve = (std::clamp)(F(val), -50.0f, 50.0f);
				} else if (key == "flare_bias") {
					g_cfg.flareBias = (std::clamp)(F(val), -50.0f, 50.0f);
				} else if (key == "remap_weights") {
					g_cfg.remapWeights = B(val);
				} else if (key == "band_top") {
					g_cfg.bandTop = F(val);
				} else if (key == "skirt_gap") {
					g_cfg.skirtGap = F(val);
				} else if (key == "skirt_gap_nobone") {
					g_cfg.skirtGapNoBone = F(val);
				} else if (key == "band_freeze_jiggle") {
					g_cfg.freezeJiggle = B(val);
				} else if (key == "replace_legs") {
					g_cfg.replaceLegs = B(val);
				} else if (key == "underwear") {
					g_cfg.underwear = B(val);
				} else if (key == "two_sided") {
					g_cfg.twoSided = B(val);
				} else if (key == "body_weights") {
					g_cfg.bodyWeights = B(val);
				} else if (key == "weld_ceiling") {
					g_cfg.weldCeiling = B(val);
				} else if (key == "cut_cloth") {
					g_cfg.cutCloth = B(val);
				} else if (key == "hem_style") {
					g_cfg.hemStyle = std::atoi(val.c_str());
				} else if (key == "debug_log") {
					g_cfg.debugLog = B(val);
				}
			});
			const bool mcm = ReadIni(kMcmSettings, [](const std::string& key, const std::string& val) {
				if (key == "bEnabled") {
					g_cfg.enabled = B(val);
				} else if (key == "fSkirtLength") {
					// 1.0 では cm、1.1 から %。更新前に MCM で選んだ値はそのまま % として読む（1% ≒ 0.93 cm なので少し長めになる。気に入らなければ短くすればよい）
					g_cfg.lengthPct = F(val);
				} else if (key == "bExcludeElderly") {
					g_cfg.excludeElderly = B(val);
				} else if (key == "fHipEase") {
					g_cfg.hipEase = (std::max)(0.0f, F(val));
				} else if (key == "fFlareAngle") {
					g_cfg.flareAngle = (std::clamp)(F(val), 0.0f, 60.0f);
				} else if (key == "fFlareStart") {
					g_cfg.flareStart = (std::clamp)(F(val), 0.0f, 100.0f);
				} else if (key == "fFlareCurve") {
					g_cfg.flareCurve = (std::clamp)(F(val), -50.0f, 50.0f);
				} else if (key == "fFlareBias") {
					g_cfg.flareBias = (std::clamp)(F(val), -50.0f, 50.0f);
				} else if (key == "fBandTop") {
					g_cfg.bandTop = F(val);
				} else if (key == "fSkirtGap") {
					g_cfg.skirtGap = F(val);
				} else if (key == "fSkirtGapNoBone") {
					g_cfg.skirtGapNoBone = F(val);
				} else if (key == "bReplaceLegs") {
					g_cfg.replaceLegs = B(val);
				} else if (key == "bUnderwear") {
					g_cfg.underwear = B(val);
				} else if (key == "iHemStyle") {
					g_cfg.hemStyle = std::atoi(val.c_str());
				} else if (key == "iTargetHotkey") {
					g_cfg.targetHotkey = std::atoi(val.c_str());
				} else if (key == "bLearnAdjustPower") {
					g_cfg.learnAdjustPower = B(val);
				}
			});
			g_cfg.hemStyle = (std::clamp)(g_cfg.hemStyle, 0, 1);
			g_cfg.lengthPct = (std::clamp)(g_cfg.lengthPct, kLengthMinPct, kLengthMaxPct);
			g_cfg.hem = HemFromLength(g_cfg.lengthPct);
			g_curLengthPct = g_cfg.lengthPct;
			g_curHem = g_cfg.hem;
			// 普段は要点だけをログに出す（NPC ごとの細かいログは debug。ini の debug_log=1 で出す）
			spdlog::set_level(g_cfg.debugLog ? spdlog::level::debug : spdlog::level::info);
			logger::info("設定: 有効={} スカート丈 {}%（すその高さ hem={:.1f}{}）、お尻のゆとり hip_ease={}、広がり角度 flare_angle={}°、下着を着ける={}、年配の女性を外す={}（MCM の設定ファイル {}）", g_cfg.enabled,
				g_cfg.lengthPct, g_cfg.hem, FullLength() ? "、元の長さのまま脚だけ体の脚にする" : "", g_cfg.hipEase, g_cfg.flareAngle,
				g_cfg.underwear, g_cfg.excludeElderly, mcm ? "あり" : "なし");
			logger::info("設定: apply={} waist={} hem={} band_top={} remap_weights={} skirt_gap={} skirt_gap_nobone={} band_freeze_jiggle={}", g_cfg.apply,
				g_cfg.waist, g_cfg.hem, g_cfg.bandTop, g_cfg.remapWeights, g_cfg.skirtGap, g_cfg.skirtGapNoBone, g_cfg.freezeJiggle);
		}

		// 書き換え済みの頂点バッファ（二重に縮めない）
		bool                  g_shortened = false;  // いま処理中の NPC で縮めたか（判定だけの回では、スカートがあるか）
		bool                  g_dry = false;        // 判定だけの回（縮めない。帯を用意できてから縮める）
		bool                  g_anyCut = false;     // いま処理中の NPC で、裾を切ったスカートがあるか（無ければ A ラインにしない）
		bool                  g_pants = false;      // 肌でない shape で脚が分かれている物（ズボン・脚甲）があったか。あれば、スカートの中が素肌でない（下にズボンをはいている）ので対象外。服も鎧も
		bool                  g_armorMode = false;  // いま処理中の NPC の体スロットが鎧（MCM で鎧も対象にしているとき）。判定の広がりを問わない
		std::vector<RE::BSGeometry*> g_skirts;     // いま処理中の NPC のスカートの shape
		// ログを小さく保つ: NPC ごとに前に書いた内容を覚え、同じなら普段のログ（info）には書かない（3D の作り直しのたびの再処理で同じ行が並んだ）
		std::unordered_map<RE::FormID, std::string> g_lastHead, g_lastResult;
		bool                                        Changed(std::unordered_map<RE::FormID, std::string>& a_map, RE::FormID a_id, std::string a_text)
		{
			auto& last = a_map[a_id];
			if (last == a_text) {
				return false;
			}
			last = std::move(a_text);
			return true;
		}
		float                        g_hemNew = 1e9f;  // いま処理中の NPC の縮めたあとの裾の高さ（いちばん低いもの）
		// 判定だけの回にかかった時間（マイクロ秒）: 袖の見分け・形の判定・ズボンの検出。重さを確かめるためにログに出す
		long long g_usSleeve = 0, g_usAnalyze = 0, g_usTubes = 0;
		auto      UsSince(std::chrono::steady_clock::time_point a_t0)
		{
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - a_t0).count();
		}


		// 縮めて動いた頂点の皮の重みを、動かした先の高さに合わせる（viewer/skirt.py の remap_weights）。
		// 動いた頂点ごとに、縮める前の頂点のうち新しい位置にいちばん近い頂点の重みと骨を写す。
		// 頂点の骨番号は区画ごとの骨の一覧（Partition::bones）の番号なので、写す元と先の区画が違えば番号を付け替える。
		// 付け替えられない頂点（先の区画にその骨が無い）は元のまま
		void RemapWeights(RE::BSGraphics::TriShape* a_buf, RE::NiSkinPartition* a_part, const std::vector<Skirt::Vec3>& a_pos0,
			const std::vector<Skirt::Vec3>& a_pos1, const std::vector<float>& a_sleeve)
		{
			auto       desc = a_buf->vertexDesc;
			const auto stride = desc.GetSize();
			if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED)) {
				logger::debug("    重み: 皮の重みが無い頂点なので写さない");
				return;
			}
			const auto off = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
			const auto n = static_cast<std::uint32_t>(a_pos0.size());
			if (off + 12 > stride) {
				logger::debug("    重み: 重みの位置 {} が頂点の大きさ {} を超えるので写さない", off, stride);
				return;
			}
			// 頂点 → 区画（区画ごとの面の番号から）
			std::vector<int> partOf(n, -1);
			for (std::uint32_t i = 0; i < a_part->numPartitions; ++i) {
				auto& p = a_part->partitions[i];
				if (!p.buffData || !p.buffData->rawIndexData || !p.bones) {
					logger::debug("    重み: 区画{} の面か骨の一覧が無いので写さない", i);
					return;
				}
				for (std::uint32_t t = 0; t < static_cast<std::uint32_t>(p.triangles) * 3; ++t) {
					const auto v = p.buffData->rawIndexData[t];
					if (v < n) {
						partOf[v] = static_cast<int>(i);
					}
				}
			}
			// 元の重み（写している途中で元が書き換わらないように）
			auto* raw = a_buf->rawVertexData;
			std::vector<std::uint8_t> orig(static_cast<std::size_t>(n) * 12);
			for (std::uint32_t v = 0; v < n; ++v) {
				std::memcpy(&orig[static_cast<std::size_t>(v) * 12], raw + static_cast<std::size_t>(v) * stride + off, 12);
			}
			// 縮める前の位置を高さ順に並べ、近い頂点を高さの近い方から探す
			std::vector<std::uint32_t> order(n);
			for (std::uint32_t v = 0; v < n; ++v) {
				order[v] = v;
			}
			std::sort(order.begin(), order.end(), [&](auto a, auto b) { return a_pos0[a].z < a_pos0[b].z; });
			std::vector<float> zs(n);
			for (std::uint32_t k = 0; k < n; ++k) {
				zs[k] = a_pos0[order[k]].z;
			}
			int moved = 0, copied = 0, failed = 0, noPart = 0;
			for (std::uint32_t v = 0; v < n; ++v) {
				if (std::fabs(a_pos1[v].z - a_pos0[v].z) <= 0.01f || (a_sleeve.size() == n && a_sleeve[v] > 0.01f)) {
					continue;
				}
				++moved;
				const auto& q = a_pos1[v];
				const auto  start = static_cast<std::ptrdiff_t>(std::lower_bound(zs.begin(), zs.end(), q.z) - zs.begin());
				float       best = 1e30f;
				std::int64_t bu = -1;
				for (std::ptrdiff_t k = start; k < static_cast<std::ptrdiff_t>(n); ++k) {
					const float dz = zs[k] - q.z;
					if (dz * dz >= best) {
						break;
					}
					const auto& p = a_pos0[order[k]];
					const float d = (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + dz * dz;
					if (d < best) {
						best = d;
						bu = order[k];
					}
				}
				for (std::ptrdiff_t k = start - 1; k >= 0; --k) {
					const float dz = q.z - zs[k];
					if (dz * dz >= best) {
						break;
					}
					const auto& p = a_pos0[order[k]];
					const float d = (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + dz * dz;
					if (d < best) {
						best = d;
						bu = order[k];
					}
				}
				if (bu < 0) {
					continue;
				}
				const auto u = static_cast<std::uint32_t>(bu);
				if (partOf[u] < 0 || partOf[v] < 0) {
					++noPart;
					continue;
				}
				auto&         pu = a_part->partitions[partOf[u]];
				auto&         pv = a_part->partitions[partOf[v]];
				const auto*   src = &orig[static_cast<std::size_t>(u) * 12];
				std::uint8_t  out[12];
				std::memcpy(out, src, 12);
				bool ok = true;
				for (int k = 0; k < 4 && ok; ++k) {
					std::uint16_t w;
					std::memcpy(&w, src + k * 2, 2);
					const std::uint8_t li = src[8 + k];
					if ((w & 0x7FFF) == 0) {
						out[8 + k] = 0;  // 重み 0 の枠は番号を使わない
						continue;
					}
					if (true) {  // 骨番号は皮の骨の一覧の番号そのもの（区画ごとではない）なので付け替えない
						continue;
					}
					if (li >= pu.numBones) {
						ok = false;
						break;
					}
					const auto g = pu.bones[li];
					int        lj = -1;
					for (std::uint16_t j = 0; j < pv.numBones; ++j) {
						if (pv.bones[j] == g) {
							lj = j;
							break;
						}
					}
					if (lj < 0 || lj > 255) {
						ok = false;
						break;
					}
					out[8 + k] = static_cast<std::uint8_t>(lj);
				}
				if (!ok) {
					++failed;
					continue;
				}
				std::memcpy(raw + static_cast<std::size_t>(v) * stride + off, out, 12);
				++copied;
			}
			logger::debug("    重み: 動いた頂点 {} 個のうち {} 個に近い頂点の重みを写した（骨を付け替えられず元のまま {}、区画不明 {}）", moved, copied, failed, noPart);
		}

		void ProcessGeometry(RE::BSGeometry* a_geo, const std::string& a_who)
		{
			auto& rd = a_geo->GetGeometryRuntimeData();
			auto  skin = rd.skinInstance.get();
			const std::string name = a_geo->name.c_str();
			if (!skin || !skin->skinPartition) {
				logger::debug("  [{}] 皮なし（または区画なし）", name);
				return;
			}
			if (std::string why; !Layout::Check(skin, why)) {
				logger::debug("  [{}] 皮の構造体が前提と合わないので処理しない（{}）", name, why);
				return;
			}
			// シェーダーの無い shape は描かれない（SMP の当たり用の VirtualBody・VirtualLegs など）。服として数えない
			// （脚を囲む当たり用の形を見てズボンと判定し、服ごと外していた）
			if (!rd.shaderProperty) {
				if (g_dry) logger::debug("  [{}] シェーダーが無い（描かれない当たり用など）→ 服として見ない", name);
				return;
			}
			auto part = skin->skinPartition.get();
			if (g_dry) logger::debug("  [{}] 区画 {} 個、頂点 {}、rendererData={}", name, part->numPartitions, part->vertexCount,
				static_cast<const void*>(rd.rendererData));

			// 区画は同じ頂点バッファを共有しているので、重複を除く
			std::set<RE::BSGraphics::TriShape*> bufs;
			for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
				auto& p = part->partitions[i];
				if (p.buffData) {
					bufs.insert(p.buffData);
				}
			}
			for (auto buf : bufs) {
				auto  desc = buf->vertexDesc;
				const auto stride = desc.GetSize();
				D3D11_BUFFER_DESC bd{};
				auto              vb = reinterpret_cast<ID3D11Buffer*>(buf->vertexBuffer);
				if (vb) {
					vb->GetDesc(&bd);
				}
				if (g_dry) logger::debug("    バッファ {}: stride={} 頂点の写し(CPU)={} vb={} usage={} cpuAccess={} byteWidth={} flags=0x{:X}",
					static_cast<const void*>(buf), stride, static_cast<const void*>(buf->rawVertexData), static_cast<const void*>(vb),
					static_cast<int>(bd.Usage), bd.CPUAccessFlags, bd.ByteWidth, static_cast<unsigned>(desc.GetFlags()));
				if (!buf->rawVertexData || !stride) {
					logger::debug("    → CPU 側の頂点が無いので読めない");
					continue;
				}
				const std::uint32_t n = part->vertexCount ? part->vertexCount : (bd.ByteWidth / stride);
				// shape 自身の移動を持つ服（頂点が局所座標）は、足元 0 の座標に直して見る。書き戻すときに引く
				const auto               fo = Band::FrameOffset(a_geo);
				std::vector<Skirt::Vec3> pos(n);
				for (std::uint32_t v = 0; v < n; ++v) {
					const float* f = reinterpret_cast<const float*>(buf->rawVertexData + static_cast<std::size_t>(v) * stride);
					pos[v] = { f[0] + fo[0], f[1] + fo[1], f[2] + fo[2] };
				}
				// 袖（垂れた袖を含む）は判定・縮め・広げ・押し出しから外す。書き換え済みなら、そのとき求めた物を使う
				std::vector<float> sleeve;
				const auto         tSleeve = std::chrono::steady_clock::now();
				if (auto e = Verts::Owned(buf, n); e && e->sleeve.size() == n) {
					sleeve = e->sleeve;
					if (e->dead.size() == n) {
						for (std::uint32_t v = 0; v < n; ++v) {
							sleeve[v] = e->dead[v] ? 1.0f : sleeve[v];  // 消した頂点（NaN）は判定に入れない
						}
					}
				} else {
					sleeve = Band::SleeveMask(a_geo, buf, g_cfg.waist);
				}
				if (sleeve.size() != n) {
					sleeve.assign(n, 0.0f);
				}
				if (g_dry) {
					g_usSleeve += UsSince(tSleeve);
				}
				std::vector<Skirt::Vec3> body;
				body.reserve(n);
				for (std::uint32_t v = 0; v < n; ++v) {
					if (sleeve[v] < 0.5f) {
						body.push_back(pos[v]);
					}
				}
				// 同じ頂点バッファを別の NPC と共有している（先に処理されて切られている）: 切ったあとの形は判定できない（短くなっていてスカートと見なされない）ので、
				// 縮めたスカートとして扱う。帯はこの NPC の 3D に付ける必要がある
				if (auto e = Verts::Owned(buf, n); e && e->shortened && e->trim && g_cfg.apply) {
					if (!g_dry) {
						logger::debug("    → 裾の飾りは書き換え済み（別の NPC と共有している頂点バッファ）");
					}
					continue;  // 全部切ってある。スカートとしては扱わない
				}
				if (auto e = Verts::Owned(buf, n); e && e->shortened && g_cfg.apply) {
					if (std::find(g_skirts.begin(), g_skirts.end(), a_geo) == g_skirts.end()) {
						g_skirts.push_back(a_geo);
					}
					if (!g_dry) {
						logger::debug("    → 書き換え済み（別の NPC と共有している頂点バッファ）");
						g_hemNew = (std::min)(g_hemNew, e->hemNew);
						g_anyCut = g_anyCut || e->cut;
					}
					g_shortened = true;
					continue;
				}
				// 鎧のスカート状の部品は、まっすぐ垂れて広がらないことがあるので、広がりは問わない（裾の輪がつながっている＝ズボンでない、は同じに見る）
				const auto tAnalyze = std::chrono::steady_clock::now();
				auto       res = Skirt::Analyze(body, g_cfg.waist, g_armorMode ? 0.0f : 1.05f);
				auto       pr0 = a_geo->GetGeometryRuntimeData().shaderProperty.get();
				const bool isSkin = pr0 && pr0->material && pr0->material->GetFeature() == RE::BSShaderMaterial::Feature::kFaceGenRGBTint;
				// ストレート／タイトスカート（裾が広がらなくても、輪がつながっていて体の左右をまたぐ非肌 shape。ズボンは下の LegTubes で弾く）
				if (!g_armorMode && !isSkin && !res.isSkirt && res.reason == "裾が広がらない" && res.flare >= 0.90f && res.spansCenter) {
					res.isSkirt = true;
					res.reason = "スカート（ストレート）";
				}
				// 2 段目（すでにスカートあり・ズボン無しと確定した衣装）: 同じ衣装に同居する別レイヤーのスカート（広がり不足のアンダースカートや、
				// ズボンではないスリット入りの後ろスカート等）が切られずに残ると二重スカートになるため、一緒に切る
				if (!g_dry && !isSkin && !res.isSkirt && res.spansCenter &&
					(res.reason == "裾が広がらない" || (res.reason.rfind("脚が分かれている", 0) == 0 && !res.wrapsLegs))) {
					logger::debug("    → [{}] は同じ衣装の別レイヤーのスカート（{}、広がり {:.2f}）→ 二重スカートを防ぐため一緒に切る", name, res.reason, res.flare);
					res.isSkirt = true;
				}
				if (g_dry) {
					g_usAnalyze += UsSince(tAnalyze);
					logger::debug("    判定: {}（裾 z={:.1f}、広がり {:.2f}）", res.reason, res.hemZ, res.flare);
				}
				// スカート状の部品があるだけでなく、下半身にズボン状の物（肌でない shape で脚が分かれている）が無いことも条件にする（服も鎧も。
				// 物乞いのローブのように、スカートの下にズボンをはいている服は、短くしても脚は布のままで、中に素肌が無い）
				// 脚を筒のように包んでいる物だけをズボンとみなす（左右に垂れた薄いマントの布は脚が分かれて見えるが、ズボンではない）
				if (g_dry && res.reason.rfind("脚が分かれている", 0) == 0) {
					const bool isSkinShape = isSkin;
					if (!isSkinShape && !res.wrapsLegs) {
						logger::debug("    [{}] は脚が分かれて見えるが、脚を包んでいない（垂れた布など）→ ズボンとはみなさない", name);
					} else if (!isSkinShape) {
						g_pants = true;
						logger::debug("    {}: [{}] は肌でなく脚が分かれている（ズボン状）→ この{}は対象外", g_armorMode ? "鎧" : "服", name, g_armorMode ? "鎧" : "服");
					}
				}
				// スカートと判定された shape でも、中に片脚ずつ囲む筒（ズボン）があれば対象外（首長の服 02・サルモールのローブは、
				// ドレスとズボンが 1 つの shape。体重によっては裾の布で輪がつながって見え、スカートと判定される）。
				// 区画ごとの頂点の写しは同じ中身なので、1 つの shape で 1 回だけ見る。
				// すでにズボンと分かっている時と、形の判定で早く外れた shape（腰まで届かない・腰より下が短いなど。筒も作れない）は見ない
				const bool early = res.reason.rfind("頂点なし", 0) == 0 || res.reason.rfind("腰より下の頂点が少ない", 0) == 0 ||
				                   res.reason.rfind("腰から裾までが短い", 0) == 0 || res.reason.rfind("腰まで届かない", 0) == 0;
				if (g_dry && !isSkin && !g_pants && buf == *bufs.begin()) {
					const auto                                              tTubes = std::chrono::steady_clock::now();
					thread_local std::vector<std::array<std::uint32_t, 3>> tris;  // 確保し直さず使い回す
					tris.clear();
					for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
						auto& p = part->partitions[i];
						if (!p.buffData || !p.buffData->rawIndexData) {
							continue;
						}
						const auto* ix = p.buffData->rawIndexData;
						for (std::uint32_t t = 0; t < p.triangles; ++t) {
							const std::uint32_t a = ix[t * 3], b = ix[t * 3 + 1], c = ix[t * 3 + 2];
							if (a < n && b < n && c < n && sleeve[a] < 0.5f && sleeve[b] < 0.5f && sleeve[c] < 0.5f) {
								tris.push_back({ a, b, c });
							}
						}
					}
					const bool tubes = !early && Skirt::LegTubes(pos, tris, g_cfg.waist);
					if (tubes) {
						g_pants = true;
						logger::debug("    {}: [{}] の中に片脚ずつ囲む筒がある（ズボン）→ この{}は対象外", g_armorMode ? "鎧" : "服", name, g_armorMode ? "鎧" : "服");
					} else {
						// 左右別の脚の筒（腰まで届かない shape・部品でも見る。上着の裾の下の脚の筒、チャップスなど）。
						// 腰で左右 2 本そろう形しか見ない LegTubes では見つからない
						std::vector<Skirt::BoneWeights> bw;
						for (const auto& pt : Skirt::Parts(pos, tris)) {
							if (!Skirt::LegTubeShape(pt)) {
								continue;  // 骨の重みを読む前に、形だけで外れる物を外す
							}
							if (bw.empty()) {
								bw = Band::BoneWeights(a_geo, buf);
							}
							if (Skirt::SingleLegTube(pos, pt, bw)) {
								g_pants = true;
								logger::debug("    {}: [{}] に片脚を囲む筒がある（頂点 {}、幅 {:.1f}×{:.1f}、z {:.1f}〜{:.1f}）→ ズボン。この{}は対象外", g_armorMode ? "鎧" : "服",
									name, pt.verts.size(), pt.xSpan(), pt.ySpan(), pt.zmin, pt.zmax, g_armorMode ? "鎧" : "服");
								break;
							}
							const auto c = Skirt::MidCenter(pos, pt);
							logger::debug("    [{}] の片側の部品は片脚の筒でない（頂点 {}、幅 {:.1f}×{:.1f}、z {:.1f}〜{:.1f}、中心 ({:.1f}, {:.1f})、囲み {}/18、骨 {}）", name, pt.verts.size(),
								pt.xSpan(), pt.ySpan(), pt.zmin, pt.zmax, c[0], c[1], Skirt::SelfCoverage(pos, pt), static_cast<int>(Skirt::MainBone(pt, bw)));
						}
					}
					g_usTubes += UsSince(tTubes);
				}
				// 裾の飾り（毛皮の縁取り・スカート裾のレースやトリムなど）: 腰まで届かず、まるごと切り線（裾の目標）より下にある、肌でない輪の部品。
				// スカートだけ切ると、切った裾の下に取り残されて宙に浮くので、スカートと同じ切り方で全部消す（スカートがある衣装のときだけ切られる）。
				// 脚が分かれた部品（ストッキング・脚甲など）は輪でないため消さない。鎧で膝より上まである脚甲なら鎧ごと対象外にする
				bool trim = false;
				std::vector<float> keep;  // 一部の部品だけ消すとき: 消さない頂点を 1 にした印（切るときに袖の印の代わりに渡す）
				if (g_cfg.apply && !res.isSkirt && res.reason.rfind("腰まで届かない", 0) == 0 && !body.empty()) {
					if (!isSkin) {
						float maxZ = -1e9f;
						for (auto& p : body) {
							maxZ = (std::max)(maxZ, p.z);
						}
						const auto r2 = Skirt::Analyze(body, maxZ + 6.0f, 0.0f);  // 自分の上端を腰とみなして、輪か（つながっているか）、脚が分かれているかを見る
						if ((r2.isSkirt || (r2.reason == "裾が広がらない" && r2.spansCenter)) && maxZ < g_curHem && !FullLength()) {  // 丈 100% は何も切らない（切り線 z=6 より下の飾りまで消してしまう）
							trim = true;
							if (g_dry) logger::debug("    裾の飾り: [{}]（輪、上端 z={:.1f} が切り線 {:.0f} より下）→ スカートと同じに切って消す", name, maxZ, g_curHem);
						} else if (g_armorMode && g_dry && maxZ >= 45.0f && r2.reason.rfind("脚が分かれている", 0) == 0) {
							g_pants = true;
							logger::debug("    鎧: [{}] は肌でなく脚が分かれている（脚甲など、上端 z={:.1f}）→ この鎧は対象外", name, maxZ);
						}
					}
				}
				// 裾の線より下の飾り（部品ごと）: スカートでも肌でもない shape のうち、丸ごと裾の線より下にある部品（リボン・レース）を消す。
				// shape 全体は腰の上まであって上の「裾の飾り」に入らない物（腰から裾まで小さなリボンが散らばった shape）。
				// 脚を囲む部品（片脚の筒・両脚の筒。ブーツ・ヒール・脚甲）のある shape からは消さない
				if (!g_dry && g_cfg.apply && g_cfg.cutCloth && !FullLength() && !res.isSkirt && !trim && !isSkin) {
					thread_local std::vector<std::array<std::uint32_t, 3>> tris3;
					tris3.clear();
					for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
						auto& p = part->partitions[i];
						if (!p.buffData || !p.buffData->rawIndexData) {
							continue;
						}
						const auto* ix = p.buffData->rawIndexData;
						for (std::uint32_t t = 0; t < p.triangles; ++t) {
							const std::uint32_t a = ix[t * 3], b = ix[t * 3 + 1], c = ix[t * 3 + 2];
							if (a < n && b < n && c < n && sleeve[a] < 0.5f && sleeve[b] < 0.5f && sleeve[c] < 0.5f) {
								tris3.push_back({ a, b, c });
							}
						}
					}
					int        nParts = 0, nVerts = 0;
					const auto parts = Skirt::Parts(pos, tris3);
					for (const auto i : Skirt::BelowHemOrnaments(pos, parts, g_curHem, g_cfg.waist)) {
						if (keep.empty()) {
							keep.assign(n, 1.0f);
						}
						for (auto v : parts[i].verts) {
							keep[v] = 0.0f;
						}
						++nParts;
						nVerts += static_cast<int>(parts[i].verts.size());
					}
					if (nParts) {
						trim = true;
						logger::debug("    裾の飾り: [{}] の部品 {} 個（頂点 {}）が丸ごと切り線 {:.0f} より下 → 消す", name, nParts, nVerts, g_curHem);
					}
				}
				if ((!res.isSkirt && !trim) || !g_cfg.apply) {
					continue;
				}
				if (!trim && std::find(g_skirts.begin(), g_skirts.end(), a_geo) == g_skirts.end()) {
					g_skirts.push_back(a_geo);  // 帯を付けたあとで、帯の体から離す
				}
				if (g_dry) {
					if (!trim) {
						g_shortened = true;  // 判定だけの回: スカートがある（縮めるのは帯を用意できてから）
					}
					continue;
				}
				if (auto e = Verts::Owned(buf, n); e && e->shortened) {
					logger::debug("    → 書き換え済み");
					g_hemNew = (std::min)(g_hemNew, e->hemNew);
					g_anyCut = g_anyCut || e->cut;
					g_shortened = true;  // 縮めたスカートを着ている（帯が外れていれば付け直す）
					continue;
				}
				auto&      ent = Verts::Remember(buf, n);  // 元を覚える（設定を変えたときに元から作り直す）
				// 切ると内側の布が無くなり、外側の布の裏が描かれない（カリング）ので、スカートの shape を両面描画にする
				// 切る所が無いスカート（丈 100%、または元の裾が丈の目標より上）: 元の長さ・形のまま（切らず、両面描画・天井消し・A ラインもしない。
				// どれも切ったスカートの見え方を直すための物）。服の中の脚を消して帯の脚を出し、突き抜ける所だけ押し出す
				const bool full = !trim && (FullLength() || res.hemZ >= g_curHem - 0.5f);
				if (!trim && !full) {
					g_anyCut = true;
				}
				if (g_cfg.twoSided && !trim && !full) {
					if (auto prop = a_geo->GetGeometryRuntimeData().shaderProperty.get()) {
						if (!prop->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided)) {
							prop->flags.set(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
							logger::debug("    [{}] 両面描画にした", a_geo->name.c_str());
						}
					}
				}
				if (g_cfg.weldCeiling && !trim && !g_armorMode && !full) {  // 鎧は革の板が重なっていて、下向きの面も見える所にある（消すと穴になる）
					Band::WeldCeiling(a_geo, buf, g_cfg.waist, -0.7f, sleeve);  // 縮める前の向きで決める
				}
				float hemNew;
				if (full) {
					hemNew = res.hemZ;
				} else if (g_cfg.cutCloth) {
					// 縮めず、裾より下の布を切る（重みは動かさないので写し替えも要らない）。CPU 側の頂点は CutCloth が直接書く
					hemNew = Band::CutCloth(a_geo, buf, g_curHem, keep.empty() ? sleeve : keep, ent.dead, g_curHemStyle);
					pos.clear();
				} else {
					const auto pos0 = pos;
					hemNew = Skirt::Shorten(pos, g_cfg.waist, g_curHem, &sleeve);
					if (g_cfg.remapWeights && fo[0] == 0.0f && fo[1] == 0.0f && fo[2] == 0.0f) {  // 座標系がずれた服では位置で頂点を引けない
						RemapWeights(buf, part, pos0, pos, sleeve);  // 重みは縦に縮めた位置で選ぶ（広げる前）
					}
				}
				if (!trim) {
					g_hemNew = (std::min)(g_hemNew, hemNew);  // 裾の飾りは全部消えるので、裾の高さには入れない
				}
				ent.sleeve = sleeve;
				// 形（A ライン）は、全部のスカートを縮めたあとで Band::ShapeSkirt がまとめて作る。すき間の押し出し（Band::FitSkirt）はそのあと
				logger::debug("    → 裾 z={:.1f} → {:.1f}", res.hemZ, hemNew);
				for (std::uint32_t v = 0; v < pos.size(); ++v) {
					float* f = reinterpret_cast<float*>(buf->rawVertexData + static_cast<std::size_t>(v) * stride);
					f[0] = pos[v].x - fo[0];
					f[1] = pos[v].y - fo[1];
					f[2] = pos[v].z - fo[2];
				}
				ent.shortened = true;
				ent.cut = !full;
				ent.trim = trim;
				ent.hemNew = trim ? g_curHem : hemNew;
				Verts::Seal(buf, n);
				g_shortened = true;
				// GPU 側へ反映（新しい頂点バッファを作って差し替える）
				if (!vb) {
					logger::debug("    → CPU 側だけ書き換えた（GPU の頂点バッファが無い）");
					continue;
				}
				logger::debug("    → {}", Verts::Upload(buf, n, part) ? "GPU の頂点バッファを作り直して差し替えた" : "GPU に反映できない");
			}
		}

		void Walk(RE::NiAVObject* a_obj, const std::string& a_who)
		{
			if (!a_obj) {
				return;
			}
			if (auto geo = a_obj->AsGeometry()) {
				ProcessGeometry(geo, a_who);
			}
			if (auto node = a_obj->AsNode()) {
				for (auto& c : node->GetChildren()) {
					Walk(c.get(), a_who);
				}
			}
		}

		std::set<RE::FormID>      g_skirtActors;  // 縮めた（帯を付けた）NPC。3D が作り直されたら、時間を置かずにもう一度処理する
		std::set<RE::FormID>      g_seen;   // 処理した（スカートを縮めうる）女性 NPC。設定を変えたときに作り直す
		int                       g_gen = 0;  // 設定の世代（ゲーム中に設定を変えるたびに 1 増やす）
		std::map<RE::FormID, int> g_genOf;  // NPC ごとに、最後に処理した設定の世代

		// NPC の体スロットの服で自分が書き換えた頂点（スカート・服の脚）を、覚えておいた元に戻す。戻した頂点の写しの数
		int RestoreActor(RE::Actor* a_actor)
		{
			auto& biped = a_actor->GetCurrentBiped();
			if (!biped) {
				return 0;
			}
			int                                  n = 0;
			std::function<void(RE::NiAVObject*)> walk = [&](RE::NiAVObject* a) {
				if (!a) {
					return;
				}
				if (auto geo = a->AsGeometry()) {
					n += Verts::RestoreGeometry(geo);
				}
				if (auto node = a->AsNode()) {
					for (auto& c : node->GetChildren()) {
						walk(c.get());
					}
				}
			};
			walk(biped->objects[RE::BIPED_OBJECT::kBody].partClone.get());
			return n;
		}

		// 服の皮付き shape の頂点に、前の書き換えの痕（記録に無いのに NaN の頂点）が残っていれば、同じ服の全部の shape を覚えておいた元に戻す
		void RefreshOutfit(RE::NiAVObject* a_root, const std::string& a_who, std::uint32_t a_actor)
		{
			std::vector<std::pair<RE::BSGeometry*, RE::BSGraphics::TriShape*>> bufs;
			std::function<void(RE::NiAVObject*)> walk = [&](RE::NiAVObject* a) {
				if (!a) {
					return;
				}
				if (auto geo = a->AsGeometry()) {
					auto skin = geo->GetGeometryRuntimeData().skinInstance.get();
					auto part = skin ? skin->skinPartition.get() : nullptr;
					if (part) {
						// 区画ごとに頂点の写し（TriShape）が別のことがある（GPU の頂点バッファは共有）。全部を見る
						std::set<RE::BSGraphics::TriShape*> seen;
						for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
							if (auto b = part->partitions[i].buffData; b && seen.insert(b).second) {
								bufs.emplace_back(geo, b);
							}
						}
					}
				}
				if (auto node = a->AsNode()) {
					for (auto& c : node->GetChildren()) {
						walk(c.get());
					}
				}
			};
			walk(a_root);
			int restored = 0;
			for (auto& [geo, buf] : bufs) {
				restored += Verts::Refresh(geo, buf, a_actor, a_root);
			}
			if (restored) {
				logger::debug("  {}: 3D が作り直されて消した頂点（NaN・1 点に集めた頂点）が残っていたので、覚えておいた元に戻した（頂点 {} 個）", a_who, restored);
			}
		}

		// 服の頂点バッファに、自分が切った頂点（位置が NaN）が残っているか。残っていれば縮めた服（元に戻せなかった物を含む）
		bool HasCutBuffers(RE::NiAVObject* a_root)
		{
			bool found = false;
			std::function<void(RE::NiAVObject*)> walk = [&](RE::NiAVObject* a) {
				if (!a || found) {
					return;
				}
				if (auto geo = a->AsGeometry()) {
					auto skin = geo->GetGeometryRuntimeData().skinInstance.get();
					auto part = skin ? skin->skinPartition.get() : nullptr;
					if (part && part->numPartitions) {
						auto b = part->partitions[0].buffData;
						if (b && b->rawVertexData && part->vertexCount && Verts::HasNaN(b, part->vertexCount)) {
							found = true;
						}
					}
				}
				if (auto node = a->AsNode()) {
					for (auto& c : node->GetChildren()) {
						walk(c.get());
					}
				}
			};
			walk(a_root);
			return found;
		}

		// 女性 NPC を処理せずに飛ばしたとき、理由を 1 人につき 1 回だけログに出す（ログに無い NPC が、処理されなかったのか見えなかったのかを区別する）
		void SkipLog(RE::Actor* a_actor, RE::FormID a_id, int a_reason, const std::string& a_text)
		{
			static std::set<std::uint64_t> s_done;
			if (!s_done.insert((static_cast<std::uint64_t>(a_id) << 8) | static_cast<std::uint64_t>(a_reason)).second) {
				return;
			}
			logger::info("女性 NPC（処理しない）: {} ({:08X}) {}", a_actor->GetDisplayFullName(), a_id, a_text);
		}

		// 年配の NPC か: 種族が Skyrim.esm の ElderRace (00067CD8) / ElderRaceVampire (000A82BA)、または EditorID が Elder で始まる種族（MOD の年配の種族）、
		// またはボイスタイプが Skyrim.esm の FemaleOldKindly (00013AE1) / FemaleOldGrumpy (00013AE2)
		bool IsElderly(RE::Actor* a_actor)
		{
			if (!a_actor) {
				return false;
			}
			if (auto race = a_actor->GetRace()) {
				const auto id = race->GetFormID();
				if (id == 0x00067CD8 || id == 0x000A82BA) {
					return true;
				}
				const char* edid = race->GetFormEditorID();
				if (edid && _strnicmp(edid, "Elder", 5) == 0) {
					return true;
				}
			}
			if (auto base = a_actor->GetActorBase()) {
				if (auto voice = base->GetVoiceType()) {
					const auto vid = voice->GetFormID();
					if (vid == 0x00013AE1 || vid == 0x00013AE2) {
						return true;
					}
				}
			}
			return false;
		}

		void Later(int a_ms, std::function<void()> a_fn);
		bool GameBusy();
		void Enqueue(int a_delayMs, RE::FormID a_id);

		// 1 人の処理（3D の書き換え）は数フレームに分ける。VR（3BA の体）では 1 人で 20 ms 前後かかり、1 フレーム（約 11 ms）に収まらず、
		// 場面が変わって何人も現れると引っかかった。段は 判定・帯 → 縮め → A ライン → 押し出し の 4 つ。
		// 段の間に 3D が作り直された・着替えた・ほかの処理が割り込んだときは、残りをやめて最初からやり直す
		struct Job
		{
			RE::FormID                    id{ 0 };
			RE::NiPointer<RE::NiAVObject> root;  // 体スロットの服の 3D（作り直されたら別の物になる）
			RE::TESObjectARMO*            armor{ nullptr };
			std::string                   who;
			std::uint64_t                 token{ 0 };
			float                         lengthPct{ 40.0f };
			float                         hem{ 56.4f };
			int                           hemStyle{ 1 };
			float                         hipEase{ 1.0f };
			float                         flareAngle{ 5.0f };
			float                         flareStart{ 0.0f };
			float                         flareCurve{ 0.0f };
			float                         flareBias{ 0.0f };
			bool                          replaceLegs{ true };
			bool                          underwear{ true };
			float                         skirtGap{ 1.0f };
			float                         skirtGapNoBone{ 1.0f };
			long long                     us[4]{};
		};
		std::uint64_t g_jobToken = 0;  // 処理を始めるたびに増やす。途中の段は、自分の番号と違えば（別の処理が割り込んだ）やめる

		// 1 段目: 判定と帯。縮める段へ進むなら true
		bool StartActor(RE::FormID a_id, Job& a_job)
		{
			auto actor = RE::TESForm::LookupByID<RE::Actor>(a_id);
			if (!actor || actor->IsPlayerRef() || actor->IsChild() || Layout::Disabled()) {
				if (actor && !actor->IsPlayerRef()) {
					SkipLog(actor, a_id, 4, actor->IsChild() ? "子供" : "構造体の確認で止めてある");
				}
				return false;
			}
			// 前の設定で書き換えた NPC、または OBody / RaceMenu の体型モーフが変わった NPC: 元に戻してから作り直す
			const bool morphChanged = Band::Check(actor).morphChanged;
			if (morphChanged || (g_genOf.find(a_id) != g_genOf.end() && g_genOf[a_id] != g_gen)) {
				const int r = RestoreActor(actor);
				logger::info("{} ので {} ({:08X}) を元に戻した（頂点の写し {} 個）", morphChanged ? "体型モーフが変わった" : "設定が変わった",
					actor->GetDisplayFullName(), a_id, r);
				if (!g_cfg.enabled) {
					Band::Detach(actor, "設定で無効にした");
				}
			}
			if (!g_cfg.enabled) {
				// 記録しない: 記録があると、あとで有効にしたときの拾い直し（ScanLoadedActors）で飛ばされ、その場の NPC が短くならなかった
				g_genOf.erase(a_id);
				return false;
			}
			g_genOf[a_id] = g_gen;
			auto base = actor->GetActorBase();
			if (!base || base->GetSex() != RE::SEX::kFemale) {
				return false;
			}
			// 体スロット（32）に着ている物が「衣服」または「鎧」のときだけ調べる
			// 服を脱いだなど、縮める服を着ていなければ、前に付けた帯を外す
			auto armor = actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
			const bool isClothing = armor && armor->GetArmorType() == RE::BGSBipedObjectForm::ArmorType::kClothing;
			const bool isArmor = armor && !isClothing;  // 鎧も対象。スカート状の部品があって、ズボン状の部品が無いときだけ縮める
			g_armorMode = isArmor;
			if (!armor || (!isClothing && !isArmor)) {
				SkipLog(actor, a_id, 1,
					armor ? std::format("体スロットの物 {} ({:08X}) が衣服でない（種類 {}）", armor->GetName(), armor->GetFormID(), static_cast<int>(armor->GetArmorType())) :
					        std::string("体スロットに何も着ていない"));
				Band::Detach(actor);
				return false;
			}
			// 個別設定（優先順位: NPC 個別 > 衣装別 > 全体設定）を解決
			Overrides::GlobalDefaults gdef;
			gdef.enabled = g_cfg.enabled;
			gdef.elderlyExcluded = g_cfg.excludeElderly && IsElderly(actor);
			gdef.lengthPct = g_cfg.lengthPct;
			gdef.hemStyle = g_cfg.hemStyle;
			gdef.hipEase = g_cfg.hipEase;
			gdef.flareAngle = g_cfg.flareAngle;
			gdef.flareStart = g_cfg.flareStart;
			gdef.flareCurve = g_cfg.flareCurve;
			gdef.flareBias = g_cfg.flareBias;
			gdef.replaceLegs = g_cfg.replaceLegs;
			gdef.underwear = g_cfg.underwear;
			gdef.skirtGap = g_cfg.skirtGap;
			gdef.skirtGapNoBone = g_cfg.skirtGapNoBone;
			const auto resolved = Overrides::Resolve(actor, armor, gdef);
			if (!resolved.enabled) {
				g_seen.insert(a_id);
				RestoreActor(actor);
				const char* why = resolved.enabledSource == Overrides::Source::kNpc    ? "NPC 個別設定で除外" :
				                  resolved.enabledSource == Overrides::Source::kOutfit ? "衣装別設定で除外" :
				                                                                         "年配の女性（設定で外している）";
				SkipLog(actor, a_id, 5, why);
				Band::Detach(actor, why);
				if (auto& biped = actor->GetCurrentBiped(); biped && biped->objects[RE::BIPED_OBJECT::kBody].partClone) {
					const std::string whoSkip = std::format("{} ({:08X})", actor->GetDisplayFullName(), a_id);
					Band::EnsureUniqueOutfit(biped->objects[RE::BIPED_OBJECT::kBody].partClone.get(), whoSkip, a_id);
				}
				return false;
			}
			auto& biped = actor->GetCurrentBiped();
			if (!biped) {
				SkipLog(actor, a_id, 2, "biped（装備の 3D の記録）がまだ無い");
				return false;
			}
			auto& obj = biped->objects[RE::BIPED_OBJECT::kBody];
			if (!obj.partClone) {
				SkipLog(actor, a_id, 3, std::format("体スロットの服 {} の 3D（partClone）がまだ無い", armor->GetName()));
				return false;
			}
			const std::string who = std::format("{} ({:08X})", actor->GetDisplayFullName(), a_id);
			{
				auto head = std::format("女性 NPC: {} 衣服: {} ({:08X}) 丈: {:.0f}%", who, armor->GetName(), armor->GetFormID(), resolved.lengthPct);
				if (Changed(g_lastHead, a_id, head)) {
					logger::info("{}", head);
				} else {
					logger::debug("{}（もう一度）", head);
				}
			}
			g_seen.insert(a_id);
			// NPC 個別設定がある場合は、同じ服を着ている他 NPC へ波及しないよう頂点バッファを分離する
			if (resolved.hasNpcRule) {
				Band::EnsureUniqueOutfit(obj.partClone.get(), who, a_id);
			}
			a_job.lengthPct = resolved.lengthPct;
			a_job.hem = HemFromLength(resolved.lengthPct);
			a_job.hemStyle = resolved.hemStyle;
			a_job.hipEase = resolved.hipEase;
			a_job.flareAngle = resolved.flareAngle;
			a_job.flareStart = resolved.flareStart;
			a_job.flareCurve = resolved.flareCurve;
			a_job.flareBias = resolved.flareBias;
			a_job.replaceLegs = resolved.replaceLegs;
			a_job.underwear = resolved.underwear;
			a_job.skirtGap = resolved.skirtGap;
			a_job.skirtGapNoBone = resolved.skirtGapNoBone;
			g_curLengthPct = a_job.lengthPct;
			g_curHem = a_job.hem;
			g_curHemStyle = a_job.hemStyle;
			// 3D が作り直されて、書き換え済みの頂点が写されていないか調べ、あれば元に戻す（脚が消えたままになるのを防ぐ）
			RefreshOutfit(obj.partClone.get(), who, a_id);
			// 1 回目: 判定だけ（スカートがあるか）
			g_shortened = false;
			g_skirts.clear();
			g_dry = true;
			g_pants = false;
			g_usSleeve = g_usAnalyze = g_usTubes = 0;
			Walk(obj.partClone.get(), who);
			g_dry = false;
			logger::debug("  判定の時間: 袖の見分け {} µs、形の判定 {} µs、ズボンの検出 {} µs", g_usSleeve, g_usAnalyze, g_usTubes);
			if (g_pants) {
				logger::debug("  下にズボン状の物を着ているので対象外（スカートの中が素肌でない）");
				Band::Detach(actor);  // 前に帯を付けていれば外す
				return false;
			}
			if (!g_shortened) {
				if (HasCutBuffers(obj.partClone.get())) {
					// 切られた頂点が残っている（元に戻せず、切り済みのまま判定できなかった）。縮めた服のままなので、帯は外さない。
					// 3D が作り直されて帯が外れていれば付け直す（付けないと、短いスカートの下に脚が無いままになる）
					std::string underwear;
					if (a_job.underwear) {
						underwear = Underwear::Find(actor, armor, static_cast<int>(std::lround(g_cfg.bandTop))).path;
					}
					const bool ok = Band::Attach(actor, underwear);
					if (ok) {
						Band::MatchSkin(actor, obj.partClone.get());
					}
					logger::debug("  切られた服（元の頂点が見つからず戻せない）なので、帯は外さない（帯 {}）", ok ? "あり" : "を用意できない");
					return false;
				}
				Band::Detach(actor);  // スカートでない服に着替えた
				return false;
			}
			// 帯（足首〜上端の裸の体）を先に用意する。用意できなければ縮めない（縮めると脚が消えるので、ロングのままにする）
			// 「本人の脚を使う」がオフの場合は帯を付けず（付いていれば外し）、服の元の脚をそのまま残してカットだけ行う
			if (!a_job.replaceLegs) {
				Band::Detach(actor, "本人の脚を使わない設定");
			} else {
				std::string underwear;
				if (a_job.underwear && !DevFlags::On(DevFlags::kNoUnderwear)) {
					underwear = Underwear::Find(actor, armor, static_cast<int>(std::lround(g_cfg.bandTop))).path;
				}
				if (!DevFlags::On(DevFlags::kNoBand)) {
					if (!Band::Attach(actor, underwear)) {
						logger::debug("  → 帯（裸の体）を用意できないので、この NPC のスカートは縮めない（ロングのまま）。帯ファイルが次の起動から読めれば短くなる");
						return false;
					}
					if (!DevFlags::On(DevFlags::kNoSkin)) {
						Band::MatchSkin(actor, obj.partClone.get());
					}
				}
			}
			if (DevFlags::On(DevFlags::kNoShorten)) {
				logger::debug("  開発用フラグ: 帯だけ付けて、スカートは縮めない");
				return false;
			}
			a_job.id = a_id;
			a_job.root = obj.partClone;
			a_job.armor = armor;
			a_job.who = who;
			return true;
		}

		// 2〜4 段目の前に、1 段目と同じ 3D のままかを確かめる
		bool StillSame(const Job& a_job)
		{
			if (a_job.token != g_jobToken || GameBusy()) {
				return false;
			}
			auto actor = RE::TESForm::LookupByID<RE::Actor>(a_job.id);
			if (!actor || !actor->Get3D() || actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody) != a_job.armor) {
				return false;
			}
			auto& biped = actor->GetCurrentBiped();
			return biped && biped->objects[RE::BIPED_OBJECT::kBody].partClone.get() == a_job.root.get();
		}

		// 2 段目: 縮める（そのあと服の中の肌の脚（帯と重なる所）を消し、肌の色を合わせる）／3 段目: A ライン／4 段目: スカートを帯の体から離す
		void RunStage(Job& a_job, int a_k)
		{
			auto       actor = RE::TESForm::LookupByID<RE::Actor>(a_job.id);
			auto       root = a_job.root.get();
			const auto t0 = std::chrono::steady_clock::now();
			g_curLengthPct = a_job.lengthPct;
			g_curHem = a_job.hem;
			g_curHemStyle = a_job.hemStyle;
			if (a_k == 1) {
				g_shortened = false;
				g_skirts.clear();
				g_hemNew = 1e9f;
				g_anyCut = false;
				Walk(root, a_job.who);
				if (a_job.replaceLegs) {
					Band::HideOutfitLegs(actor, root);
				}
			} else if (a_k == 2) {
				// 鎧は重なった板の間隔を保って広げる（比で縮尺すると板が同じ半径に潰れて背中に穴が空いた）。
				// 切ったスカートが無ければ（丈 100% など）A ラインにはせず、差し替えた脚の腰に当たる所だけ外へ出す（形は元のまま）
				if (a_job.replaceLegs) {
					Band::ShapeSkirt(actor, g_skirts, g_cfg.waist, g_hemNew < 1e8f ? g_hemNew : g_curHem, a_job.hipEase, a_job.flareAngle, g_armorMode, !g_anyCut, a_job.flareStart, a_job.flareCurve, a_job.flareBias);
				}
			} else {
				if (a_job.replaceLegs) {
					Band::FitSkirt(actor, g_skirts, g_hemNew < 1e8f ? g_hemNew : g_curHem, a_job.skirtGap, a_job.skirtGapNoBone, g_cfg.bodyWeights);
				}
				g_skirtActors.insert(a_job.id);
			}
			a_job.us[a_k] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			if (a_k == 3) {
				logger::debug("  処理の内訳（段ごと）: 判定・帯 {} µs、縮め {} µs、A ライン {} µs、押し出し {} µs", a_job.us[0], a_job.us[1], a_job.us[2], a_job.us[3]);
				// 結果を 1 行で（利用者のログから、どの NPC がどうなったかを読めるように）。前と同じなら書かない
				std::string names;
				for (auto g : g_skirts) {
					names += std::format("{}[{}]", names.empty() ? "" : " ", g->name.c_str());
				}
				const auto st = Band::Check(actor, false);
				const auto morphs = BodyMorph::Available() ? BodyMorph::Query(actor).morphs.size() : 0;
				// 服の出どころ: 服（ARMO）を最後に書き換えたプラグイン・見た目（ARMA）のプラグインと女性の nif。どの MOD の服で起きたかをログから分かるように
				std::string from;
				{
					auto fileOf = [](const RE::TESForm* a_f) {
						auto f = a_f ? a_f->GetFile(-1) : nullptr;
						return f ? std::string(f->GetFilename()) : std::string("?");
					};
					auto& biped = actor->GetCurrentBiped();
					auto  arma = biped ? biped->objects[RE::BIPED_OBJECT::kBody].addon : nullptr;
					from = std::format("（{:08X} {}、見た目 {} {}）", a_job.armor ? a_job.armor->GetFormID() : 0u, fileOf(a_job.armor), fileOf(arma),
						arma ? arma->bipedModels[RE::SEXES::kFemale].model.c_str() : "?");
				}
				auto       text = std::format("結果: {} の{} {}{}: {}、帯 {}/{}、体型モーフ {} 個", a_job.who, g_armorMode ? "鎧" : "服", a_job.armor ? a_job.armor->GetName() : "?", from,
					g_skirts.empty() ? std::string("スカートが無い（縮めない）") :
					g_anyCut         ? std::format("{} を切った（裾 z={:.1f}）", names, g_hemNew < 1e8f ? g_hemNew : g_curHem) :
					                   std::format("{} は切る所が無い（元の裾が目標の丈より上）", names),
					st.attached, st.total, morphs);
				if (Changed(g_lastResult, a_job.id, text)) {
					logger::info("{}", text);
				}
			}
		}

		void Step(std::shared_ptr<Job> a_job, int a_k, std::function<void(bool)> a_done)
		{
			logger::debug("  {}: {} 段目", a_job->who, a_k + 1);  // ゲームが固まったとき、どの段の最中だったかを見分ける
			if (!StillSame(*a_job)) {
				logger::debug("  {}: 処理の途中で 3D が変わった（作り直し・着替え・別の処理）ので、やり直す", a_job->who);
				Enqueue(500, a_job->id);
				a_done(false);
				return;
			}
			RunStage(*a_job, a_k);
			if (a_k < 3) {
				Later(1, [a_job, a_k, a_done] { Step(a_job, a_k + 1, a_done); });
			} else {
				a_done(true);
			}
		}

		// a_done が無ければ全部の段をその場で続けて行う（設定の読み直し）。あれば 1 段ずつ次のフレームへ回し、終わったら a_done(最後まで済んだか)
		void ProcessActor(RE::FormID a_id, std::function<void(bool)> a_done = {})
		{
			auto job = std::make_shared<Job>();
			job->token = ++g_jobToken;
			const auto t0 = std::chrono::steady_clock::now();
			const bool go = StartActor(a_id, *job);
			job->us[0] = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			if (!go) {
				if (a_done) {
					a_done(true);
				}
				return;
			}
			if (!a_done) {
				for (int k = 1; k <= 3; ++k) {
					RunStage(*job, k);
				}
				return;
			}
			Later(1, [job, a_done] { Step(job, 1, a_done); });
		}

		// 待ってからゲームの主スレッドで行う。待つのは 1 本の常駐スレッドで（以前は呼ぶたびにスレッドを作って捨てていた。
		// 2 秒ごとの定期確認だけで 1 時間に約 1,800 本、NPC 1 人の処理でも 6〜7 本）
		struct Timer
		{
			std::mutex                                                               m;
			std::condition_variable                                                  cv;
			std::multimap<std::chrono::steady_clock::time_point, std::function<void()>> q;  // 同じ時刻の物は入れた順
			bool                                                                     started{ false };

			void Run()
			{
				std::unique_lock l(m);
				for (;;) {
					if (q.empty()) {
						cv.wait(l);
						continue;
					}
					const auto due = q.begin()->first;
					if (std::chrono::steady_clock::now() < due) {
						cv.wait_until(l, due);
						continue;
					}
					auto fn = std::move(q.begin()->second);
					q.erase(q.begin());
					l.unlock();
					if (auto tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask(std::move(fn));
					}
					l.lock();
				}
			}
		};
		// ゲームの終了まで手放さない（終了時に、待っているスレッドより先に壊さない）
		Timer& GetTimer()
		{
			static Timer* s_timer = new Timer();
			return *s_timer;
		}

		void Later(int a_ms, std::function<void()> a_fn)
		{
			auto& t = GetTimer();
			{
				std::lock_guard l(t.m);
				t.q.emplace(std::chrono::steady_clock::now() + std::chrono::milliseconds(a_ms), std::move(a_fn));
				if (!t.started) {
					t.started = true;
					std::thread([&t] { t.Run(); }).detach();
				}
			}
			t.cv.notify_one();
		}

		// 読み込み画面（ドアの出入り・場面転換）の最中は、NPC の 3D を触らない。ゲームが NPC の 3D・装備を作り直している最中に
		// こちらが走査・書き換えをすると、ゲームの処理とぶつかる（場面転換の直後にゲームが固まる件の予防）。終わるまで待つ
		// UI::IsMenuOpen は VR で読み込み画面を見逃した（ドラゴンズリーチに入るときの読み込み中に NPC を書き換え、ゲームが固まった。
		// ほかの MOD のログでは、その 5 秒に 3 フレームしか進んでいない）。メニューの開閉の通知で自分でも覚え、閉じてから 2 秒も待つ
		std::atomic<bool>      g_loadingOpen{ false };
		std::atomic<long long> g_loadingClosedMs{ 0 };
		long long              NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}
		bool GameBusy()
		{
			if (g_loadingOpen || NowMs() - g_loadingClosedMs < 2000) {
				return true;
			}
			auto ui = RE::UI::GetSingleton();
			return ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
		}

		// 体スロットの服のうち、縮めた頂点バッファの shape の数。
		// a_quick: 2 秒ごとの定期確認用。頂点の中身を全部ハッシュせず、間引いた所だけで「自分が書いた物のままか」を見る（Verts::OwnedQuick）
		int CountShortened(RE::Actor* a_actor, bool a_quick = false)
		{
			auto& biped = a_actor->GetCurrentBiped();
			if (!biped) {
				return 0;
			}
			auto& obj = biped->objects[RE::BIPED_OBJECT::kBody];
			int   n = 0;
			std::function<void(RE::NiAVObject*)> walk = [&](RE::NiAVObject* a) {
				if (!a) {
					return;
				}
				if (auto geo = a->AsGeometry()) {
					auto skin = geo->GetGeometryRuntimeData().skinInstance.get();
					if (skin && skin->skinPartition && skin->skinPartition->numPartitions) {
						auto buf = skin->skinPartition->partitions[0].buffData;
						const auto cnt = skin->skinPartition->vertexCount;
						auto e = a_quick ? Verts::OwnedQuick(buf, cnt) : Verts::Owned(buf, cnt);
						n += (e && e->shortened) ? 1 : 0;
					}
				}
				if (auto node = a->AsNode()) {
					for (auto& c : node->GetChildren()) {
						walk(c.get());
					}
				}
			};
			walk(obj.partClone.get());
			return n;
		}

		void Enqueue(int a_delayMs, RE::FormID a_id);

		// 読み込みの通知（TESObjectLoadedEvent）が来なかった女性 NPC を探して処理に回す。
		// 通知が来ない NPC がいた（ドラゴンズリーチの掃除係）。いま読み込まれている NPC を直接見て、まだ処理していない女性を拾う
		std::set<RE::FormID> g_scanFound;  // 走査で拾った NPC（有効に戻したときは空にして拾い直す）

		void ScanLoadedActors()
		{
			auto& s_found = g_scanFound;
			auto                        pl = RE::ProcessLists::GetSingleton();
			if (!pl) {
				return;
			}
			for (auto& h : pl->highActorHandles) {
				auto ptr = h.get();
				auto a = ptr.get();
				if (!a || a->IsPlayerRef() || !a->Get3D()) {
					continue;
				}
				const auto id = a->GetFormID();
				if (g_genOf.find(id) != g_genOf.end() || s_found.count(id)) {
					continue;
				}
				auto base = a->GetActorBase();
				if (!base || base->GetSex() != RE::SEX::kFemale || a->IsChild()) {
					continue;
				}
				s_found.insert(id);
				logger::debug("走査: 読み込みの通知が来ていない女性 NPC {} ({:08X}、元 {:08X}) を見つけた。処理に回す", a->GetDisplayFullName(), id, base->GetFormID());
				Enqueue(500, id);
			}
		}

		// 縮めた NPC の 3D が作り直されていないか、2 秒ごとに調べる（作り直しは登場の 3 秒後・30 秒後だけでなく、あとからも起きる。
		// 作り直された 3D は元のロングに戻っていて、設定を変えて全員を処理し直すまで直らなかった）
		// 使われていない頂点の書き換えの記録を消す（Verts::Sweep）。読み込み中の NPC の 3D にある頂点の写しを集めて渡す
		void SweepVerts(bool a_report)
		{
			if (Verts::g_map.empty() && !a_report) {
				return;
			}
			const auto                      t0 = std::chrono::steady_clock::now();
			std::unordered_set<const void*> live;
			auto                            add = [&live](RE::Actor* a_actor) {
				if (!a_actor) {
					return;
				}
				for (const bool first : { false, true }) {
					auto root = a_actor->Get3D(first);
					if (!root) {
						continue;
					}
					RE::BSVisit::TraverseScenegraphGeometries(root, [&live](RE::BSGeometry* a_geo) {
						auto skin = a_geo->GetGeometryRuntimeData().skinInstance.get();
						auto part = skin ? skin->skinPartition.get() : nullptr;
						if (part) {
							for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
								live.insert(part->partitions[i].buffData);
							}
						}
						return RE::BSVisit::BSVisitControl::kContinue;
					});
				}
			};
			if (auto pl = RE::ProcessLists::GetSingleton()) {
				for (auto& h : pl->highActorHandles) {
					add(h.get().get());
				}
			}
			for (const auto id : g_skirtActors) {
				add(RE::TESForm::LookupByID<RE::Actor>(id));
			}
			const auto r = Verts::Sweep(live);
			const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
			constexpr double mb = 1024.0 * 1024.0;
			if (a_report || r.erased) {
				logger::info("頂点の控え: 書き換えの記録 {} 件 {:.1f} MB（使われていない {} 件 {:.1f} MB、今回消した {} 件 {:.1f} MB）、元の控え NPC・服ごと {} 件・中身ごと {} 件 {:.1f} MB（{} µs）",
					r.entries, r.bytes / mb, r.unused, r.unusedBytes / mb, r.erased, r.erasedBytes / mb, Verts::g_pristine.size(), Verts::g_pristineByVerts.size(),
					Verts::PristineBytes() / mb, us);
			}
		}

		void Tick()
		{
			if (GameBusy()) {
				Later(2000, [] { Tick(); });
				return;
			}
			static int s_ticks = 0;
			if (s_ticks % 5 == 4) {
				ScanLoadedActors();  // 10 秒ごと
			}
			if (++s_ticks % 30 == 0) {
				logger::info("生存確認: 縮めた NPC {} 人", g_skirtActors.size());  // ゲームが止まったとき、このプラグインが動いていたかを見分ける
			}
			if (s_ticks % 15 == 7) {
				SweepVerts(s_ticks % 150 == 7);  // 30 秒ごと。記録の数は 5 分ごとにログへ
			}
			for (const auto id : std::vector<RE::FormID>(g_skirtActors.begin(), g_skirtActors.end())) {
				auto actor = RE::TESForm::LookupByID<RE::Actor>(id);
				if (!actor || !actor->Get3D()) {
					continue;
				}
				// 体型モーフ（RaceMenu / OBody）の列挙は重いので 10 秒ごと。3D の作り直し・帯が外れたかは毎回（軽い）
				const auto st = Band::Check(actor, s_ticks % 5 == 0);
				if (CountShortened(actor, true) > 0 && !(st.known && (!st.rootSame || st.attached < st.total || st.morphChanged))) {
					continue;
				}
				logger::info("定期確認: {} ({:08X}) の {} ので、もう一度処理する（帯の記録={} 根が同じ={} 帯 {}/{} モーフ変化={}）", actor->GetDisplayFullName(), id,
					st.morphChanged ? "体型モーフが変わった" : "3D が作り直された／帯が外れた", st.known ? "あり" : "なし", st.rootSame ? "はい" : "いいえ", st.attached,
					st.total, st.morphChanged ? "はい" : "いいえ");
				Enqueue(0, id);  // 処理は待ち行列で 1 人ずつ（数フレームに分けて）。縮める服でなくなったら、処理のあとで g_skirtActors から外す
			}
			Later(2000, [] { Tick(); });
		}

		// 3D の作り直しだけを 0.25 秒ごとに見る（軽い確認だけ）。2 秒ごとの Tick だけだと、作り直してから縮め直すまで
		// 最大 2 秒ロングのまま見え、歩き出しで 3D を作り直す環境では「ロング⇔ミニのちらつき」になった（Nexus の報告、2026-12-05）
		void QuickWatch()
		{
			if (!GameBusy()) {
				static std::map<RE::FormID, std::chrono::steady_clock::time_point> s_sent;
				static long long s_sumUs = 0, s_maxUs = 0;
				static int       s_calls = 0;
				const auto now = std::chrono::steady_clock::now();
				for (const auto id : std::vector<RE::FormID>(g_skirtActors.begin(), g_skirtActors.end())) {
					auto actor = RE::TESForm::LookupByID<RE::Actor>(id);
					if (!actor || !actor->Get3D()) {
						continue;
					}
					// 服の 3D がまだ付いていない（作り直しの途中）なら次の回に見る。付く前に処理すると「縮める服が無い」で見張りから外れる
					auto& biped = actor->GetCurrentBiped();
					if (!biped || !biped->objects[RE::BIPED_OBJECT::kBody].partClone) {
						continue;
					}
					if (const auto it = s_sent.find(id); it != s_sent.end() && now - it->second < std::chrono::milliseconds(1500)) {
						continue;  // 回したばかり（段を分けて処理している途中）
					}
					const auto st = Band::Check(actor, false);
					if (CountShortened(actor, true) > 0 && !(st.known && (!st.rootSame || st.attached < st.total))) {
						continue;
					}
					s_sent[id] = now;
					logger::info("すぐの確認: {} ({:08X}) の 3D が作り直された／帯が外れたので、もう一度処理する（根が同じ={} 帯 {}/{}）", actor->GetDisplayFullName(), id,
						st.rootSame ? "はい" : "いいえ", st.attached, st.total);
					Enqueue(0, id);
				}
				std::erase_if(s_sent, [now](const auto& a_kv) { return now - a_kv.second > std::chrono::seconds(10); });
				const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now).count();
				s_sumUs += us;
				s_maxUs = (std::max)(s_maxUs, static_cast<long long>(us));
				if (++s_calls == 120) {  // 30 秒ごと
					logger::debug("すぐの確認の負荷: 1 回平均 {} µs、最大 {} µs（縮めた NPC {} 人、タイマーで待ってから SKSE のタスクで実行）", s_sumUs / s_calls, s_maxUs, g_skirtActors.size());
					s_sumUs = s_maxUs = 0;
					s_calls = 0;
				}
			}
			Later(250, [] { QuickWatch(); });
		}

		// 早めに 1 回（0.3 秒後。服の 3D が付いていればすぐ縮む）と、付くのが遅いときのために 1.5 秒後にもう 1 回。
		// どちらの回も、もう縮めて帯も付いていれば（すぐの確認や前の回で済んでいれば）省く（同じ処理を何度もしない）
		void EnqueueSoonAndLater(RE::FormID a_id)
		{
			for (const int ms : { 300, 1500 }) {
				Later(ms, [a_id] {
					auto a = RE::TESForm::LookupByID<RE::Actor>(a_id);
					if (a && a->Get3D() && g_skirtActors.contains(a_id)) {
						const auto st = Band::Check(a, false);
						if (st.known && st.rootSame && st.attached >= st.total && CountShortened(a, true) > 0) {
							return;
						}
					}
					Enqueue(0, a_id);
				});
			}
		}

		void ProcessAndCheck(RE::FormID a_id, std::function<void()> a_after)
		{
			ProcessActor(a_id, [a_id, a_after](bool a_completed) {
				auto actor = RE::TESForm::LookupByID<RE::Actor>(a_id);
				if (a_completed && actor) {
					// 3D の作り直し・帯が外れたかは、2 秒ごとの定期確認（Tick）で見る（以前の 3 秒後・30 秒後の個別の確認は重なっていたのでやめた）
					if (CountShortened(actor) == 0) {
						g_skirtActors.erase(a_id);  // 縮める服でなくなった（着替えなど）
					}
				}
				a_after();
			});
		}

		// 登場・着替えの処理は 1 人ずつ間を空けて行う。場面転換では 10 人前後が同時に読み込まれ、まとめて処理するとゲームが止まって見える
		std::mutex             g_qMutex;
		std::deque<RE::FormID> g_queue;
		bool                   g_pumping = false;

		void Pump()
		{
			if (GameBusy()) {
				Later(500, [] { Pump(); });  // g_pumping は立てたまま（待っている間に新しい Enqueue が Pump を重ねて起こさない）
				return;
			}
			RE::FormID id = 0;
			{
				std::lock_guard l(g_qMutex);
				if (g_queue.empty()) {
					g_pumping = false;
					return;
				}
				id = g_queue.front();
				g_queue.pop_front();
			}
			// 1 人の全部の段が済んでから次の人へ（途中の段のあいだに別の人を始めない）
			const auto t0 = std::chrono::steady_clock::now();
			ProcessAndCheck(id, [id, t0] {
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
				bool        more;
				std::size_t waiting;
				{
					std::lock_guard l(g_qMutex);
					waiting = g_queue.size();
					more = waiting > 0;
					if (!more) {
						g_pumping = false;
					}
				}
				if (ms >= 15) {
					logger::debug("処理の経過: {:08X} 始めてから終わるまで {} ms（段ごとにフレームを分けた。あと {} 人待ち）", id, ms, waiting);
				}
				if (more) {
					Later(50, [] { Pump(); });
				}
			});
		}

		void Enqueue(int a_delayMs, RE::FormID a_id)
		{
			Later(a_delayMs, [a_id] {
				bool start = false;
				{
					std::lock_guard l(g_qMutex);
					if (std::find(g_queue.begin(), g_queue.end(), a_id) == g_queue.end()) {
						g_queue.push_back(a_id);
					}
					if (!g_pumping) {
						g_pumping = true;
						start = true;
					}
				}
				if (start) {
					Pump();
				}
			});
		}

		int g_dbgEnabled = -1;  // 開発用（DebugCmd の @enabled）。0/1 なら設定ファイルの「有効」を上書きする
#ifdef MINISKIRT_DEVTOOLS
		float g_dbgLengthPct = -1;  // 開発用（DebugCmd の @hem）。0 より大きければ設定ファイルの「スカート丈」（%）を上書きする
#endif

		void SyncAdjustPower()
		{
			auto player = RE::PlayerCharacter::GetSingleton();
			auto dh = RE::TESDataHandler::GetSingleton();
			auto power = dh ? dh->LookupForm<RE::SpellItem>(0x801, "MiniSkirt.esp") : nullptr;
			if (!player || !power) {
				return;
			}
			const bool has = player->HasSpell(power);
			if (g_cfg.learnAdjustPower && !has) {
				player->AddSpell(power);
				logger::info("調整パワー（MiniSkirt: Adjust Target）を習得しました");
			} else if (!g_cfg.learnAdjustPower && has) {
				player->RemoveSpell(power);
				logger::info("調整パワー（MiniSkirt: Adjust Target）を外しました");
			}
		}

		// Data/MCM/Settings/MiniSkirt.ini の [General] セクションに key = val を書き込む（BOM・重複セクションにも対応し、他セクションは保持）
		void WriteMcmIniKey(const std::string& a_key, const std::string& a_val)
		{
			std::vector<std::string> lines;
			{
				std::ifstream in(kMcmSettings, std::ios::binary);
				std::string   line;
				bool          first = true;
				while (std::getline(in, line)) {
					if (first) {
						first = false;
						if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF && static_cast<unsigned char>(line[1]) == 0xBB &&
						    static_cast<unsigned char>(line[2]) == 0xBF) {
							line.erase(0, 3);
						}
					}
					if (!line.empty() && line.back() == '\r') {
						line.pop_back();
					}
					lines.push_back(std::move(line));
				}
			}
			// 既存の [General] すべてから同じ key を取り除き、最初の [General] 末尾へ 1 つだけ書く
			std::vector<std::string> cleaned;
			bool                     inGeneral = false;
			int                      firstGenEnd = -1;
			bool                     seenGeneral = false;
			for (const auto& l : lines) {
				const auto t = Trim(l);
				if (!t.empty() && t.front() == '[' && t.back() == ']') {
					if (inGeneral && firstGenEnd < 0) {
						firstGenEnd = static_cast<int>(cleaned.size());
					}
					inGeneral = _stricmp(t.c_str(), "[General]") == 0;
					if (inGeneral) {
						if (!seenGeneral) {
							seenGeneral = true;
							cleaned.push_back(l);
						}
						// 2 つ目以降の重複 [General] 見出しは落とす
						continue;
					}
					cleaned.push_back(l);
					continue;
				}
				if (inGeneral) {
					const auto eq = t.find('=');
					if (eq != std::string::npos && Trim(t.substr(0, eq)) == a_key) {
						continue;  // 同じキーはすべて除去して新しい値 1 つに統一
					}
				}
				cleaned.push_back(l);
			}
			if (inGeneral && firstGenEnd < 0) {
				firstGenEnd = static_cast<int>(cleaned.size());
			}
			const std::string entry = std::format("{} = {}", a_key, a_val);
			if (!seenGeneral) {
				if (!cleaned.empty() && !cleaned.back().empty()) {
					cleaned.emplace_back();
				}
				cleaned.emplace_back("[General]");
				cleaned.push_back(entry);
			} else {
				cleaned.insert(cleaned.begin() + firstGenEnd, entry);
			}
			std::filesystem::path p(kMcmSettings);
			if (p.has_parent_path()) {
				std::error_code ec;
				std::filesystem::create_directories(p.parent_path(), ec);
			}
			std::ofstream out(p, std::ios::binary | std::ios::trunc);
			for (const auto& l : cleaned) {
				out << l << "\r\n";
			}
		}

		void ReapplyAllActors(bool a_wasEnabled, bool a_topChanged)
		{
			const auto t0 = std::chrono::steady_clock::now();
			if (a_topChanged) {
				Band::SetTop(g_cfg.bandTop);
			}
			++g_gen;
			if (!a_wasEnabled && g_cfg.enabled) {
				g_scanFound.clear();
				ScanLoadedActors();
			}
			int loaded = 0;
			for (const auto id : std::vector<RE::FormID>(g_seen.begin(), g_seen.end())) {
				auto actor = RE::TESForm::LookupByID<RE::Actor>(id);
				if (!actor || !actor->Get3D()) {
					logger::debug("設定の読み直し: {:08X} は{}ので、次に読み込まれたときに処理する", id, actor ? "3D が無い" : "見つからない");
					continue;
				}
				++loaded;
				ProcessActor(id);
			}
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
			logger::info("設定の読み直し: 読み込まれている NPC {} 人を{}（{} ms）", loaded, g_cfg.enabled ? "今の設定で作り直した" : "元のロングに戻し、帯を外した", ms);
		}

		// ゲーム中に設定を変えた（MCM を閉じた）: 設定を読み直し、読み込まれている対象の NPC 全員を元から作り直す
		void ApplySettings()
		{
			const Cfg old = g_cfg;
			LoadCfg();
			SyncAdjustPower();
			if (g_dbgEnabled >= 0) {
				g_cfg.enabled = g_dbgEnabled != 0;
				// 上の「設定:」の行は設定ファイルの値。上書き中だと MCM を変えても効かないので、分かるように書く
				logger::info("設定: 開発用の上書き中（@enabled）: 有効={}（MCM の「有効」は使わない。@enabled -1 で上書きをやめる）", g_cfg.enabled);
			}
#ifdef MINISKIRT_DEVTOOLS
			if (g_dbgLengthPct > 0) {
				g_cfg.lengthPct = (std::clamp)(g_dbgLengthPct, kLengthMinPct, kLengthMaxPct);
				g_cfg.hem = HemFromLength(g_cfg.lengthPct);
				logger::info("設定: 開発用の上書き中（@hem）: スカート丈 {}%（@hem 0 で上書きをやめる）", g_cfg.lengthPct);
			}
#endif
			const bool topChanged = std::lround(old.bandTop) != std::lround(g_cfg.bandTop);
			const bool changed = topChanged || old.enabled != g_cfg.enabled || old.hem != g_cfg.hem || old.hemStyle != g_cfg.hemStyle || old.excludeElderly != g_cfg.excludeElderly || old.hipEase != g_cfg.hipEase || old.flareAngle != g_cfg.flareAngle ||
			                     old.flareStart != g_cfg.flareStart || old.flareCurve != g_cfg.flareCurve || old.flareBias != g_cfg.flareBias ||
			                     old.skirtGap != g_cfg.skirtGap || old.skirtGapNoBone != g_cfg.skirtGapNoBone || old.waist != g_cfg.waist ||
			                     old.remapWeights != g_cfg.remapWeights || old.replaceLegs != g_cfg.replaceLegs || old.underwear != g_cfg.underwear;
			if (!changed) {
				return;  // メニューを閉じるたびに読むので、変わっていなければ何も書かない
			}
			logger::info("設定の読み直し: 値が変わった（上端 {}）", topChanged ? "も変わった" : "は同じ");
			ReapplyAllActors(old.enabled, topChanged);
		}

		// メニュー（MCM のある Journal Menu）を閉じたら設定ファイルを読み直す（MCM Helper はスクリプト無しでも値をファイルに書くので、
		// ESP には MCM Helper の MCM_ConfigBase をそのまま付けている）
		class SettingSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME) {
					g_loadingOpen = a_event->opening;
					if (!a_event->opening) {
						g_loadingClosedMs = NowMs();
					}
					logger::debug("読み込み画面が{}（NPC の書き換えは、閉じて 2 秒たつまで待つ）", a_event->opening ? "開いた" : "閉じた");
				}
				if (a_event && !a_event->opening && a_event->menuName == RE::JournalMenu::MENU_NAME) {
					SKSE::GetTaskInterface()->AddTask([] { ApplySettings(); });
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		SettingSink g_settingSink;

		class Sink : public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
					 public RE::BSTEventSink<RE::TESEquipEvent>,
					 public RE::BSTEventSink<RE::TESCellAttachDetachEvent>,
					 public RE::BSTEventSink<RE::TESMoveAttachDetachEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
			{
				if (a_event && !a_event->loaded) {
					// 控えの消去は、処理（ApplyToActor・Verts::Sweep）と同じタスクの列に回す。この通知が処理と別のスレッドから来ても
					// 同じ map を同時に触らないように（鍵の無い std::map）
					if (auto tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask([id = a_event->formID] {
							Band::Forget(id);
							Verts::ForgetActor(id);
						});
					}
				}
				if (a_event && a_event->loaded) {
					const auto id = a_event->formID;
					if (auto form = RE::TESForm::LookupByID(id); form && form->Is(RE::FormType::ActorCharacter)) {
						if (auto a = form->As<RE::Actor>()) {
							auto base = a->GetActorBase();
							if (base && !a->IsPlayerRef()) {
								logger::debug("読み込み: {} NPC {} ({:08X}、元 {:08X}) 子供={} 3D={}", base->GetSex() == RE::SEX::kFemale ? "女性" : "女性でない", a->GetDisplayFullName(), id,
									base->GetFormID(), a->IsChild(), a->Get3D() != nullptr);
							}
						}
						// 装備の 3D が付くのを少し待ってから、ゲームの主スレッドで処理する
						EnqueueSoonAndLater(id);
					}
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			// セルにアタッチされた女性 NPC を拾う（読み込みの通知が来ない NPC の取りこぼし対策）
			static void OnAttach(const char* a_kind, RE::TESObjectREFR* a_ref, bool a_attached)
			{
				if (!a_ref) {
					return;
				}
				auto a = a_ref->As<RE::Actor>();
				if (!a || a->IsPlayerRef()) {
					return;
				}
				const auto id = a->GetFormID();
				auto       base = a->GetActorBase();
				if (!a_attached || !base || base->GetSex() != RE::SEX::kFemale || a->IsChild()) {
					return;
				}
				static std::set<RE::FormID> s_seen;
				if (g_genOf.find(id) != g_genOf.end() || !s_seen.insert(id).second) {
					return;
				}
				logger::debug("通知（{}）: 女性 NPC {} ({:08X}) がアタッチされた。処理に回す", a_kind, a->GetDisplayFullName(), id);
				Enqueue(1500, id);
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESCellAttachDetachEvent* a_event, RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override
			{
				if (a_event) {
					OnAttach("セル", a_event->reference.get(), a_event->attached);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			RE::BSEventNotifyControl ProcessEvent(const RE::TESMoveAttachDetachEvent* a_event, RE::BSTEventSource<RE::TESMoveAttachDetachEvent>*) override
			{
				if (a_event) {
					OnAttach("移動", a_event->movedRef.get(), a_event->isCellAttached);
				}
				return RE::BSEventNotifyControl::kContinue;
			}

			// 体スロットの服を着替えた（付け直した）ら、もう一度処理する（帯の範囲が変わる・3D が作り直される）
			RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
			{
				if (!a_event || !a_event->actor) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto actor = a_event->actor->As<RE::Actor>();
				auto armor = RE::TESForm::LookupByID<RE::TESObjectARMO>(a_event->baseObject);
				if (!actor || actor->IsPlayerRef() || !armor || !armor->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kBody)) {
					return RE::BSEventNotifyControl::kContinue;
				}
				auto base = actor->GetActorBase();
				if (!base || base->GetSex() != RE::SEX::kFemale || !actor->Get3D()) {
					return RE::BSEventNotifyControl::kContinue;  // 3D が無ければ読み込みのときに処理する
				}
				const auto id = actor->GetFormID();
				logger::debug("装備の変更: {:08X} の体スロット {} ({:08X}) {}", id, armor->GetName(), armor->GetFormID(), a_event->equipped ? "装備" : "解除");
				EnqueueSoonAndLater(id);  // 新しい服のロングが 1.5 秒見えていた
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		Sink g_sink;
	}

	// 開発用: 有効／無効を切り替えて全員を作り直す
	void DebugSetEnabled(int a_on)
	{
		g_dbgEnabled = a_on < 0 ? -1 : (a_on ? 1 : 0);  // 負なら上書きをやめ、設定ファイル（MCM）の「有効」に戻す
		ApplySettings();
	}

#ifdef MINISKIRT_DEVTOOLS
	// 開発用: スカート丈（%、MCM と同じ値）を上書きして全員を作り直す。0 以下で上書きをやめ、設定ファイルの値に戻す
	void DebugSetLength(float a_pct)
	{
		g_dbgLengthPct = a_pct;
		if (a_pct > 0) {
			logger::info("デバッグコマンド: スカート丈を {:.0f}% に上書き（範囲 {:.0f}〜{:.0f} に収める）", a_pct, kLengthMinPct, kLengthMaxPct);
		} else {
			logger::info("デバッグコマンド: スカート丈の上書きをやめ、設定ファイルの値に戻す");
		}
		ApplySettings();
	}
#endif

	// プラグイン読み込み時（ゲームの初期化より前）: 設定を読む
	void Early()
	{
		LoadCfg();
		// 1.3.2 までが起動のたびに書いていた体の一覧（もう使わない）
		std::error_code ec;
		std::filesystem::remove("Data\\SKSE\\Plugins\\MiniSkirt_bodies.txt", ec);
	}

	int TargetHotkey() { return g_cfg.targetHotkey; }
	bool GlobalExcludeElderly() { return g_cfg.excludeElderly; }
	Overrides::GlobalDefaults GetGlobalDefaults(RE::Actor* a_actor)
	{
		Overrides::GlobalDefaults gdef;
		gdef.enabled = g_cfg.enabled;
		gdef.elderlyExcluded = a_actor && g_cfg.excludeElderly && IsElderly(a_actor);
		gdef.lengthPct = g_cfg.lengthPct;
		gdef.hemStyle = g_cfg.hemStyle;
		gdef.hipEase = g_cfg.hipEase;
		gdef.flareAngle = g_cfg.flareAngle;
		gdef.flareStart = g_cfg.flareStart;
		gdef.flareCurve = g_cfg.flareCurve;
		gdef.flareBias = g_cfg.flareBias;
		gdef.replaceLegs = g_cfg.replaceLegs;
		gdef.underwear = g_cfg.underwear;
		gdef.skirtGap = g_cfg.skirtGap;
		gdef.skirtGapNoBone = g_cfg.skirtGapNoBone;
		return gdef;
	}

	void UpdateGlobalSetting(const std::string& a_key, const std::string& a_val)
	{
		const bool wasEnabled = g_cfg.enabled;
		WriteMcmIniKey(a_key, a_val);
		LoadCfg();
		if (auto tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([wasEnabled] { ReapplyAllActors(wasEnabled, false); });
		}
	}

	void ReprocessActorNow(RE::FormID a_id)
	{
		if (auto tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([a_id] {
				auto actor = RE::TESForm::LookupByID<RE::Actor>(a_id);
				if (!actor || !actor->Get3D()) {
					return;
				}
				RestoreActor(actor);
				g_genOf.erase(a_id);
				ProcessActor(a_id);
			});
		}
	}

	void ReprocessByArmorNow(RE::FormID a_armorId)
	{
		if (!a_armorId) {
			return;
		}
		if (auto tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([a_armorId] {
				std::set<RE::FormID> targets(g_seen.begin(), g_seen.end());
				if (auto pl = RE::ProcessLists::GetSingleton()) {
					for (auto& h : pl->highActorHandles) {
						if (auto a = h.get().get()) {
							targets.insert(a->GetFormID());
						}
					}
				}
				int count = 0;
				for (const auto id : targets) {
					auto actor = RE::TESForm::LookupByID<RE::Actor>(id);
					if (!actor || !actor->Get3D() || actor->IsPlayerRef()) {
						continue;
					}
					auto worn = actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
					if (worn && worn->GetFormID() == a_armorId) {
						RestoreActor(actor);
						g_genOf.erase(id);
						ProcessActor(id);
						++count;
					}
				}
				logger::info("衣装別設定の再反映: 衣装 {:08X} の対象 NPC {} 人を更新した", a_armorId, count);
			});
		}
	}

	void OnGameLoaded()
	{
		SyncAdjustPower();
	}

	void Install()
	{
		Overrides::Load();
		TargetMenu::Install();
		Band::Prepare(g_cfg.bandTop, g_cfg.freezeJiggle);
		Later(5000, [] { Tick(); });
		Later(5250, [] { QuickWatch(); });
		Underwear::Prepare();
		if (auto src = RE::ScriptEventSourceHolder::GetSingleton()) {
			src->AddEventSink<RE::TESObjectLoadedEvent>(&g_sink);
			src->AddEventSink<RE::TESEquipEvent>(&g_sink);
			src->AddEventSink<RE::TESCellAttachDetachEvent>(&g_sink);
			src->AddEventSink<RE::TESMoveAttachDetachEvent>(&g_sink);
			logger::info("TESObjectLoadedEvent を購読した");
		}
		if (auto ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_settingSink);
		}
		logger::info("メニュー（Journal Menu）を閉じたときに MCM の設定ファイル（{}）を読み直す", kMcmSettings);
	}
}
