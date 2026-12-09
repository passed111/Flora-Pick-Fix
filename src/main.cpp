#include "F4SE/F4SE.h"
#include "RE/Fallout.h"

#include <REX/REX.h>

#include <Windows.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>

#undef ERROR

constexpr std::uint32_t kHarvestedFormFlag = 1u << 13;

namespace
{
	bool          g_cfgEnabled = true;
	bool          g_cfgAffectWorkshop = false;
	std::uint32_t g_cfgHarvestedFormFlag = kHarvestedFormFlag;

	RE::BGSKeyword* g_workshopItemKeyword = nullptr;
	bool            g_workshopKeywordsTried = false;

	void LogStep(const char* a_step)
	{
		wchar_t exePath[MAX_PATH]{};
		if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) return;
		std::wstring path(exePath);
		const auto pos = path.find_last_of(L"\\/");
		if (pos == std::wstring::npos) return;
		path = path.substr(0, pos + 1) + L"Data\\F4SE\\Logs\\FloraPickFix.steps.log";

		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"a") != 0 || !f) return;
		std::fprintf(f, "%s\n", a_step);
		std::fflush(f);
		std::fclose(f);
	}

	void InstallProduce3DHook();

	void ResolveWorkshopKeywords()
	{
		if (g_workshopKeywordsTried) return;

		g_workshopItemKeyword = RE::TESForm::GetFormByID<RE::BGSKeyword>(0x00054BA6);
		if (!g_workshopItemKeyword) return;
		g_workshopKeywordsTried = true;
		REX::INFO("[FloraPickFix] WorkshopItemKeyword resolved");
	}

	inline constexpr REL::VariantID kHarvestEventSource{ 693088, 2193351 };

	RE::BSTEventSource<RE::TESHarvestEvent::ItemHarvested>* GetHarvestEventSource()
	{
		LogStep("harvest: enter");
		static const std::uintptr_t target = kHarvestEventSource.address();
		LogStep("harvest: id resolved");
		using func_t = decltype(&RE::TESHarvestEvent::ItemHarvested::GetEventSource);
		auto* src = reinterpret_cast<func_t>(target)();
		LogStep("harvest: thunk returned");
		return src;
	}

	std::recursive_mutex g_mutex;

	struct FloraEntry
	{
		std::uint32_t filterInfo;
		RE::hknpBodyId bodyId;
	};

	std::unordered_map<RE::TESObjectREFR*, FloraEntry> g_modifiedRefs;

	void LoadConfig()
	{
		wchar_t dllPath[MAX_PATH]{};
		GetModuleFileNameW(GetModuleHandleW(L"FloraPickFix.dll"), dllPath, MAX_PATH);
		std::wstring configPath(dllPath);
		auto pos = configPath.find_last_of(L"\\/");
		if (pos != std::wstring::npos)
			configPath = configPath.substr(0, pos + 1);
		configPath += L"FloraPickFix.toml";

		FILE* f = nullptr;
		_wfopen_s(&f, configPath.c_str(), L"rb");
		if (!f) return;

		std::string cs;
		char        buf[1024]{};
		while (fgets(buf, sizeof(buf), f)) {
			std::string line(buf);
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
				line.pop_back();
			auto trimFront = [&]() {
				while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front())))
					line.erase(0, 1);
			};
			trimFront();
			if (line.empty() || line[0] == '#') continue;
			if (line[0] == '[') {
				auto e = line.find(']');
				if (e != std::string::npos) cs = line.substr(1, e - 1);
				continue;
			}
			auto eq = line.find('=');
			if (eq == std::string::npos) continue;
			std::string k = line.substr(0, eq);
			while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.pop_back();
			std::string v = line.substr(eq + 1);
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(0, 1);
			while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();

			if (cs == "General" && k == "bEnabled") {
				if (v == "false" || v == "0") g_cfgEnabled = false;
			} else if (cs == "General" && k == "bAffectWorkshop") {
				if (v == "false" || v == "0") g_cfgAffectWorkshop = false;
			} else if (cs == "General" && k == "iHarvestedFormFlag") {

				const auto m = std::strtoul(v.c_str(), nullptr, 0);
				if (m != 0) g_cfgHarvestedFormFlag = static_cast<std::uint32_t>(m);
			}
		}
		fclose(f);
	}

	RE::TESProduceForm* GetProduceForm(RE::TESBoundObject* a_base)
	{
		const auto ft = a_base->GetFormType();
		if (ft == RE::ENUM_FORM_ID::kFLOR) return static_cast<RE::TESFlora*>(a_base);
		if (ft == RE::ENUM_FORM_ID::kTREE) return static_cast<RE::TESObjectTREE*>(a_base);
		return nullptr;
	}

	bool IsHarvested(RE::TESObjectREFR* a_ref)
	{
		return (a_ref->GetFormFlags() & g_cfgHarvestedFormFlag) != 0;
	}

	bool IsHarvestableFlora(RE::TESObjectREFR* a_ref)
	{
		auto* base = a_ref->GetObjectReference();
		if (!base) return false;
		auto* produce = GetProduceForm(base);
		return produce && produce->produceItem;
	}

	bool SetFloraCollisionLayer(RE::TESObjectREFR* a_ref)
	{
		auto* root3D = a_ref->Get3D();
		if (!root3D) return false;
		if (!RE::bhkWorld::EnableCollision(root3D, false, true, true)) return false;

		{
			std::lock_guard lk(g_mutex);
			if (g_modifiedRefs.find(a_ref) == g_modifiedRefs.end())
				g_modifiedRefs[a_ref] = FloraEntry{};
		}
		return true;
	}

	bool SyncOneTrackedRef(RE::TESObjectREFR* a_ref)
	{
		bool done = false;
		__try {
			auto* root3D = a_ref->Get3D();
			if (root3D) {
				RE::bhkWorld::EnableCollision(root3D, !IsHarvested(a_ref), true, true);
				done = true;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
		return done;
	}

	bool SyncTrackedAfterLoad()
	{
		std::lock_guard lk(g_mutex);
		int done = 0;
		int notReady = 0;
		for (auto& it : g_modifiedRefs) {
			if (!it.first) continue;
			if (SyncOneTrackedRef(it.first))
				++done;
			else
				++notReady;
		}
		if (notReady) return false;
		REX::INFO("[FloraPickFix] post-load: resynced {} refs", done);
		g_modifiedRefs.clear();
		return true;
	}

	bool IsWorkshopOwned(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref) return false;
		ResolveWorkshopKeywords();
		if (!g_workshopItemKeyword) return false;

		return a_ref->GetLinkedRef(g_workshopItemKeyword) != nullptr;
	}

	void OnHarvested(RE::TESObjectREFR* a_ref)
	{
		if (!IsHarvestableFlora(a_ref)) return;

		const bool workshop = IsWorkshopOwned(a_ref);
		if (workshop && !g_cfgAffectWorkshop) return;

		if (SetFloraCollisionLayer(a_ref)) {
			REX::INFO("[FloraPickFix] harvested 0x{:08X} -> collision disabled{}",
				a_ref->GetFormID(), workshop ? " (workshop)" : "");
		}
	}

	class HarvestSink :
		public RE::BSTEventSink<RE::TESHarvestEvent::ItemHarvested>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(
			const RE::TESHarvestEvent::ItemHarvested& a_evt,
			RE::BSTEventSource<RE::TESHarvestEvent::ItemHarvested>*) override
		{
			if (!g_cfgEnabled) return RE::BSEventNotifyControl::kContinue;
			if (a_evt.referenceHarvested)
				OnHarvested(a_evt.referenceHarvested);
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	HarvestSink g_harvestSink;

	class CellAttachSink :
		public RE::BSTEventSink<RE::TESCellAttachDetachEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(
			const RE::TESCellAttachDetachEvent& a_evt,
			RE::BSTEventSource<RE::TESCellAttachDetachEvent>*) override
		{
			if (!g_cfgEnabled || !a_evt.isAttaching)
				return RE::BSEventNotifyControl::kContinue;
			auto* ref = a_evt.refr.get();
			if (!ref || !IsHarvestableFlora(ref) || !IsHarvested(ref))
				return RE::BSEventNotifyControl::kContinue;
			if (IsWorkshopOwned(ref) && !g_cfgAffectWorkshop)
				return RE::BSEventNotifyControl::kContinue;
			if (SetFloraCollisionLayer(ref)) {
				REX::INFO("[FloraPickFix] attach: re-disabled collision on harvested 0x{:08X}",
					ref->GetFormID());
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	CellAttachSink g_cellAttachSink;

	bool g_resyncPending = false;

	class LoadDoneSink :
		public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(
			const RE::MenuOpenCloseEvent& a_evt,
			RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (!g_resyncPending || a_evt.opening) return RE::BSEventNotifyControl::kContinue;
			if (SyncTrackedAfterLoad()) g_resyncPending = false;
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	LoadDoneSink g_loadDoneSink;

	void RegisterEventSinks()
	{
		auto* harvestSource = GetHarvestEventSource();
		LogStep(harvestSource ? "load: harvest source ok" : "load: harvest source null");
		if (harvestSource) {
		LogStep("load: registering harvest sink");
		harvestSource->RegisterSink(&g_harvestSink);
		LogStep("load: harvest sink ok");
		REX::INFO("[FloraPickFix] harvest event sink registered");
		} else {
		REX::ERROR("[FloraPickFix] failed to get harvest event source");

		}

		LogStep("load: before attach source");
		auto* attachSource = RE::TESCellAttachDetachEvent::GetEventSource();
		LogStep("load: attach source ok");
		if (attachSource) {
		attachSource->RegisterSink(&g_cellAttachSink);
		REX::INFO("[FloraPickFix] cell attach/detach sink registered");
		} else {
		REX::ERROR("[FloraPickFix] failed to get cell attach/detach event source");
		}

		if (auto* ui = RE::UI::GetSingleton()) {
			ui->GetEventSource<RE::MenuOpenCloseEvent>()->RegisterSink(&g_loadDoneSink);
			REX::INFO("[FloraPickFix] menu open/close sink registered");
		} else {
			REX::ERROR("[FloraPickFix] failed to get UI singleton");
		}

		InstallProduce3DHook();
	}

	struct Detour
	{
		void* m_trampoline = nullptr;

		bool Install(std::uintptr_t a_target, std::uintptr_t a_hook, std::size_t a_len)
		{
			if (a_len < 14 || a_len > 20) return false;

			std::byte original[20]{};
			std::memcpy(original, reinterpret_cast<void*>(a_target), a_len);

			auto& tramp = REL::GetTrampoline();
			m_trampoline = tramp.allocate(a_len + 14);
			if (!m_trampoline) return false;
			std::memcpy(m_trampoline, original, a_len);

			{
				auto* tail = static_cast<std::uint8_t*>(m_trampoline) + a_len;
				tail[0] = 0xFF;
				tail[1] = 0x25;
				*reinterpret_cast<std::uint32_t*>(tail + 2) = 0;
				*reinterpret_cast<std::uint64_t*>(tail + 6) = a_target + a_len;
			}

			std::byte patch[20]{};
			patch[0] = static_cast<std::byte>(0xFF);
			patch[1] = static_cast<std::byte>(0x25);
			*reinterpret_cast<std::uint32_t*>(patch + 2) = 0;
			*reinterpret_cast<std::uint64_t*>(patch + 6) = a_hook;
			for (std::size_t i = 14; i < a_len; ++i) patch[i] = static_cast<std::byte>(0x90);

			DWORD oldProtect = 0;
			if (!VirtualProtect(reinterpret_cast<void*>(a_target), a_len, PAGE_EXECUTE_READWRITE, &oldProtect))
				return false;
			std::memcpy(reinterpret_cast<void*>(a_target), patch, a_len);
			VirtualProtect(reinterpret_cast<void*>(a_target), a_len, oldProtect, &oldProtect);
			FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(a_target), a_len);
			return true;
		}

		template <class F>
		F* Call() const { return reinterpret_cast<F*>(m_trampoline); }
	};

	std::size_t PrologueLen(const std::uint8_t* p)
	{
		std::size_t n = 0;
		while (n < 14) {
			const std::uint8_t b = p[n];
			if (b == 0x55 || b == 0x56 || b == 0x57 || b == 0x53 || b == 0x54) {
				n += 1;
			} else if (b == 0x48 && p[n + 1] == 0x89 && p[n + 3] == 0x24) {
				n += 5;
			} else if (b == 0x48 && p[n + 1] == 0x83 && p[n + 2] == 0xEC) {
				n += 4;
			} else if (b == 0x48 && p[n + 1] == 0x8B && p[n + 2] == 0x81) {
				n += 7;
			} else if (b == 0x41 && p[n + 1] == 0x0F && p[n + 2] == 0xB6) {
				n += 4;
			} else {
				return 0;
			}
		}
		return n;
	}

	using UpdateProduce3DFn = void(RE::TESObjectREFR*, RE::NiAVObject*, bool);
	Detour g_produce3dDetour;
	UpdateProduce3DFn* g_origUpdateProduce3D = nullptr;

	void Hook_UpdateProduce3D(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, bool a_queued)
	{
		if (g_origUpdateProduce3D)
			g_origUpdateProduce3D(a_ref, a_root, a_queued);

		__try {
			if (a_ref && a_root) {
				const bool harvested = (a_ref->GetFormFlags() & 0x2000) != 0;
				RE::bhkWorld::EnableCollision(a_root, !harvested, true, true);
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
		}
	}

	std::uintptr_t FindUpdateProduce3D()
	{
		__try {
			auto* module = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
			if (!module) return 0;
			auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
			auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

			const std::uint8_t* text = nullptr;
			std::size_t          textSize = 0;
			const auto*          sec = IMAGE_FIRST_SECTION(nt);
			for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
				if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
				text = module + sec->VirtualAddress;
				textSize = sec->Misc.VirtualSize;
				break;
			}
			if (!text || textSize < 0x1000) return 0;

			constexpr std::uint8_t kCprd[] = { 0xBA, 0x43, 0x50, 0x52, 0x44 };
			for (std::size_t i = 0; i + sizeof(kCprd) <= textSize; ++i) {
				if (text[i] != kCprd[0]) continue;
				if (std::memcmp(text + i, kCprd, sizeof(kCprd)) != 0) continue;

				const std::size_t limit = (i + 0x200 < textSize - 5) ? i + 0x200 : textSize - 5;
				for (std::size_t k = i; k < limit; ++k) {
					if (text[k] != 0xE8) continue;
					std::int32_t rel = 0;
					std::memcpy(&rel, text + k + 1, sizeof(rel));
					const std::ptrdiff_t off = static_cast<std::ptrdiff_t>(k) + 5 + rel;
					if (off < 0 || static_cast<std::size_t>(off) + 16 > textSize) continue;
					const auto* target = text + off;
					if (target[0] == 0x48 && target[1] == 0x85 && target[2] == 0xD2 &&
						target[3] == 0x0F && target[4] == 0x84) {
						return reinterpret_cast<std::uintptr_t>(target);
					}
				}
			}
			return 0;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return 0;
		}
	}

	void InstallProduce3DHook()
	{
		const auto entry = FindUpdateProduce3D();
		if (!entry) {
			REX::ERROR("[FloraPickFix] UpdateProduce3D not found, collision sync disabled");
			LogStep("hook: produce3d not found");
			return;
		}
		const auto* head = reinterpret_cast<const std::uint8_t*>(entry);
		if (!(head[0] == 0x48 && head[1] == 0x85 && head[2] == 0xD2 && head[3] == 0x0F && head[4] == 0x84)) {
			REX::ERROR("[FloraPickFix] unexpected UpdateProduce3D entry @0x{:X}", entry);
			LogStep("hook: bad entry");
			return;
		}

		const auto target = entry + 9;
		const auto len = PrologueLen(reinterpret_cast<const std::uint8_t*>(target));
		if (!len) {
			REX::ERROR("[FloraPickFix] unexpected UpdateProduce3D prologue @0x{:X}", target);
			LogStep("hook: bad prologue");
			return;
		}
		if (g_produce3dDetour.Install(target, reinterpret_cast<std::uintptr_t>(&Hook_UpdateProduce3D), len)) {
			g_origUpdateProduce3D = g_produce3dDetour.Call<UpdateProduce3DFn>();
			REX::INFO("[FloraPickFix] UpdateProduce3D hooked @0x{:X} ({} bytes)", target, len);
			LogStep("hook: produce3d installed");
		} else {
			REX::ERROR("[FloraPickFix] failed to hook UpdateProduce3D");
			LogStep("hook: produce3d install failed");
		}
	}
}

F4SE_PLUGIN_QUERY(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	if (const auto data = F4SE::PluginVersionData::GetSingleton()) {
		a_info->infoVersion = F4SE::PluginInfo::kVersion;
		a_info->name = data->GetPluginName().data();
		a_info->version = data->GetPluginVersion().pack();
	}
	const auto ver = a_f4se->RuntimeVersion();
	if (ver < REL::Version(F4SE::RUNTIME_1_10_163)) {
		REX::ERROR("unsupported runtime version {}", ver);
		return false;
	}
	return true;
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	LogStep("load: enter");
	F4SE::InitInfo initInfo{};
	initInfo.trampoline = true;
	initInfo.trampolineSize = 128;
	F4SE::Init(a_f4se, initInfo);

	LogStep("load: init ok");
	LoadConfig();
	LogStep("load: config ok");
	REX::INFO("[FloraPickFix] loaded (enabled={})", g_cfgEnabled);
	LogStep("load: logged");
	if (!g_cfgEnabled) return true;

	LogStep("load: before listener");
	auto* messaging = F4SE::GetMessagingInterface();
	if (messaging) {
		messaging->RegisterListener([](F4SE::MessagingInterface::Message* a_msg) {
			using M = F4SE::MessagingInterface;
			if (a_msg->type == M::kGameDataReady) {
				LogStep("game data ready: registering sinks");
				RegisterEventSinks();
				LogStep("game data ready: sinks done");
			} else if (a_msg->type == M::kPostLoadGame) {
				g_resyncPending = true;
			}
		});
	}

	return true;
}
