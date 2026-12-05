#pragma once

// 書き換えた頂点の写し（CPU 側の rawVertexData）の「元」を、頂点の写しごとに覚えておく。
// ゲーム中に設定を変えたとき、元に戻してから作り直すため（スカートを縮める・広げる・帯から離す、服の脚を消す）。
//
// 頂点の写しはアドレスで覚えるが、NPC の 3D が消えるとアドレスが別の物に使い回されることがある。
// そこで、最後に自分が書いた中身のハッシュも覚え、いまの中身と同じときだけ「自分が書き換えた物」とみなす
// （違えば古い記録なので捨てる。違う物に元を書き戻して壊さない）。

#include "BodyMorph.h"
#include "DevFlags.h"

#include <d3d11.h>
#include <d3d11_4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Verts
{
	// GPU への書き込みについて（経緯）:
	// ゲームの描画用の context（immediate context）は同時に 2 つのスレッドから使えない。VR では SKSE の task がいくつもの作業スレッドで動き、
	// ゲームの描画と同時に context を触ってドライバの中で固まった（ドラゴンズリーチ・バナード・メア）。そこで D3D11 の多スレッド保護を入れていたが、
	// それが Bottled Shaders と合わず画面が壊れた。いまは context を使わず、ID3D11Device（多スレッドから使ってよい）で
	// 新しいバッファを作って差し替える（Replace）。多スレッド保護も入れない

	struct Entry
	{
		std::vector<std::uint8_t> orig;     // 書き換える前の頂点（そのまま）
		std::uint64_t             sealed{ 0 };  // 最後に自分が書いた中身のハッシュ
		std::uint64_t             quick{ 0 };   // 同じ中身の、間引いた所だけのハッシュ（定期確認用。QuickHash）
		bool                      shortened{ false };  // スカートを縮めた・広げた
		bool                      fitted{ false };     // 帯の体から離した
		bool                      shaped{ false };     // A ラインにした
		bool                      trim{ false };       // 鎧の裾の飾り（切り線より下にある輪）。全部切って消した。スカートとしては扱わない
		bool                      hidden{ false };     // 服の脚を消した
		bool                      cut{ true };         // 裾を切った（元の裾が丈の目標より上で、切る所が無かったときは false。形を変えない）
		float                     hemNew{ 0.0f };      // 縮めたあとの裾の高さ
		std::vector<float>        sleeve;              // 頂点ごとの袖の度合い（0〜1）。縮め・広がり・押し出しをこの分だけ止める
		std::vector<char>         dead;                // 切り捨てた布の頂点（縁の頂点の位置に重ねてある）。動かさない
		std::uint32_t             seen{ 0 };           // 最後に読み込み中の NPC の 3D で見つかった掃除の回（Sweep）。古い物から消す
	};

	inline std::unordered_map<const void*, Entry> g_map;
	inline std::uint32_t                          g_sweepNo{ 1 };  // 掃除（Sweep）の回

	inline std::uint64_t Hash(const std::uint8_t* a_p, std::size_t a_n)
	{
		std::uint64_t h = 0xcbf29ce484222325ull;
		// 長い物は 4 バイトずつ混ぜる（速さのため。書き換えの有無が分かれば十分）
		std::size_t i = 0;
		for (; i + 4 <= a_n; i += 4) {
			std::uint32_t w;
			std::memcpy(&w, a_p + i, 4);
			h ^= w;
			h *= 0x100000001b3ull;
		}
		for (; i < a_n; ++i) {
			h ^= a_p[i];
			h *= 0x100000001b3ull;
		}
		return h;
	}

	// 間引いたハッシュ: 頂点の写しを 256 か所 × 16 バイトだけ見る（4 KiB 以下なら全部）。2 秒ごとの定期確認で全体を読まないため
	inline std::uint64_t QuickHash(const std::uint8_t* a_p, std::size_t a_n)
	{
		constexpr std::size_t kSamples = 256, kChunk = 16;
		if (a_n <= kSamples * kChunk) {
			return Hash(a_p, a_n);
		}
		std::uint64_t     h = 0xcbf29ce484222325ull ^ a_n;
		const std::size_t step = (a_n - kChunk) / (kSamples - 1);
		for (std::size_t k = 0; k < kSamples; ++k) {
			const auto* q = a_p + k * step;
			for (std::size_t i = 0; i < kChunk; i += 4) {
				std::uint32_t w;
				std::memcpy(&w, q + i, 4);
				h = (h ^ w) * 0x100000001b3ull;
			}
		}
		return h;
	}

	inline std::size_t Bytes(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count)
	{
		return static_cast<std::size_t>(a_count) * a_b->vertexDesc.GetSize();
	}

	// 自分が書き換えた物なら記録を返す。記録があっても中身・大きさが違えば古い記録なので捨てて nullptr
	inline Entry* Owned(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count)
	{
		if (!a_b || !a_b->rawVertexData) {
			return nullptr;
		}
		auto it = g_map.find(a_b);
		if (it == g_map.end()) {
			return nullptr;
		}
		const auto n = Bytes(a_b, a_count);
		if (it->second.orig.size() != n || Hash(a_b->rawVertexData, n) != it->second.sealed) {
			g_map.erase(it);
			return nullptr;
		}
		return &it->second;
	}

	// Owned の軽い版（定期確認用）: 間引いた所だけで比べる。違えば古い記録として捨てる
	inline Entry* OwnedQuick(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count)
	{
		if (!a_b || !a_b->rawVertexData) {
			return nullptr;
		}
		auto it = g_map.find(a_b);
		if (it == g_map.end()) {
			return nullptr;
		}
		const auto n = Bytes(a_b, a_count);
		if (it->second.orig.size() != n || QuickHash(a_b->rawVertexData, n) != it->second.quick) {
			g_map.erase(it);
			return nullptr;
		}
		return &it->second;
	}

	// 書き換える前に呼ぶ。自分の記録が無ければ、いまの中身を元として覚える
	inline Entry& Remember(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count)
	{
		if (auto e = Owned(a_b, a_count)) {
			return *e;
		}
		const auto n = Bytes(a_b, a_count);
		auto&      e = g_map[a_b];
		e = Entry{};
		e.seen = g_sweepNo;
		e.orig.assign(a_b->rawVertexData, a_b->rawVertexData + n);
		e.sealed = Hash(a_b->rawVertexData, n);
		e.quick = QuickHash(a_b->rawVertexData, n);
		return e;
	}

	// 書き換えたあとに呼ぶ（いまの中身を「自分が書いた物」として覚える）
	inline void Seal(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count)
	{
		auto it = g_map.find(a_b);
		if (it != g_map.end()) {
			const auto n = Bytes(a_b, a_count);
			it->second.sealed = Hash(a_b->rawVertexData, n);
			it->second.quick = QuickHash(a_b->rawVertexData, n);
		}
	}

	// 書き換えの途中で抜けても（continue など）必ず Seal する
	struct SealGuard
	{
		RE::BSGraphics::TriShape* b;
		std::uint32_t             n;
		~SealGuard() { Seal(b, n); }
	};

	inline ID3D11Device* Device()
	{
		auto r = RE::BSGraphics::Renderer::GetSingleton();
		return r ? reinterpret_cast<ID3D11Device*>(r->GetRuntimeData().forwarder) : nullptr;
	}

	// 差し替えて外した古いバッファ。描画がまだ使っているかもしれないので、しばらく待ってから手放す
	struct Retired
	{
		ID3D11Buffer*                         buf;
		std::chrono::steady_clock::time_point at;
	};
	inline std::mutex           g_retiredMutex;
	inline std::vector<Retired> g_retired;

	inline void Retire(ID3D11Buffer* a_buf, int a_refs)
	{
		std::lock_guard l(g_retiredMutex);
		const auto      now = std::chrono::steady_clock::now();
		for (auto it = g_retired.begin(); it != g_retired.end();) {
			if (now - it->at > std::chrono::seconds(10)) {
				it->buf->Release();
				it = g_retired.erase(it);
			} else {
				++it;
			}
		}
		for (int i = 0; i < a_refs; ++i) {
			g_retired.push_back({ a_buf, now });
		}
	}

	// CPU 側の写し（a_data）から GPU のバッファを新しく作り、a_b の頂点（a_index なら面）のバッファと差し替える。
	// 同じ区画の集まり（a_part）で同じバッファを指している区画もまとめて差し替える（区画ごとに参照を 1 つ持つ）。
	// ゲームの描画用の context（immediate context）は使わない（ID3D11Device は多スレッドから使ってよい）。
	// 以前は context に UpdateSubresource で書いていたが、作業スレッドから context を使うために入れた D3D11 の多スレッド保護が、
	// Bottled Shaders（Community Shaders のフォーク）と合わず、場所を移ると画面全体が灰色になりテクスチャが消えた（1.0.0、SE 1.7.104 で再現）
	inline bool Replace(RE::BSGraphics::TriShape* a_b, RE::NiSkinPartition* a_part, bool a_index, const void* a_data, std::size_t a_bytes)
	{
		if (DevFlags::On(DevFlags::kNoUpload)) {
			return false;  // 開発用: GPU に書かない
		}
		auto  dev = Device();
		auto& slot = a_index ? a_b->indexBuffer : a_b->vertexBuffer;
		auto  old = reinterpret_cast<ID3D11Buffer*>(slot);
		if (!dev || !old || !a_data) {
			return false;
		}
		D3D11_BUFFER_DESC bd{};
		old->GetDesc(&bd);
		if (a_bytes < bd.ByteWidth) {
			logger::warn("GPU のバッファを作り直せない: 写しが {} バイトで、バッファの {} バイトより小さい", a_bytes, bd.ByteWidth);
			return false;
		}
		D3D11_SUBRESOURCE_DATA init{};
		init.pSysMem = a_data;
		ID3D11Buffer* nb = nullptr;
		const HRESULT hr = dev->CreateBuffer(&bd, &init, &nb);
		if (FAILED(hr) || !nb) {
			logger::warn("GPU のバッファを作れない（HRESULT {:08X}）", static_cast<std::uint32_t>(hr));
			return false;
		}
		int holders = 0;
		auto swap = [&](RE::BSGraphics::TriShape* a_t) {
			auto& s = a_index ? a_t->indexBuffer : a_t->vertexBuffer;
			if (reinterpret_cast<ID3D11Buffer*>(s) != old) {
				return;
			}
			if (holders++) {
				nb->AddRef();
			}
			s = reinterpret_cast<REX::W32::ID3D11Buffer*>(nb);
		};
		if (a_part) {
			for (std::uint32_t i = 0; i < a_part->numPartitions; ++i) {
				if (auto t = a_part->partitions[i].buffData) {
					swap(t);
				}
			}
		}
		swap(a_b);  // a_part に入っていない（または a_part が無い）とき
		if (!holders) {
			nb->Release();
			return false;
		}
		Retire(old, holders);
		return true;
	}

	// CPU 側の頂点を GPU の頂点バッファへ書き戻す（新しいバッファを作って差し替える）
	inline bool Upload(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count, RE::NiSkinPartition* a_part)
	{
		return a_b && Replace(a_b, a_part, false, a_b->rawVertexData, Bytes(a_b, a_count));
	}

	// 自分が書き換えた物なら元に戻して GPU に書き戻し、記録を消す。戻したら true
	inline bool Restore(RE::BSGraphics::TriShape* a_b, std::uint32_t a_count, RE::NiSkinPartition* a_part)
	{
		auto e = Owned(a_b, a_count);
		if (!e) {
			return false;
		}
		std::memcpy(a_b->rawVertexData, e->orig.data(), e->orig.size());
		g_map.erase(a_b);
		Upload(a_b, a_count, a_part);
		return true;
	}

	// shape の全区画の頂点の写しを元に戻す。戻した数
	inline int RestoreGeometry(RE::BSGeometry* a_geo)
	{
		auto skin = a_geo->GetGeometryRuntimeData().skinInstance.get();
		auto part = skin ? skin->skinPartition.get() : nullptr;
		if (!part) {
			return 0;
		}
		int n = 0;
		for (std::uint32_t i = 0; i < part->numPartitions; ++i) {
			n += Restore(part->partitions[i].buffData, part->vertexCount, part) ? 1 : 0;
		}
		return n;
	}

	// ---- 書き換えが残った 3D への備え ----
	// ゲームが NPC の 3D を作り直すとき、書き換えたあとの頂点を写して新しい頂点の写しを作ることがある（頂点バッファのアドレスは変わるのに中身は書き換え済み）。
	// 記録（アドレス）が合わないので元に戻せず、判定も狂う（短いスカートと見なして帯を外し、服の脚は消えたまま＝脚が見えない）。
	// そこで、初めて見た（まだ書き換えていない）頂点を NPC ごと・位置と皮の重みを除いた中身＋面のハッシュごとに覚えておき、
	// 記録の無い頂点のうち、自分が「消した」頂点（位置が NaN＝切った布、または皮の重みが骨 0 番に 1＝服の脚を 1 点に集めた頂点）だけを、覚えておいた元に戻す。
	// 頂点バッファ全体は戻さない（同じ服でも NPC ごとに体型モーフ（OBody など）で位置が違い、全体を戻すと体が服を突き破るため）
	inline std::map<std::pair<std::uint32_t, std::uint64_t>, std::vector<std::uint8_t>> g_pristine;
	// 面（インデックス）を見ない鍵（頂点の数・大きさ・位置と皮の重みを除いた中身）の控え。NPC を問わない。
	// 面のハッシュまで含む鍵（TopoKey）で見つからなかったときの最後の手段
	inline std::map<std::uint64_t, std::vector<std::uint8_t>> g_pristineByVerts;
	// 元を覚えたときの、その NPC の体型モーフ（SKEE）。元から丸ごと戻すとき、今のモーフとの差だけを当て直す
	inline std::map<std::pair<std::uint32_t, std::uint64_t>, BodyMorph::Snapshot> g_pristineMorph;
	inline std::map<std::uint64_t, BodyMorph::Snapshot>                           g_pristineMorphByVerts;

	inline BodyMorph::Snapshot MorphOf(std::uint32_t a_actor)
	{
		auto actor = BodyMorph::Available() ? RE::TESForm::LookupByID<RE::Actor>(a_actor) : nullptr;
		return actor ? BodyMorph::Query(actor) : BodyMorph::Snapshot{};
	}

	// ---- 控えが増え続けないように ----
	// 書き換えの記録（g_map）と元の控え（g_pristine）は 1 つ数百 KB。前は消さなかったので、会った NPC × 服の数だけ増え続けた（ISSUES 2026-12-03）。
	// NPC ごとの控えは、その NPC が読み込みから外れたら消す（また現れたら、服ごとの控え {0, 鍵} と体型モーフの差で戻せる。RestoreWhole）。
	// 服ごとの控え（{0, 鍵}・g_pristineByVerts）は服の種類の数までしか増えないので残す。
	// 書き換えの記録は、読み込み中のどの NPC の 3D にも無い物を、合計が上限を超えた分だけ古い物から消す。
	// すぐには消さない: NPC が外れても、ゲームが覚えているモデルの頂点の写しが書き換え済みのまま次の NPC に使われることがある
	// （消したあとでそうなっても、切った跡があれば Refresh が控えから戻す）
	inline std::size_t g_unusedLimit = 32u << 20;  // 使われていない書き換えの記録の上限（バイト）。開発用の @sweeplimit で変えられる

	inline std::size_t PristineBytes()
	{
		std::size_t n = 0;
		for (const auto& [k, v] : g_pristine) {
			n += v.size();
		}
		for (const auto& [k, v] : g_pristineByVerts) {
			n += v.size();
		}
		return n;
	}

	// その NPC だけの元の控えを消す。消した数
	inline int ForgetActor(std::uint32_t a_actor)
	{
		if (!a_actor) {
			return 0;
		}
		int n = 0;
		for (auto it = g_pristine.lower_bound({ a_actor, 0ull }); it != g_pristine.end() && it->first.first == a_actor;) {
			it = g_pristine.erase(it);
			++n;
		}
		for (auto it = g_pristineMorph.lower_bound({ a_actor, 0ull }); it != g_pristineMorph.end() && it->first.first == a_actor;) {
			it = g_pristineMorph.erase(it);
		}
		return n;
	}

	struct SweepResult
	{
		std::size_t entries{ 0 }, bytes{ 0 }, unused{ 0 }, unusedBytes{ 0 }, erased{ 0 }, erasedBytes{ 0 };
	};

	// a_live: 読み込み中の NPC の 3D にある頂点の写し。そこに無い書き換えの記録を、合計が g_unusedLimit を超えた分だけ古い順に消す
	inline SweepResult Sweep(const std::unordered_set<const void*>& a_live)
	{
		SweepResult r;
		const auto  no = ++g_sweepNo;
		const auto&                     live = a_live;
		std::vector<std::pair<std::uint32_t, const void*>> unused;
		for (auto& [b, e] : g_map) {
			++r.entries;
			r.bytes += e.orig.size();
			if (live.contains(b)) {
				e.seen = no;
			} else {
				++r.unused;
				r.unusedBytes += e.orig.size();
				unused.emplace_back(e.seen, b);
			}
		}
		if (r.unusedBytes > g_unusedLimit) {
			std::sort(unused.begin(), unused.end());
			auto left = r.unusedBytes;
			for (const auto& [seen, b] : unused) {
				if (left <= g_unusedLimit) {
					break;
				}
				auto it = g_map.find(b);
				const auto sz = it->second.orig.size();
				g_map.erase(it);
				left -= sz;
				++r.erased;
				r.erasedBytes += sz;
			}
		}
		return r;
	}

	inline std::uint64_t BoneOrderHash(RE::NiSkinInstance* a_skin)
	{
		std::uint64_t h = 0x517cc1b727220a95ull;
		if (!a_skin || !a_skin->skinData || !a_skin->bones) {
			return h;
		}
		const auto nb = a_skin->skinData->GetBoneCount();
		h = (h ^ nb) * 0x100000001b3ull;
		for (std::uint32_t i = 0; i < nb; ++i) {
			auto b = a_skin->bones[i];
			const char* nm = (b && b->name.c_str()) ? b->name.c_str() : "";
			for (const unsigned char* p = reinterpret_cast<const unsigned char*>(nm); *p; ++p) {
				h = (h ^ *p) * 0x100000001b3ull;
			}
			h = (h ^ 0xFFu) * 0x100000001b3ull;
		}
		return h;
	}

	inline std::uint64_t VertKey(RE::BSGraphics::TriShape* a_b, std::uint32_t a_n, RE::NiSkinInstance* a_skin = nullptr)
	{
		auto       desc = a_b->vertexDesc;
		const auto stride = desc.GetSize();
		std::uint64_t h = 0x84222325cbf29ce4ull ^ (static_cast<std::uint64_t>(a_n) << 20) ^ stride;
		if (a_skin) {
			h = (h ^ BoneOrderHash(a_skin)) * 0x100000001b3ull;
		}
		const bool skinned = desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED);
		const auto off = skinned ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING) : 0u;
		const bool hasNorm = desc.HasFlag(RE::BSGraphics::Vertex::VF_NORMAL);
		const auto offNorm = hasNorm ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL) : 0u;
		const bool hasTan = desc.HasFlag(RE::BSGraphics::Vertex::VF_TANGENT);
		const auto offTan = hasTan ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_BINORMAL) : 0u;
		const auto posEnd = 16u;
		for (std::uint32_t v = 0; v < a_n; ++v) {
			const auto* vp = a_b->rawVertexData + static_cast<std::size_t>(v) * stride;
			for (std::uint32_t k = posEnd; k < stride; ++k) {
				if ((skinned && k >= off && k < off + 12) || (hasNorm && k >= offNorm && k < offNorm + 4) ||
				    (hasTan && k >= offTan && k < offTan + 4)) {
					continue;
				}
				h = (h ^ vp[k]) * 0x100000001b3ull;
			}
		}
		return h;
	}

	// 裾の線へ滑らせた頂点（頂点の中身の鍵 → 頂点番号と書いた位置）。3D が作り直されて記録が消えても、書いた位置のままの頂点だけを元に戻すため
	inline std::map<std::uint64_t, std::vector<std::pair<std::uint32_t, std::array<float, 3>>>> g_hemMoved;

	inline void NoteHemMoved(RE::BSGraphics::TriShape* a_b, std::uint32_t a_n, const std::vector<std::pair<std::uint32_t, std::array<float, 3>>>& a_moves)
	{
		if (a_moves.empty()) {
			return;
		}
		auto& list = g_hemMoved[VertKey(a_b, a_n)];
		for (const auto& m : a_moves) {
			if (std::find(list.begin(), list.end(), m) == list.end()) {
				list.push_back(m);
			}
		}
	}

	inline std::uint64_t TopoKey(RE::NiSkinPartition* a_part, RE::BSGraphics::TriShape* a_b, std::uint32_t a_n, RE::NiSkinInstance* a_skin = nullptr)
	{
		auto       desc = a_b->vertexDesc;
		const auto stride = desc.GetSize();
		std::uint64_t h = 0xcbf29ce484222325ull ^ (static_cast<std::uint64_t>(a_n) << 20) ^ stride;
		if (a_skin) {
			h = (h ^ BoneOrderHash(a_skin)) * 0x100000001b3ull;
		}
		const bool skinned = desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED);
		const auto off = skinned ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING) : 0u;
		const bool hasNorm = desc.HasFlag(RE::BSGraphics::Vertex::VF_NORMAL);
		const auto offNorm = hasNorm ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL) : 0u;
		const bool hasTan = desc.HasFlag(RE::BSGraphics::Vertex::VF_TANGENT);
		const auto offTan = hasTan ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_BINORMAL) : 0u;
		const auto posEnd = 16u;
		for (std::uint32_t v = 0; v < a_n; ++v) {
			const auto* vp = a_b->rawVertexData + static_cast<std::size_t>(v) * stride;
			for (std::uint32_t k = posEnd; k < stride; ++k) {
				if ((skinned && k >= off && k < off + 12) || (hasNorm && k >= offNorm && k < offNorm + 4) ||
				    (hasTan && k >= offTan && k < offTan + 4)) {
					continue;
				}
				h = (h ^ vp[k]) * 0x100000001b3ull;
			}
		}
		for (std::uint32_t i = 0; i < a_part->numPartitions; ++i) {
			auto& p = a_part->partitions[i];
			if (p.buffData && p.buffData->rawIndexData) {
				h ^= Hash(reinterpret_cast<const std::uint8_t*>(p.buffData->rawIndexData), static_cast<std::size_t>(p.triangles) * 6);
				h *= 0x100000001b3ull;
			}
		}
		return h;
	}

	inline bool HasNaN(RE::BSGraphics::TriShape* a_b, std::uint32_t a_n)
	{
		const auto stride = a_b->vertexDesc.GetSize();
		for (std::uint32_t v = 0; v < a_n; ++v) {
			if (std::isnan(reinterpret_cast<const float*>(a_b->rawVertexData + static_cast<std::size_t>(v) * stride)[2])) {
				return true;
			}
		}
		return false;
	}

	// 切った跡（NaN の頂点・1 点に集めた頂点）がある頂点の写しを、覚えた元から丸ごと戻す。体型モーフは、元を覚えたときと今の差だけを当て直す。
	// 跡の頂点だけを戻すと、別の NPC が切ったあとの写し（RaceMenu があると NPC ごとに服の写しが作られる）では、滑らせた裾・別の NPC の体型モーフ・
	// 区画ごとに食い違う写しが残り、裾の高さを誤って求めて裾より下の布が残った（裾が黒くなる。Nexus の報告、2026-12-05 に 1.5.97 + RaceMenu で再現）。
	// 跡が無ければ何もしない（-1）。戻したら頂点の数
	inline int RestoreWhole(RE::BSGeometry* a_geo, RE::BSGraphics::TriShape* a_b, std::uint32_t a_n, const std::vector<std::uint8_t>& a_org,
		const BodyMorph::Snapshot& a_orgMorph, std::uint32_t a_actor, RE::NiAVObject* a_root, const char* a_how)
	{
		auto       desc = a_b->vertexDesc;
		const auto stride = desc.GetSize();
		const bool skinned = desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED);
		const auto off = skinned ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING) : 0u;
		bool       traces = false;
		for (std::uint32_t v = 0; v < a_n && !traces; ++v) {
			const auto* cur = a_b->rawVertexData + static_cast<std::size_t>(v) * stride;
			if (std::isnan(reinterpret_cast<const float*>(cur)[2])) {
				traces = true;
			} else if (skinned && off + 12 <= stride) {
				const auto*   org = a_org.data() + static_cast<std::size_t>(v) * stride;
				std::uint16_t w[4];
				std::memcpy(w, cur + off, 8);
				traces = w[0] == 0x3C00 && w[1] == 0 && w[2] == 0 && w[3] == 0 && cur[off + 8] == 0 && std::memcmp(cur + off, org + off, 12) != 0;
			}
		}
		if (!traces) {
			return -1;
		}
		const auto t0 = std::chrono::steady_clock::now();
		std::vector<std::uint8_t> data = a_org;
		// 体型モーフの差（今 − 元を覚えたとき）
		BodyMorph::Snapshot diff;
		{
			const auto                   now = MorphOf(a_actor);
			std::map<std::string, float> d;
			for (const auto& e : now.morphs) {
				d[e.name] += e.value;
			}
			for (const auto& e : a_orgMorph.morphs) {
				d[e.name] -= e.value;
			}
			for (const auto& [name, v] : d) {
				if (std::fabs(v) > 1e-4f) {
					diff.morphs.push_back({ name, v });
				}
			}
			diff.hash = diff.morphs.empty() ? 0ull : 1ull;
		}
		int   moved = 0;
		float maxMove = 0.0f;
		if (!diff.empty()) {
			// 服に BODYTRI が無い・この shape が .tri に無いなら、SKEE もこの shape を動かさないので、差を当てる物は無い
			const auto tri = a_root ? BodyMorph::FindBodyTri(a_root, a_geo) : std::string{};
			if (!tri.empty()) {
				std::vector<std::array<float, 3>> pos(a_n);
				std::vector<char>                 hit(a_n, 0);
				for (std::uint32_t v = 0; v < a_n; ++v) {
					std::memcpy(pos[v].data(), data.data() + static_cast<std::size_t>(v) * stride, 12);
				}
				if (BodyMorph::ApplyToPositions(tri, a_geo->name.c_str(), diff, pos, hit, moved, maxMove)) {
					for (std::uint32_t v = 0; v < a_n; ++v) {
						if (hit[v]) {
							std::memcpy(data.data() + static_cast<std::size_t>(v) * stride, pos[v].data(), 12);
						}
					}
				}
			}
		}
		std::memcpy(a_b->rawVertexData, data.data(), data.size());
		auto skin = a_geo->GetGeometryRuntimeData().skinInstance.get();
		Upload(a_b, a_n, skin ? skin->skinPartition.get() : nullptr);
		logger::debug("    切った跡のある頂点の写しを {} から丸ごと戻した（NPC {:08X}、頂点 {} 個、体型モーフの差 {} 種で {} 個を最大 {:.2f} 動かした、{} µs）", a_how, a_actor, a_n,
			diff.morphs.size(), moved, maxMove, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
		return static_cast<int>(a_n);
	}

	// 記録の無い頂点: まだ書き換えていなければ元として覚える。書き換えの痕（NaN の頂点・1 点に集めた頂点）があれば、その頂点だけを覚えた元に戻す。戻した頂点の数
	inline int Refresh(RE::BSGeometry* a_geo, RE::BSGraphics::TriShape* a_b, std::uint32_t a_actor, RE::NiAVObject* a_root = nullptr)
	{
		auto skin = a_geo->GetGeometryRuntimeData().skinInstance.get();
		auto part = skin ? skin->skinPartition.get() : nullptr;
		if (!part || !a_b || !a_b->rawVertexData || !part->vertexCount) {
			return 0;
		}
		const auto n = part->vertexCount;
		if (Owned(a_b, n)) {
			return 0;
		}
		const auto bytes = Bytes(a_b, n);
		const auto key = std::make_pair(a_actor, TopoKey(part, a_b, n, skin));
		const auto vkey = VertKey(a_b, n, skin);
		// 元の探し方: この NPC の元 → 別 NPC の元（面あり）→ 頂点だけの鍵（骨の並び順も含むので別衣装の素体とは衝突しない）。
		// 同じ服の NPC は頂点バッファを共有することがあり、後から処理される NPC は「初めて見る」ときにはもう別の NPC が切ったあと
		// （＝この NPC の元は記録できない）。なので、元は NPC を問わない控えにも必ず持ち、この NPC の元が無ければそれで戻す
		const std::vector<std::uint8_t>* src = nullptr;
		const BodyMorph::Snapshot*       srcMorph = nullptr;
		const char*                      how = "";
		bool                             own = false;
		static const BodyMorph::Snapshot kNoMorph{};
		auto                             morphAt = [](auto& a_map, const auto& a_k) {
            auto m = a_map.find(a_k);
            return m != a_map.end() ? &m->second : &kNoMorph;
		};
		if (auto it = g_pristine.find(key); it != g_pristine.end()) {
			src = &it->second;
			srcMorph = morphAt(g_pristineMorph, key);
			own = true;
		} else if (auto gt = g_pristine.find(std::make_pair(0u, key.second)); gt != g_pristine.end()) {
			src = &gt->second;
			srcMorph = morphAt(g_pristineMorph, gt->first);
			how = "別 NPC の元（面あり）";
		} else if (auto jt = g_pristineByVerts.find(vkey); jt != g_pristineByVerts.end()) {
			src = &jt->second;
			srcMorph = morphAt(g_pristineMorphByVerts, vkey);
			how = "別 NPC の元（頂点のみ）";
		}
		if (!src) {
			if (!HasNaN(a_b, n)) {
				const auto morph = MorphOf(a_actor);
				g_pristine[key].assign(a_b->rawVertexData, a_b->rawVertexData + bytes);
				g_pristineMorph[key] = morph;
				logger::debug("    元を覚えた: NPC {:08X}、頂点 {}、面ありの鍵 {:016X}（体型モーフ {} 種）", a_actor, n, key.second, morph.morphs.size());
				g_pristine[std::make_pair(0u, key.second)].assign(a_b->rawVertexData, a_b->rawVertexData + bytes);
				g_pristineMorph[std::make_pair(0u, key.second)] = morph;
				g_pristineByVerts[vkey].assign(a_b->rawVertexData, a_b->rawVertexData + bytes);
				g_pristineMorphByVerts[vkey] = morph;
			} else {
				logger::debug("    元が無い: 切られた頂点（NaN）を渡されたが、覚えた元が見つからない（頂点 {}、NPC {:08X}、面ありの鍵 {:016X}）", n, a_actor, key.second);
			}
			return 0;
		}
		const std::vector<std::uint8_t>& orgv = *src;
		if (orgv.size() != bytes) {
			return 0;
		}
		if (const int whole = RestoreWhole(a_geo, a_b, n, orgv, *srcMorph, a_actor, a_root, own ? "この NPC の元" : how); whole >= 0) {
			return whole;
		}
		auto       desc = a_b->vertexDesc;
		const auto stride = desc.GetSize();
		const bool skinned = desc.HasFlag(RE::BSGraphics::Vertex::VF_SKINNED);
		const auto off = skinned ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING) : 0u;
		int        restored = 0;
		// 体型モーフ（SKEE）は当て直すときに位置から法線・接線を計算し直す。切った頂点（NaN）が残ったまま計算されると、
		// 隣の頂点の法線・接線が壊れ（長さが 1 でない）、裾が真っ黒に描かれる（Nexus の報告、2026-12-05 に 1.5.97 + RaceMenu で再現）。
		// 位置を戻すだけでは直らないので、壊れた法線・接線は元の物に戻す
		const bool hasNorm = desc.HasFlag(RE::BSGraphics::Vertex::VF_NORMAL);
		const auto offNorm = hasNorm ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL) : 0u;
		const bool hasTan = desc.HasFlag(RE::BSGraphics::Vertex::VF_TANGENT);
		const auto offTan = hasTan ? desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_BINORMAL) : 0u;
		auto badDir = [](const std::uint8_t* a_p) {
			float l = 0.0f;
			for (int i = 0; i < 3; ++i) {
				const float c = a_p[i] / 127.5f - 1.0f;
				l += c * c;
			}
			return l < 0.5f || l > 1.6f;
		};
		int fixedDir = 0;
		for (std::uint32_t v = 0; v < n; ++v) {
			auto*       cur = a_b->rawVertexData + static_cast<std::size_t>(v) * stride;
			const auto* org = orgv.data() + static_cast<std::size_t>(v) * stride;
			bool        nan = std::isnan(reinterpret_cast<const float*>(cur)[2]);
			if (hasNorm && offNorm + 4 <= stride &&
				(badDir(cur + offNorm) || (hasTan && offTan + 4 <= stride && badDir(cur + offTan)))) {
				if (fixedDir < 3) {
					logger::debug("    壊れた法線・接線: 頂点 {} 法線 {:02X} {:02X} {:02X} {:02X} 接線 {:02X} {:02X} {:02X} {:02X}（元 {:02X} {:02X} {:02X}）", v, cur[offNorm],
						cur[offNorm + 1], cur[offNorm + 2], cur[offNorm + 3], hasTan ? cur[offTan] : 0, hasTan ? cur[offTan + 1] : 0, hasTan ? cur[offTan + 2] : 0,
						hasTan ? cur[offTan + 3] : 0, org[offNorm], org[offNorm + 1], org[offNorm + 2]);
				}
				std::memcpy(cur + offNorm, org + offNorm, 4);
				if (hasTan && offTan + 4 <= stride) {
					std::memcpy(cur + offTan, org + offTan, 4);
				}
				++fixedDir;
				++restored;
			}
			bool        collapsed = false;
			if (skinned && off + 12 <= stride) {
				std::uint16_t w[4];
				std::memcpy(w, cur + off, 8);
				collapsed = w[0] == 0x3C00 && w[1] == 0 && w[2] == 0 && w[3] == 0 && cur[off + 8] == 0 && std::memcmp(cur + off, org + off, 12) != 0;
			}
			if (nan) {
				std::memcpy(cur, org, 12);  // 位置だけ
				++restored;
			} else if (collapsed) {
				std::memcpy(cur, org, 12);
				std::memcpy(cur + off, org + off, 12);
				++restored;
			}
			// 皮の重みは体型モーフで変わらないので、書き換えた分（お尻の揺れ骨の重みを混ぜる・重みの写し替え）を常に元に戻す。
			// 戻さないと、3D が作り直されるたびに処理し直す中で重みを混ぜ足し続け、お尻の揺れ骨に引かれてスカートが引きつる
			if (!nan && !collapsed && skinned && off + 12 <= stride && std::memcmp(cur + off, org + off, 12) != 0) {
				std::memcpy(cur + off, org + off, 12);
				++restored;
			}
		}
		if (auto mv = g_hemMoved.find(VertKey(a_b, n)); mv != g_hemMoved.end()) {
			for (const auto& [v, q] : mv->second) {
				if (v >= n) {
					continue;
				}
				auto* cur = a_b->rawVertexData + static_cast<std::size_t>(v) * stride;
				if (std::memcmp(cur, q.data(), 12) == 0) {  // 体型モーフで位置が違う頂点は、滑らせた物ではないので触らない
					std::memcpy(cur, orgv.data() + static_cast<std::size_t>(v) * stride, 12);
					++restored;
				}
			}
		}
		if (fixedDir) {
			logger::info("    壊れた法線・接線を元に戻した: {} 頂点（NPC {:08X}。体型モーフが切った頂点のまま計算し直した跡）", fixedDir, a_actor);
		}
		if (restored) {
			Upload(a_b, n, part);
			if (!own) {
				logger::debug("    切り済みの頂点を {} で戻した（NPC {:08X}、頂点 {} 個）", how, a_actor, restored);
			}
		} else if (!own) {
			// 別 NPC の元と比べて書き換えの痕が無い＝この NPC の元がそのまま見えている。この NPC の元として覚える（体型モーフの位置も含めて）
			g_pristine[key].assign(a_b->rawVertexData, a_b->rawVertexData + bytes);
			g_pristineMorph[key] = MorphOf(a_actor);
			logger::debug("    元を覚えた: NPC {:08X}、頂点 {}、面ありの鍵 {:016X}（別 NPC の元と同じ・痕なし）", a_actor, n, key.second);
		}
		return restored;
	}
}
