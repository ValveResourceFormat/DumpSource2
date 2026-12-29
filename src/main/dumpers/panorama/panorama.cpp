/**
 * =============================================================================
 * DumpSource2
 * Copyright (C) 2026 ValveResourceFormat Contributors
 * =============================================================================
 *
 * This program is free software; you can redistribute it and/or modify it under
 * the terms of the GNU General Public License, version 3.0, as published by the
 * Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more
 * details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "panorama.h"
#include "gamedata.h"
#include "globalvariables.h"
#include "modules.h"
#include "output.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <spdlog/spdlog.h>

namespace Dumpers::Panorama
{

using namespace GameData;

// Panel factories and their attribute lists are filled by static initializers when the module loads.
// The SDK has no Panorama headers, so these layouts are read at the offsets the game uses.
// TODO: Remove when the SDK has CPanel2DFactory, its map and CUtlSymbolTableMT

static constexpr int g_MaxPanelTypes = 4096;
static constexpr int g_MaxPanelAttributes = 128;
static constexpr int g_MaxPanelSymbols = 100000;
static constexpr int g_MaxSymbolPages = 256;
static constexpr size_t g_PanelFactorySearch = 256;
inline constexpr const char* g_PanelFactoryString = "CPanel2DFactory:  Factory for";

struct PanelAttribute_t
{
	const char* m_pszName;
	uint16_t m_Symbol;
	uint8_t m_Pad[6];
	void* m_pUnknown;
	PanelAttribute_t* m_pNext;
};

struct PanelAttributeList_t
{
	PanelAttribute_t* m_pHead;
};

struct PanelTypeName_t
{
	uint16_t m_Symbol;
	uint8_t m_Pad[6];
	const char* m_pszName;
	PanelTypeName_t* m_pParent;
};

struct PanelFactory_t
{
	void* m_pfnSymbol;
	void* m_pfnCreate;
	PanelTypeName_t* m_pName;
	PanelAttributeList_t* m_pAttributes;
};

struct PanelFactoryMapNode_t
{
	int m_Left;
	int m_Right;
	int m_Parent;
	int m_Tag;
	uint16_t m_Key;
	uint8_t m_Pad[6];
	PanelFactory_t* m_pFactory;
	void* m_pNameObject;
};

struct PanelFactoryMap_t
{
	void* m_pLessFunc;
	int m_nCount;
	int m_nAllocated;
	PanelFactoryMapNode_t* m_pElements;
	int m_Root;
	int m_NumElements;
	int m_FirstFree;
};

struct SymbolPage_t
{
	unsigned int m_nTotalSize;
	unsigned int m_nUsedSize;
	const char* m_pMemory;
};

struct PanelSymbolTable_t
{
	uint8_t m_HashTable[0x20];
	int m_nSymbols;
	int m_Pad;
	const uint32_t* m_pHandles;
	int m_nHandleAllocation;
	int m_nHandleGrow;
	unsigned int m_nPageOffsetBits;
	unsigned int m_nPageOffsetMask;
	int m_nPages;
	int m_nPageAllocation;
	SymbolPage_t* m_pPages;
};

struct PanelType_t
{
	std::string m_Name;
	std::string m_Parent;
	std::vector<std::string> m_Attributes;
	bool m_bFactory = false;
};

static bool IsPrintableName(const char* name, size_t maxLength = 256)
{
	if (!name)
		return false;

	for (size_t i = 0; i < maxLength; i++)
	{
		if (name[i] == '\0')
			return i > 0;

		if ((uint8_t)name[i] < 0x20 || (uint8_t)name[i] > 0x7E)
			return false;
	}

	return false;
}

static const char* SymbolString(const CModule& module, const PanelSymbolTable_t* table, uint16_t symbol)
{
	if (symbol >= table->m_nSymbols || !table->m_pHandles)
		return nullptr;

	auto handle = table->m_pHandles[symbol];
	auto page = handle >> table->m_nPageOffsetBits;
	auto offset = handle & table->m_nPageOffsetMask;

	if (page >= (unsigned int)table->m_nPages)
		return nullptr;

	auto& memPage = table->m_pPages[page];
	if (!memPage.m_pMemory || offset >= memPage.m_nUsedSize)
		return nullptr;

	return memPage.m_pMemory + offset;
}

static const char* ValidateSymbolTable(const CModule& module, const PanelSymbolTable_t* table)
{
	if (!table)
		return "symbol table";

	if (table->m_nSymbols <= 0 || table->m_nSymbols > g_MaxPanelSymbols)
		return "symbol count";

	if (!table->m_pHandles || table->m_nHandleAllocation < table->m_nSymbols)
		return "symbol handles";

	if (table->m_nPageOffsetBits == 0 || table->m_nPageOffsetBits > 31)
		return "symbol page bits";

	if (table->m_nPageOffsetMask != ((1u << table->m_nPageOffsetBits) - 1))
		return "symbol page mask";

	if (table->m_nPages <= 0 || table->m_nPages > g_MaxSymbolPages || !table->m_pPages)
		return "symbol pages";

	for (int i = 0; i < table->m_nPages; i++)
	{
		auto& page = table->m_pPages[i];
		if (!page.m_pMemory || page.m_nUsedSize > page.m_nTotalSize)
			return "symbol page";
	}

	return nullptr;
}

// A RIP relative lea, 7 bytes with the displacement at offset 3 like the loads GetGlobalFromSignatureMatch reads
static bool IsRipRelativeLea(const uint8_t* code)
{
	return (code[0] == 0x48 || code[0] == 0x4C) && code[1] == 0x8D && (code[2] & 0xC7) == 0x05;
}

// Other CUtlRBTree walks match the factory constructor signature, the constructor is the one that logs this string
static bool LoadsPanelFactoryString(const CModule& module, const uint8_t* match)
{
	auto end = (const uint8_t*)module.m_base + module.m_size;
	for (auto code = match; code + 7 <= end && code < match + g_PanelFactorySearch; code++)
	{
		if (!IsRipRelativeLea(code))
			continue;

		auto name = Modules::GetGlobalFromSignatureMatch<const char>(code);
		// The log line ends with a newline, so Modules::IsValidName rejects it
		if (name && Modules::FindModuleContaining(name) && !strncmp(name, g_PanelFactoryString, strlen(g_PanelFactoryString)))
			return true;
	}

	return false;
}

static uint8_t* FindPanelSymbolTable(CModule& module)
{
	int error;
	auto match = (uint8_t*)module.FindSignature(g_PanelSymbolTableSignature, sizeof(g_PanelSymbolTableSignature) - 1, error);
	if (error == SIG_FOUND_MULTIPLE)
		return nullptr;

#ifndef _WIN32
	if (!match)
	{
		match = (uint8_t*)module.FindSignature(g_PanelSymbolTableSignatureAlt, sizeof(g_PanelSymbolTableSignatureAlt) - 1, error);
		if (error == SIG_FOUND_MULTIPLE)
			return nullptr;
	}
#endif

	if (!match || !Modules::IsRipRelativeLoad(match))
		return nullptr;

	return match;
}

static uint8_t* FindPanelFactoryMap(CModule& module, int& matches)
{
	uint8_t* found = nullptr;
	matches = 0;
	SignatureIterator iterator(module.m_base, module.m_size, g_PanelFactoryMapSignature, sizeof(g_PanelFactoryMapSignature) - 1);
	while (auto code = (uint8_t*)iterator.FindNext(true))
	{
		if (!LoadsPanelFactoryString(module, code))
			continue;

		found = code;
		matches++;
	}

	return found;
}

// Other shared attribute registrations match too, the last one is the one that loads this name
static bool LoadsSharedPanelAttributeHead(const CModule& module, const uint8_t* match)
{
#ifdef _WIN32
	auto lea = match + 28;
#else
	auto lea = match + 7;
#endif
	if (lea + 7 > (const uint8_t*)module.m_base + module.m_size || !IsRipRelativeLea(lea))
		return false;

	auto name = Modules::GetGlobalFromSignatureMatch<const char>(lea);
	return Modules::IsValidName(name) && !strcmp(name, g_SharedPanelAttributeHead);
}

static uint8_t* FindSharedPanelAttributeHead(CModule& module, int& matches)
{
	uint8_t* found = nullptr;
	matches = 0;
	SignatureIterator iterator(module.m_base, module.m_size, g_SharedPanelAttributeSignature, sizeof(g_SharedPanelAttributeSignature) - 1);
	while (auto code = (uint8_t*)iterator.FindNext(true))
	{
		if (!LoadsSharedPanelAttributeHead(module, code))
			continue;

		found = code;
		matches++;
	}

	return found;
}

static const char* ValidateFactoryMap(const CModule& module, const PanelFactoryMap_t* map)
{
	if (!Modules::IsInModule(module, map) || !map->m_pElements)
		return "map";

	if (map->m_nCount <= 0 || map->m_nCount > g_MaxPanelTypes || map->m_nAllocated < map->m_nCount)
		return "count";

	if (map->m_NumElements != map->m_nCount)
		return "element count";

	if (map->m_Root < 0 || map->m_Root >= map->m_nCount)
		return "root";

	return nullptr;
}

static bool ReadAttributes(const CModule& module, const PanelFactory_t* factory, std::vector<std::string>& attributes)
{
	if (!factory->m_pAttributes)
		return true;

	if (!Modules::IsInModule(module, factory->m_pAttributes))
		return false;

	std::vector<const PanelAttribute_t*> seen;
	for (auto attribute = factory->m_pAttributes->m_pHead; attribute; attribute = attribute->m_pNext)
	{
		if (!Modules::IsInModule(module, attribute) || !Modules::IsValidName(attribute->m_pszName))
			return false;

		if (std::find(seen.begin(), seen.end(), attribute) != seen.end() || (int)seen.size() >= g_MaxPanelAttributes)
			return false;

		seen.push_back(attribute);
		attributes.emplace_back(attribute->m_pszName);
	}

	std::sort(attributes.begin(), attributes.end());
	return true;
}

static bool ReadSharedPanelAttributes(CModule& module, std::vector<std::string>& attributes)
{
	int matches;
	auto match = FindSharedPanelAttributeHead(module, matches);
	if (matches != 1)
	{
		spdlog::critical("Could not find the shared panel attribute list in {}, update g_SharedPanelAttributeSignature in gamedata.h", module.m_pszModule);
		return false;
	}

#ifdef _WIN32
	if (!Modules::IsRipRelativeLoad(match))
#else
	// The Linux registration stores the new head
	if (match[0] != 0x48 || match[1] != 0x89 || (match[2] & 0xC7) != 0x05)
#endif
	{
		spdlog::critical("Shared panel attribute list signature in {} does not point at the list head, update g_SharedPanelAttributeSignature in gamedata.h", module.m_pszModule);
		return false;
	}

	auto head = Modules::GetGlobalFromSignatureMatch<PanelAttribute_t*>(match);
	if (!Modules::IsInModule(module, head) || !*head || !Modules::IsInModule(module, *head) || !Modules::IsValidName((*head)->m_pszName) || strcmp((*head)->m_pszName, g_SharedPanelAttributeHead))
	{
		spdlog::critical("Shared panel attribute list in {} has an invalid head, the list layout in the dumper needs updating", module.m_pszModule);
		return false;
	}

	std::vector<const PanelAttribute_t*> seen;
	for (auto attribute = *head; attribute; attribute = attribute->m_pNext)
	{
		if (!Modules::IsInModule(module, attribute) || !Modules::IsValidName(attribute->m_pszName))
		{
			spdlog::critical("Shared panel attribute list in {} has an invalid entry, the list layout in the dumper needs updating", module.m_pszModule);
			return false;
		}

		if (std::find(seen.begin(), seen.end(), attribute) != seen.end() || (int)seen.size() >= g_MaxPanelAttributes)
		{
			spdlog::critical("Shared panel attribute list in {} is too long or loops, the list layout in the dumper needs updating", module.m_pszModule);
			return false;
		}

		seen.push_back(attribute);
		// The same list also holds the event handlers, which start with on
		if (strncmp(attribute->m_pszName, "on", 2))
			attributes.emplace_back(attribute->m_pszName);
	}

	if (attributes.empty())
	{
		spdlog::critical("Shared panel attribute list in {} has no attributes, the list layout in the dumper needs updating", module.m_pszModule);
		return false;
	}

	std::sort(attributes.begin(), attributes.end());
	spdlog::debug("Found {} shared panel attributes in {}", attributes.size(), module.m_pszModule);
	return true;
}

static void AddSharedPanelAttributes(std::map<std::string, PanelType_t>& types, const std::vector<std::string>& shared)
{
	auto panel = types.find("Panel");
	if (panel == types.end())
		return;

	for (const auto& name : shared)
	{
		if (std::find(panel->second.m_Attributes.begin(), panel->second.m_Attributes.end(), name) == panel->second.m_Attributes.end())
			panel->second.m_Attributes.push_back(name);
	}

	std::sort(panel->second.m_Attributes.begin(), panel->second.m_Attributes.end());
}

static bool ReadPanelTypes(CModule& module, const PanelFactoryMap_t* map, const PanelSymbolTable_t* table, std::map<std::string, PanelType_t>& types)
{
	for (int i = 0; i < map->m_nCount; i++)
	{
		auto& node = map->m_pElements[i];

		// Free nodes keep their own index as the left child
		if (node.m_Left == i)
			continue;

		if (!Modules::IsInModule(module, node.m_pFactory))
		{
			spdlog::critical("Panel factory {} in {} is not in the module, the factory map layout in the dumper needs updating", i, module.m_pszModule);
			return false;
		}

		auto name = SymbolString(module, table, node.m_Key);
		if (!IsPrintableName(name))
		{
			spdlog::critical("Panel factory {} in {} has no layout name, CUtlSymbolTableMT in the dumper needs updating", i, module.m_pszModule);
			return false;
		}

		PanelType_t type;
		type.m_Name = name;
		type.m_bFactory = node.m_pFactory->m_pfnCreate != nullptr;

		if (node.m_pFactory->m_pName)
		{
			if (!Modules::IsInModule(module, node.m_pFactory->m_pName) || !Modules::IsValidName(node.m_pFactory->m_pName->m_pszName) || type.m_Name != node.m_pFactory->m_pName->m_pszName)
			{
				spdlog::critical("Panel type {} in {} has a name object that does not match its symbol, the factory layout in the dumper needs updating", name, module.m_pszModule);
				return false;
			}

			if (auto parent = node.m_pFactory->m_pName->m_pParent)
			{
				if (!Modules::IsInModule(module, parent) || !Modules::IsValidName(parent->m_pszName))
				{
					spdlog::critical("Panel type {} in {} has an invalid parent, the factory layout in the dumper needs updating", name, module.m_pszModule);
					return false;
				}

				type.m_Parent = parent->m_pszName;
			}
		}

		if (!ReadAttributes(module, node.m_pFactory, type.m_Attributes))
		{
			spdlog::critical("Panel type {} in {} has an invalid attribute list, the factory layout in the dumper needs updating", name, module.m_pszModule);
			return false;
		}

		if (!types.emplace(type.m_Name, std::move(type)).second)
		{
			spdlog::critical("Panel type {} is registered twice in {}", name, module.m_pszModule);
			return false;
		}
	}

	if ((int)types.size() != map->m_NumElements)
	{
		spdlog::critical("Read {} panel types from {}, the map has {}", types.size(), module.m_pszModule, map->m_NumElements);
		return false;
	}

	return true;
}

static bool WriteModule(const char* moduleName, const std::map<std::string, PanelType_t>& types)
{
	const auto outputPath = Globals::outputPath / "panorama";
	std::filesystem::create_directories(outputPath);

	const auto path = outputPath / (GetModuleFileName(moduleName) + ".txt");
	std::ofstream output(path);
	output << "// Dumped by https://github.com/ValveResourceFormat/DumpSource2\n\n";

	for (const auto& [name, type] : types)
	{
		output << name;
		if (!type.m_Parent.empty())
			output << " : " << type.m_Parent;
		if (!type.m_bFactory)
			output << " // reserved";
		output << "\n";

		for (const auto& attribute : type.m_Attributes)
			output << "\t" << attribute << "\n";

		output << "\n";
		Globals::stringsIgnoreStream << name << "\n";
		if (!type.m_Parent.empty())
			Globals::stringsIgnoreStream << type.m_Parent << "\n";
		for (const auto& attribute : type.m_Attributes)
			Globals::stringsIgnoreStream << attribute << "\n";
	}

	return CloseOutput(output, path);
}

static nlohmann::json GetPanelsJson(const std::map<std::string, std::map<std::string, PanelType_t>>& modules)
{
	auto array = nlohmann::json::array();

	for (const auto& [module, types] : modules)
	{
		for (const auto& [name, type] : types)
		{
			nlohmann::json json;
			json["name"] = name;
			json["module"] = module;
			if (!type.m_Parent.empty())
				json["parent"] = type.m_Parent;
			if (!type.m_bFactory)
				json["factory"] = false;
			if (!type.m_Attributes.empty())
				json["attributes"] = type.m_Attributes;
			array.push_back(std::move(json));
		}
	}

	return array;
}

bool Dump()
{
	std::map<std::string, std::map<std::string, PanelType_t>> modules;
	bool foundRequired = false;

	for (auto& module : Modules::allModules)
	{
		int matches;
		auto match = FindPanelFactoryMap(module, matches);

		if (matches > 1)
		{
			spdlog::critical("Found multiple panel factory constructors in {}, update g_PanelFactoryMapSignature in gamedata.h", module.m_pszModule);
			return false;
		}

		if (!match)
		{
			if (!strcmp(module.m_pszModule, g_RequiredPanelModule))
			{
				spdlog::critical("Could not find the panel factory map in {}, update g_PanelFactoryMapSignature in gamedata.h", module.m_pszModule);
				return false;
			}

			continue;
		}

		if (!strcmp(module.m_pszModule, g_RequiredPanelModule))
			foundRequired = true;

		auto found = Modules::GetGlobalFromSignatureMatch<void>(match);
#ifdef _WIN32
		auto map = (PanelFactoryMap_t*)found;
#else
		// The Linux constructor loads the map's root field
		auto map = (PanelFactoryMap_t*)((uint8_t*)found - offsetof(PanelFactoryMap_t, m_Root));
#endif
		if (auto invalid = ValidateFactoryMap(module, map))
		{
			spdlog::critical("Panel factory map in {} has an invalid {}, update g_PanelFactoryMapSignature in gamedata.h", module.m_pszModule, invalid);
			return false;
		}

		auto tableMatch = FindPanelSymbolTable(module);
		if (!tableMatch)
		{
			spdlog::critical("Could not find the panel symbol table in {}, update g_PanelSymbolTableSignature in gamedata.h", module.m_pszModule);
			return false;
		}

		auto table = *Modules::GetGlobalFromSignatureMatch<PanelSymbolTable_t*>(tableMatch);
		if (auto invalid = ValidateSymbolTable(module, table))
		{
			spdlog::critical("Panel symbol table in {} has an invalid {}, the table layout in the dumper needs updating", module.m_pszModule, invalid);
			return false;
		}

		spdlog::debug("Found {} panel types in {}", map->m_NumElements, module.m_pszModule);

		if (!ReadPanelTypes(module, map, table, modules[module.m_pszModule]))
			return false;
	}

	if (!foundRequired)
	{
		spdlog::critical("Required module {} did not load", g_RequiredPanelModule);
		return false;
	}

	if (modules.empty())
	{
		spdlog::info("No panel factory maps found, not writing panorama panels");
		return true;
	}

	auto panorama = std::find_if(Modules::allModules.begin(), Modules::allModules.end(), [](const CModule& module) { return !strcmp(module.m_pszModule, g_SharedPanelModule); });
	if (panorama == Modules::allModules.end())
	{
		spdlog::critical("Required module {} did not load", g_SharedPanelModule);
		return false;
	}

	std::vector<std::string> shared;
	if (!ReadSharedPanelAttributes(*panorama, shared))
		return false;

	for (auto& [module, types] : modules)
		AddSharedPanelAttributes(types, shared);

	std::unordered_set<std::string> fileNames;
	size_t count = 0;
	for (const auto& [module, types] : modules)
	{
		fileNames.insert(GetModuleFileName(module));
		if (!WriteModule(module.c_str(), types))
			return false;
		count += types.size();
	}

	RemoveOrphanFiles(Globals::outputPath / "panorama", fileNames, "panorama");
	Globals::schemasJson["panoramaPanels"] = GetPanelsJson(modules);
	spdlog::info("Wrote {} panel types from {} modules to panorama", count, modules.size());
	return true;
}

} // namespace Dumpers::Panorama
