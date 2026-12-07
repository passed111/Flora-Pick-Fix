#include "F4SE/F4SE.h"
#include "RE/Fallout.h"

#include <REX/REX.h>

#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>
#include <vector>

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
		auto* dataHandler = RE::TESDataHandler::GetSingleton();
		if (!dataHandler) return;
		g_workshopItemKeyword = dataHandler->LookupForm<RE::BGSKeyword>(0x00054BA6, "Fallout4.esm");
		g_workshopKeywordsTried = true;
		REX::INFO("[FloraPickFix] WorkshopItemKeyword lookup: {}", g_workshopItemKeyword ? "ok" : "MISSING");
	}

	struct RawDetour
	{
		std::uintptr_t m_target = 0;
		std::byte      m_origBytes[5] = {};
		void*          m_origTrampoline = nullptr;

		bool Install(std::uintptr_t a_target, std::uintptr_t a_hook)
		{
			m_target = a_target;
			std::memcpy(m_origBytes, reinterpret_cast<void*>(a_target), sizeof(m_origBytes));
			auto&            tramp = REL::GetTrampoline();
			constexpr size_t kTrampSize = sizeof(m_origBytes) + sizeof(REL::ASM::JMP14);
			m_origTrampoline = tramp.allocate(kTrampSize);
			if (!m_origTrampoline)
				return false;
			std::memcpy(m_origTrampoline, m_origBytes, sizeof(m_origBytes));
			REL::ASM::JMP14 jmpBack(a_target + sizeof(m_origBytes));
			std::memcpy(static_cast<std::byte*>(m_origTrampoline) + sizeof(m_origBytes), &jmpBack, sizeof(jmpBack));
			return tramp.write_jmp5(a_target, a_hook);
		}

		template <class F>
		F* Call() const { return reinterpret_cast<F*>(m_origTrampoline); }
		explicit operator bool() const { return m_origTrampoline != nullptr; }
	};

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

	bool SetFloraCollisionLayer(RE::TESObjectREFR* a_ref, RE::COL_LAYER , bool a_track)
	{
		auto* root3D = a_ref->Get3D();
		if (!root3D) return false;
		if (!RE::bhkWorld::EnableCollision(root3D, false, true, true)) return false;

		if (a_track) {
			std::lock_guard lk(g_mutex);
			if (g_modifiedRefs.find(a_ref) == g_modifiedRefs.end())
				g_modifiedRefs[a_ref] = FloraEntry{};
		}
		return true;
	}

	bool RestoreFloraCollisionLayer(RE::TESObjectREFR* a_ref)
	{
		auto it = g_modifiedRefs.find(a_ref);
		if (it == g_modifiedRefs.end()) return false;
		auto* root3D = a_ref->Get3D();
		if (root3D)
			RE::bhkWorld::EnableCollision(root3D, true, true, true);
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

		if (SetFloraCollisionLayer(a_ref, RE::COL_LAYER::kNonCollidable, true)) {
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
			if (SetFloraCollisionLayer(ref, RE::COL_LAYER::kNonCollidable, true)) {
				REX::INFO("[FloraPickFix] attach: re-disabled collision on harvested 0x{:08X}",
					ref->GetFormID());
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	CellAttachSink g_cellAttachSink;

	using ConsoleExecFn = void(const char*);
	RawDetour g_consoleDetour;

	std::string FirstTokenLower(const char* a_cmd)
	{
		std::string s(a_cmd ? a_cmd : "");
		auto start = s.find_first_not_of(" \t\r\n");
		if (start == std::string::npos) return {};
		auto end = s.find_first_of(" \t\r\n", start);
		std::string tok = s.substr(start, end - start);
		std::transform(tok.begin(), tok.end(), tok.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return tok;
	}

	std::string GetToken(const char* a_cmd, int a_index)
	{
		std::string s(a_cmd ? a_cmd : "");
		auto start = s.find_first_not_of(" \t\r\n");
		int idx = 0;
		while (start != std::string::npos) {
			auto end = s.find_first_of(" \t\r\n", start);
			if (idx == a_index) return s.substr(start, end - start);
			start = s.find_first_not_of(" \t\r\n", end);
			++idx;
		}
		return {};
	}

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

	bool FindSwitchIndex(RE::NiAVObject* a_obj, int a_depth, std::uint32_t& a_outIndex)
	{
		if (!a_obj || a_depth > 8) return false;
		if (auto* sw = a_obj->IsSwitchNode()) {
			a_outIndex = *reinterpret_cast<const std::uint32_t*>(
				reinterpret_cast<const std::uint8_t*>(sw) + 0x140);
			return true;
		}
		if (auto* node = a_obj->IsNode()) {
			for (std::uint32_t i = 0; i < node->children.size(); ++i)
				if (FindSwitchIndex(node->children[i].get(), a_depth + 1, a_outIndex))
					return true;
		}
		return false;
	}

	void DumpAllFlora(RE::TESObjectCELL* a_cell)
	{
		if (!a_cell) return;
		auto& refs = a_cell->references;
		int   n = 0;
		for (std::uint32_t i = 0; i < refs.size(); ++i) {
			auto* ref = refs[i].get();
			if (!ref || !IsHarvestableFlora(ref)) continue;
			auto*       base = ref->GetObjectReference();
			const char* ed = base ? base->GetFormEditorID() : "?";
			bool        hasCol = false;
			std::uint32_t swIdx = 0xFFFFFFFF;
			bool          hasSwitch = false;
			if (auto* r3d = ref->Get3D()) {
				hasCol = RE::bhkUtilFunctions::FindFirstCollisionObject(r3d) != nullptr;
				hasSwitch = FindSwitchIndex(r3d, 0, swIdx);
			}
			REX::INFO("[FloraPickFix] dump 0x{:08X} \"{}\" col={} formFlags=0x{:08X} switch={}/{} harvested(0x{:X})={} workshop={}",
				ref->GetFormID(), ed, hasCol ? "Y" : "N",
				ref->GetFormFlags(),
				hasSwitch ? "Y" : "N", hasSwitch ? static_cast<int>(swIdx) : -1,
				g_cfgHarvestedFormFlag, IsHarvested(ref) ? "Y" : "N",
				IsWorkshopOwned(ref) ? "Y" : "N");
			++n;
		}
		REX::INFO("[FloraPickFix] dump: {} harvestable flora in cell", n);
	}

	const char* LayerName(int l)
	{
		switch (l) {
		case 1: return "Static";
		case 2: return "AnimStatic";
		case 4: return "Clutter";
		case 9: return "Trees";
		case 10: return "Props";
		case 11: return "Water";
		case 15: return "NonCollidable";
		case 30: return "CharController";
		case 32: return "DeadBip";
		case 35: return "CollisionBox";
		default: return "?";
		}
	}

	void DumpColTree(RE::NiAVObject* a_obj, int a_depth, int& a_count)
	{
		if (!a_obj) return;
		if (auto co = a_obj->GetCollisionObject()) {
			auto*       npc = static_cast<RE::bhkNPCollisionObject*>(co.get());
			const auto* body = npc->GetBody();
			const int   layer = body ? static_cast<int>(body->m_collisionFilterInfo & 0x7F) : -1;
			const char* nm = a_obj->name.empty() ? "(noname)" : a_obj->name.c_str();
			REX::INFO("    [col d{}] node=\"{}\" layer={}({}) filter=0x{:08X}",
				a_depth, nm, layer, LayerName(layer),
				body ? body->m_collisionFilterInfo : 0u);
			++a_count;
		}
		if (auto* node = a_obj->IsNode()) {
			for (std::uint32_t i = 0; i < node->children.size(); ++i)
				DumpColTree(node->children[i].get(), a_depth + 1, a_count);
		}
	}

	void DumpFloraTrees(RE::TESObjectCELL* a_cell)
	{
		if (!a_cell) return;
		auto& refs = a_cell->references;
		for (std::uint32_t i = 0; i < refs.size(); ++i) {
			auto* ref = refs[i].get();
			if (!ref || !IsHarvestableFlora(ref)) continue;
			auto* base = ref->GetObjectReference();
			REX::INFO("[FloraPickFix] tree 0x{:08X} \"{}\"",
				ref->GetFormID(), base ? base->GetFormEditorID() : "?");
			int c = 0;
			DumpColTree(ref->Get3D(), 0, c);
			REX::INFO("[FloraPickFix]   -> {} collision object(s)", c);
		}
	}

	int DisableAllFlora(RE::TESObjectCELL* a_cell)
	{
		if (!a_cell) return 0;
		auto& refs = a_cell->references;
		int   n = 0;
		for (std::uint32_t i = 0; i < refs.size(); ++i) {
			auto* ref = refs[i].get();
			if (!ref || !IsHarvestableFlora(ref)) continue;
			auto* r3d = ref->Get3D();
			if (!r3d) continue;
			if (RE::bhkWorld::EnableCollision(r3d, false, true, true)) ++n;
		}
		return n;
	}

	int ForceAllFlora(RE::TESObjectCELL* a_cell, RE::COL_LAYER a_layer)
	{
		if (!a_cell || !a_cell->GetbhkWorld()) return 0;
		auto& refs = a_cell->references;
		int   n = 0;
		for (std::uint32_t i = 0; i < refs.size(); ++i) {
			auto* ref = refs[i].get();
			if (!ref || !IsHarvestableFlora(ref)) continue;
			if (SetFloraCollisionLayer(ref, a_layer, true)) ++n;
		}
		return n;
	}

	int RestoreAllFlora()
	{
		std::lock_guard lk(g_mutex);
		int             n = 0;
		std::vector<RE::TESObjectREFR*> refs;
		refs.reserve(g_modifiedRefs.size());
		for (auto& p : g_modifiedRefs) refs.push_back(p.first);
		for (auto* r : refs)
			if (RestoreFloraCollisionLayer(r)) ++n;
		g_modifiedRefs.clear();
		return n;
	}

	void Hook_ConsoleExec(const char* a_command)
	{
		if (a_command) {
			const std::string tok = FirstTokenLower(a_command);
			if (tok == "florafix") {
				std::string sub = GetToken(a_command, 1);
				std::transform(sub.begin(), sub.end(), sub.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });

				if (sub == "clear") {
					std::lock_guard lk(g_mutex);
					g_modifiedRefs.clear();
					REX::INFO("[FloraPickFix] clear: done");
				} else if (sub == "count") {
					std::lock_guard lk(g_mutex);
					REX::INFO("[FloraPickFix] count: {} flora tracked", g_modifiedRefs.size());
				} else if (sub == "scan") {
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetParentCell())
						ScanAndFixHarvested(player->GetParentCell());
				} else if (sub == "dump") {
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetParentCell())
						DumpAllFlora(player->GetParentCell());
				} else if (sub == "tree") {
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetParentCell())
						DumpFloraTrees(player->GetParentCell());
				} else if (sub == "disable") {
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetParentCell()) {
						int n = DisableAllFlora(player->GetParentCell());
						REX::INFO("[FloraPickFix] disable: removed collision on {} flora", n);
					}
				} else if (sub == "all") {
					auto* player = RE::PlayerCharacter::GetSingleton();
					if (player && player->GetParentCell()) {
						int n = ForceAllFlora(player->GetParentCell(), RE::COL_LAYER::kNonCollidable);
						REX::INFO("[FloraPickFix] all: forced {} flora non-collidable", n);
					}
				} else if (sub == "restore") {
					int n = RestoreAllFlora();
					REX::INFO("[FloraPickFix] restore: restored {} flora", n);
				} else if (sub == "pick") {

					auto handle = RE::Console::GetPickRef();
					auto refPtr = handle.get();
					auto* ref = refPtr.get();
					if (!ref) {
						REX::INFO("[FloraPickFix] pick: no ref selected in console");
					} else {
						auto* base = ref->GetObjectReference();
						REX::INFO("[FloraPickFix] pick: ref 0x{:08X} base 0x{:08X} baseName=\"{}\" 3d={} harvested={}",
							ref->GetFormID(),
							base ? base->GetFormID() : 0,
							base ? base->GetFormEditorID() : "(null)",
							ref->Get3D() ? "Y" : "N",
							IsHarvested(ref) ? "Y" : "N");
						bool ok = SetFloraCollisionLayer(ref, RE::COL_LAYER::kNonCollidable, true);
						REX::INFO("[FloraPickFix] pick: SetFloraCollisionLayer -> {}", ok ? "OK" : "FAIL");
					}
				} else {
					REX::INFO("[FloraPickFix] usage: florafix [tree|disable|dump|all|restore|scan|count|clear|pick]");
				}
				return;
			}
		}
		g_consoleDetour.Call<ConsoleExecFn>()(a_command);
	}

	void InstallConsoleHook()
	{
		auto consAddr = RE::ID::Console::ExecuteCommand.address();
		if (g_consoleDetour.Install(consAddr, reinterpret_cast<std::uintptr_t>(&Hook_ConsoleExec)))
			REX::INFO("[FloraPickFix] console hook installed");
		else
			REX::ERROR("[FloraPickFix] failed to hook console");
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
			if (a_msg->type == M::kGameDataReady) {
				ResolveWorkshopKeywords();
				InstallConsoleHook();
			} else if (a_msg->type == M::kPostLoadGame) {
				std::lock_guard lk(g_mutex);
				g_modifiedRefs.clear();
				REX::INFO("[FloraPickFix] post-load: tracking cleared");

				auto* player = RE::PlayerCharacter::GetSingleton();
				if (player && player->GetParentCell())
					ScanAndFixHarvested(player->GetParentCell());
			}
		});
	}

	auto* harvestSource = RE::TESHarvestEvent::ItemHarvested::GetEventSource();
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
