#include "PCH.h"

#include "BodyMorph.h"
#include "EnvLog.h"
#include "Layout.h"

namespace Probe
{
	void Early();
	void Install();
	void OnGameLoaded();
}

#ifdef MINISKIRT_DEVTOOLS
namespace DebugCmd
{
	void Install();
}
#endif

namespace
{
	void InitializeLog()
	{
		auto path = logger::log_directory();
		if (!path) {
			return;
		}
		*path /= "MiniSkirt.log"sv;

		// 起動のたびに新しいファイルにする（前の起動の分は MiniSkirt.1.log・MiniSkirt.2.log に残す）。
		// 1 つが 5 MB を超えたら同じように回すので、全部で 15 MB を超えない（1.3.2 までは追記するだけで、遊ぶほど大きくなった）
		constexpr std::size_t kMaxBytes = 5 * 1024 * 1024;
		constexpr std::size_t kKeep = 2;
		std::shared_ptr<spdlog::sinks::sink> sink;
		try {
			sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(path->string(), kMaxBytes, kKeep, true);
		} catch (const spdlog::spdlog_ex&) {
			// 前のログを回せなかった（ほかのプログラムが開いているなど）。追記で続ける
			sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), false);
		}
		auto log = std::make_shared<spdlog::logger>("global", std::move(sink));
#ifdef MINISKIRT_DEVTOOLS
		log->set_level(spdlog::level::debug);
#else
		log->set_level(spdlog::level::info);  // 設定（debug_log）を読んだら変える
#endif
		// 1 行ごとにはディスクへ書かない。警告以上はすぐ、ほかは 2 秒ごと（ゲームが固まっても、書く係は別のスレッドなので残る）
		log->flush_on(spdlog::level::warn);
		spdlog::set_default_logger(std::move(log));
		spdlog::flush_every(std::chrono::seconds(2));
		spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kPostPostLoad) {
			BodyMorph::Init();
		}
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			logger::info("データの読み込み完了 (kDataLoaded)");
			EnvLog::Write();
			BodyMorph::Init();  // 念のため（kPostPostLoad 未発火環境向け）
			Probe::Install();
#ifdef MINISKIRT_DEVTOOLS
			DebugCmd::Install();
#endif
		}
		if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
			Probe::OnGameLoaded();
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	InitializeLog();
	SKSE::Init(a_skse);

	logger::info("################ 起動 ################");
	logger::info("MiniSkirt v{} を読み込みました", SKSE::PluginDeclaration::GetSingleton()->GetVersion().string());
	logger::info("ゲームのバージョン: {}", a_skse->RuntimeVersion().string());
	Layout::LogStartup();

	// 設定を読む（ログの詳しさもここで決まる）
	Probe::Early();

	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
