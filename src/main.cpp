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

	void ResolveWorkshopKeywords()
	{
		if (g_workshopKeywordsTried) return;

		g_workshopItemKeyword = RE::TESForm::GetFormByID<RE::BGSKeyword>(0x00054BA6);
		if (!g_workshopItemKeyword) return;
		g_workshopKeywordsTried = true;
		REX::INFO("[FloraPickFix] WorkshopItemKeyword resolved");
	}

	inline constexpr REL::VariantID kHarvestEventSource{ 693088, 2193351 };

	bool LooksLikeQEventSource(const std::uint8_t* a_addr)
	{
		constexpr std::uint8_t kPrologue[] = { 0x48, 0x83, 0xEC, 0x28 };
		constexpr std::uint8_t kEpilogue[] = { 0x48, 0x83, 0xC4, 0x28, 0xC3 };
		if (std::memcmp(a_addr, kPrologue, sizeof(kPrologue)) != 0) return false;
		for (std::size_t i = sizeof(kPrologue); i + sizeof(kEpilogue) <= 0x100; ++i) {
			if (std::memcmp(a_addr + i, kEpilogue, sizeof(kEpilogue)) == 0) return true;
		}
		return false;
	}

	RE::BSTEventSource<RE::TESHarvestEvent::ItemHarvested>* GetHarvestEventSource()
	{
		static REL::Relocation<std::uintptr_t> target{ kHarvestEventSource };
		auto* addr = reinterpret_cast<const std::uint8_t*>(target.address());
		if (!LooksLikeQEventSource(addr)) {
			REX::ERROR("[FloraPickFix] harvest event source check failed @0x{:X}, sink not registered",
				target.address());
			return nullptr;
		}
		using func_t = decltype(&RE::TESHarvestEvent::ItemHarvested::GetEventSource);
		return reinterpret_cast<func_t>(target.address())();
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

	void ScanAndFixHarvested(RE::TESObjectCELL* a_cell);

	class CellFullyLoadedSink :
		public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(
			const RE::TESCellFullyLoadedEvent& a_evt,
			RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override
		{
			if (!g_cfgEnabled) return RE::BSEventNotifyControl::kContinue;
			ScanAndFixHarvested(a_evt.cell);
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	CellFullyLoadedSink g_cellFullyLoadedSink;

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

	void DumpFloraFlags(RE::TESObjectREFR* a_ref)
	{
		auto* base = a_ref->GetObjectReference();
		const char* baseName = base ? base->GetFormEditorID() : "?";

		REX::INFO("[FloraPickFix] 0x{:08X} \"{}\" formFlags=0x{:08X} harvested(0x{:X})={} workshop={}",
			a_ref->GetFormID(), baseName, a_ref->GetFormFlags(),
			g_cfgHarvestedFormFlag, IsHarvested(a_ref) ? "Y" : "N",
			IsWorkshopOwned(a_ref) ? "Y" : "N");
	}

	void ScanAndFixHarvested(RE::TESObjectCELL* a_cell)
	{
		if (!a_cell || !a_cell->GetbhkWorld()) return;

		auto& refs = a_cell->references;
		int totalFlora = 0;
		int harvested = 0;
		int skippedWorkshop = 0;
		int alreadyTracked = 0;
		int fixed = 0;
		int no3d = 0;
		int enableFailed = 0;
		for (std::uint32_t i = 0; i < refs.size(); ++i) {
			auto* ref = refs[i].get();
			if (!ref) continue;
			if (!IsHarvestableFlora(ref)) continue;
			++totalFlora;

			bool isH = IsHarvested(ref);
			if (!isH) continue;
			++harvested;

			if (!g_cfgAffectWorkshop && IsWorkshopOwned(ref)) {
				++skippedWorkshop;
				continue;
			}

			DumpFloraFlags(ref);

			if (g_modifiedRefs.find(ref) != g_modifiedRefs.end()) {
				++alreadyTracked;
				continue;
			}

			auto* r3d = ref->Get3D();
			if (!r3d) { ++no3d; continue; }

			if (RE::bhkWorld::EnableCollision(r3d, false, true, true)) {
				std::lock_guard lk(g_mutex);
				if (g_modifiedRefs.find(ref) == g_modifiedRefs.end())
					g_modifiedRefs[ref] = FloraEntry{};
				++fixed;
			} else {
				++enableFailed;
			}
		}

		REX::INFO("[FloraPickFix] scan cell 0x{:08X}: totalFlora={} harvested={} skippedWorkshop={} alreadyTracked={} fixed={} no3d={} enableFailed={}",
			a_cell->GetFormID(), totalFlora, harvested, skippedWorkshop, alreadyTracked, fixed, no3d, enableFailed);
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
	F4SE::InitInfo initInfo{};
	initInfo.trampoline = true;
	initInfo.trampolineSize = 128;
	F4SE::Init(a_f4se, initInfo);

	LoadConfig();
	REX::INFO("[FloraPickFix] loaded (enabled={})", g_cfgEnabled);
	if (!g_cfgEnabled) return true;

	auto* messaging = F4SE::GetMessagingInterface();
	if (messaging) {
		messaging->RegisterListener([](F4SE::MessagingInterface::Message* a_msg) {
			using M = F4SE::MessagingInterface;
			if (a_msg->type == M::kPostLoadGame) {
				std::lock_guard lk(g_mutex);
				g_modifiedRefs.clear();
				REX::INFO("[FloraPickFix] post-load: tracking cleared");

				auto* player = RE::PlayerCharacter::GetSingleton();
				if (player && player->GetParentCell())
					ScanAndFixHarvested(player->GetParentCell());
			}
		});
	}

	auto* harvestSource = GetHarvestEventSource();
	if (harvestSource) {
		harvestSource->RegisterSink(&g_harvestSink);
		REX::INFO("[FloraPickFix] harvest event sink registered");
	} else {
		REX::ERROR("[FloraPickFix] failed to get harvest event source");
	}

	auto* cellSource = RE::TESCellFullyLoadedEvent::GetEventSource();
	if (cellSource) {
		cellSource->RegisterSink(&g_cellFullyLoadedSink);
		REX::INFO("[FloraPickFix] cell fully loaded sink registered");
	} else {
		REX::ERROR("[FloraPickFix] failed to get cell fully loaded event source");
	}

	auto* attachSource = RE::TESCellAttachDetachEvent::GetEventSource();
	if (attachSource) {
		attachSource->RegisterSink(&g_cellAttachSink);
		REX::INFO("[FloraPickFix] cell attach/detach sink registered");
	} else {
		REX::ERROR("[FloraPickFix] failed to get cell attach/detach event source");
	}

	return true;
}
