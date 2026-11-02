//       _________ __                 __
//      /   _____//  |_____________ _/  |______     ____  __ __  ______
//      \_____  \\   __\_  __ \__  \\   __\__  \   / ___\|  |  \/  ___/
//      /        \|  |  |  | \// __ \|  |  / __ \_/ /_/  >  |  /\___ |
//     /_______  /|__|  |__|  (____  /__| (____  /\___  /|____//____  >
//             \/                  \/          \//_____/            \/
//  ______________________                           ______________________
//                        T H E   W A R   B E G I N S
//         Stratagus - A free fantasy real time strategy game engine
//
/**@name script_ai.cpp - The AI ccl functions. */
//
//      (c) Copyright 2000-2015 by Lutz Sammer, Ludovic Pollet,
//      Jimmy Salmon and Andrettin
//
//      This program is free software; you can redistribute it and/or modify
//      it under the terms of the GNU General Public License as published by
//      the Free Software Foundation; only version 2 of the License.
//
//      This program is distributed in the hope that it will be useful,
//      but WITHOUT ANY WARRANTY; without even the implied warranty of
//      MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//      GNU General Public License for more details.
//
//      You should have received a copy of the GNU General Public License
//      along with this program; if not, write to the Free Software
//      Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA
//      02111-1307, USA.
//

//@{

/*----------------------------------------------------------------------------
--  Includes
----------------------------------------------------------------------------*/
#include "ai.h"
#include "ai_local.h"
#include "commands.h"
#include "depend.h"
#include "interface.h"
#include "map.h"
#include "net_lowlevel.h"
#include "network.h"
#include "pathfinder.h"
#include "player.h"
#include "script.h"
#include "spells.h"
#include "stratagus.h"
#include "unit.h"
#include "unit_manager.h"
#include "unittype.h"
#include "upgrade.h"
#include "upgrade_structs.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef USE_WINSOCK
# include <ws2tcpip.h>
#endif

/**
**  Insert new unit-type element.
**
**  @param table  Table with elements.
**  @param n      Index to insert new into table
**  @param base   Base type to insert into table.
*/
static void
AiHelperInsert(std::vector<std::vector<CUnitType *>> &table, unsigned int n, CUnitType &base)
{
	if (n >= table.size()) {
		table.resize(n + 1);
	}
	// Look if already known
	std::vector<CUnitType *>::const_iterator it = ranges::find(table[n], &base);
	if (it != table[n].end()) {
		return;
	}
	table[n].push_back(&base);
}

/**
**  Transform list of unit separated with coma to a true list.
*/
static std::vector<CUnitType *> getUnitTypeFromString(std::string_view list)
{
	std::vector<CUnitType *> res;

	if (list == "*") {
		return getUnitTypes();
	}
	size_t begin = 1;
	size_t end = list.find(",", begin);
	while (end != std::string::npos) {
		std::string_view unitName = list.substr(begin, end - begin);
		begin = end + 1;
		end = list.find(",", begin);
		if (starts_with(unitName, "unit-")) {
			res.push_back(&UnitTypeByIdent(unitName));
		}
	}
	return res;
}

/**
**  Get list of unittype which can be repaired.
*/
static std::vector<CUnitType *> getReparableUnits()
{
	std::vector<CUnitType *> res;

	for (CUnitType *type : getUnitTypes()) {
		if (type->RepairHP > 0) {
			res.push_back(type);
		}
	}
	return res;
}

/**
**  Get sorted list of unittype with Supply not null.
**
**  @note Better (supply / cost) first.
*/
static std::vector<CUnitType *> getSupplyUnits()
{
	std::vector<CUnitType *> res;
	std::vector<CUnitType *> sorted_res;

	for (CUnitType *type : getUnitTypes()) {
		if (type->DefaultStat.Variables[SUPPLY_INDEX].Value
		    > 0) { //supply units are identified as being those with a default stat supply of 1 or more; so if a unit has a supply default stat of 0, but through an upgrade ends up having 1 or more supply, it won't be included here
			res.push_back(type);
		}
	}
	// Now, sort them, best first.
	while (!res.empty()) {
		float bestscore = 0;
		CUnitType *besttype = nullptr;

		for (CUnitType *type : res) {
			unsigned int cost = 0;

			for (unsigned j = 0; j < MaxCosts; ++j) {
				cost +=
					type->DefaultStat.Costs
						[j]; //this cannot be MapDefaultStat because this function is called when the AiHelper is defined, rather than when a game is started
			}
			const float score = ((float) type->DefaultStat.Variables[SUPPLY_INDEX].Value) / cost;
			if (score > bestscore) {
				bestscore = score;
				besttype = type;
			}
		}
		sorted_res.push_back(besttype);
		auto it = ranges::find(res, besttype);
		if (it != res.end()) {
			res.erase(it);
		}
	}
	return sorted_res;
}

/**
**  Get sorted list of unittype with CanHarvest not null.
**
**  @note Better (MaxOnBoard / cost) first.
*/
static std::vector<CUnitType *> getRefineryUnits()
{
	std::vector<CUnitType *> res;

	for (CUnitType *type : getUnitTypes()) {
		if (type->GivesResource > 0 && type->BoolFlag[CANHARVEST_INDEX].value) {
			res.push_back(type);
		}
	}
#if 0
	std::vector<CUnitType *> sorted_res;
	// Now, sort them, best first.
	while (!res.empty()) {
		float bestscore;
		CUnitType *besttype;

		bestscore = 0;
		for (CUnitType *type : res) {
			float score;
			unsigned int cost = 0;

			for (unsigned j = 0; j < MaxCosts; ++j) {
				cost += type->_Costs[j];
			}
			score = ((float) type->MaxOnBoard) / cost;
			if (score > bestscore) {
				bestscore = score;
				besttype = type;
			}
		}
		sorted_res.push_back(besttype);
		auto it = ranges::find(res, besttype);
		if (it != res.end()) {
			res.erase(it);
		}
	}
	return sorted_res;
#else
	return res;
#endif
}

/**
**  Init AiHelper.
**
**  @param aiHelper  variable to initialise.
**
**  @todo missing Equiv initialisation.
*/
static void InitAiHelper(AiHelper &aiHelper)
{
	std::vector<CUnitType *> reparableUnits = getReparableUnits();
	std::vector<CUnitType *> supplyUnits = getSupplyUnits();
	std::vector<CUnitType *> mineUnits = getRefineryUnits();

	for (CUnitType *type : supplyUnits) {
		AiHelperInsert(aiHelper.UnitLimit(), 0, *type);
	}

	for (int i = 1; i < MaxCosts; ++i) {
		for (CUnitType *type : mineUnits) {
			if (type->GivesResource == i) {
				/* HACK : we can't mine TIME then use 0 as 1 */
				AiHelperInsert(aiHelper.Refinery(), i - 1, *type);
			}
		}
		for (CUnitType *type : getUnitTypes()) {
			if (type->CanStore[i] > 0) {
				/* HACK : we can't store TIME then use 0 as 1 */
				AiHelperInsert(aiHelper.Depots(), i - 1, *type);
			}
		}
	}

	for (const auto &button : UnitButtonTable) {
		const std::vector<CUnitType *> &unitmask = getUnitTypeFromString(button->UnitMask);

		switch (button->Action) {
			case ButtonCmd::Repair:
				for (CUnitType *type : unitmask) {
					for (CUnitType *reparableUnit : reparableUnits) {
						AiHelperInsert(aiHelper.Repair(), reparableUnit->Slot, *type);
					}
				}
				break;
			case ButtonCmd::Build:
			{
				CUnitType &buildingType = UnitTypeByIdent(button->ValueStr);

				for (CUnitType *type : unitmask) {
					AiHelperInsert(aiHelper.Build(), buildingType.Slot, *type);
				}
				break;
			}
			case ButtonCmd::Train:
			{
				CUnitType &trainingType = UnitTypeByIdent(button->ValueStr);

				for (CUnitType *type : unitmask) {
					AiHelperInsert(aiHelper.Train(), trainingType.Slot, *type);
				}
				break;
			}
			case ButtonCmd::UpgradeTo:
			{
				CUnitType &upgradeToType = UnitTypeByIdent(button->ValueStr);

				for (CUnitType *type : unitmask) {
					AiHelperInsert(aiHelper.Upgrade(), upgradeToType.Slot, *type);
				}
				break;
			}
			case ButtonCmd::Research:
			{
				int researchId = UpgradeIdByIdent(button->ValueStr);

				if (button->Allowed == ButtonCheckSingleResearch) {
					for (CUnitType *type : unitmask) {
						AiHelperInsert(aiHelper.SingleResearch(), researchId, *type);
					}
				} else {
					for (CUnitType *type : unitmask) {
						AiHelperInsert(aiHelper.Research(), researchId, *type);
					}
				}
				break;
			}
			default: break;
		}
	}
}

/**
**  Define helper for AI.
**
**  @param l  Lua state.
**
**  @todo  FIXME: the first unit could be a list see ../doc/ccl/ai.html
*/
static int CclDefineAiHelper(lua_State *l)
{
	InitAiHelper(AiHelpers);

	const int args = lua_gettop(l);
	for (int j = 0; j < args; ++j) {
		if (!lua_istable(l, j + 1)) {
			LuaError(l, "incorrect argument");
		}
		const int subargs = lua_rawlen(l, j + 1);
		const std::string_view value = LuaToString(l, j + 1, 1);
		if (value == "build" || value == "train" || value == "upgrade" || value == "research"
		    || value == "unit-limit" || value == "repair") {
			LuaDebugPrint(l,
			              "DefineAiHelper: Relation is computed from buttons, "
			              "you may remove safely the block beginning with '\"%s\"'\n",
			              value.data());
			continue;
		} else if (value == "unit-equiv") {
		} else {
			LuaError(l, "unknown tag: %s", value.data());
		}
		// Get the base unit type, which could handle the action.
		const std::string_view baseTypeName = LuaToString(l, j + 1, 2);
		const CUnitType &base = UnitTypeByIdent(baseTypeName);

		// Get the unit types, which could be produced
		for (int k = 2; k < subargs; ++k) {
			const std::string_view equivTypeName = LuaToString(l, j + 1, k + 1);
			CUnitType &type = UnitTypeByIdent(equivTypeName);

			AiHelperInsert(AiHelpers.Equiv(), base.Slot, type);
			AiNewUnitTypeEquiv(base, type);
		}
	}
	return 0;
}

static CAiType *GetAiTypesByName(const std::string_view name)
{
	for (auto &ait : AiTypes) {
		if (ait->Name == name) {
			return ait.get();
		}
	}
	return nullptr;
}

/**
** <b>Description</b>
**
**  Define an AI engine. Every game should define at least two AIs: one called 'ai-passive' and
**  one called 'ai-active'. These two are the default AI names used by the games. 'ai-passive'
**  is used almost everywhere when no other AI is selected by a map, and 'ai-active' is the default
**  AI used when adding AI players to a multiplayer game when no other AI is selected by the map.
**
** Example:
**
** <div class="example"><code>-- Those instructions will be executed forever
**		local simple_ai_loop = {
**			-- Sleep for 5 in game minutes
**			function() return AiSleep(9000) end,
**			-- Repeat the functions from start.
**			function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**		}
**
**		-- The initial instructions the A.I has to execute
**		local simple_ai = {
**			function() return AiSleep(1800) end, -- Sleep for 1 in game minute
**			function() return AiNeed("unit-town-hall") end, -- One Town Hall is needed
**			function() return AiWait("unit-town-hall") end, -- Wait until the Town Hall is completed
**			function() return AiSet("unit-peasant", 4) end, -- Make 4 peasants
**			-- Basic buildings
**			function() return AiSet("unit-farm", 4) end, -- Make 4 farms
**			function() return AiWait("unit-farm") end, -- Wait until all 4 farms are build.
**			function() return AiNeed("unit-human-barracks") end, -- Need a Barracks
**			function() return AiWait("unit-human-barracks") end, -- Wait until the Barracks has been built
**			-- Defense force for the base
**			function() return AiForce(1, {"unit-footman", 3}) end, -- Make a force of 3 footmen
**			function() return AiWaitForce(1) end, -- Wait until the 3 footmen are trained
**			function() return AiForceRole(1,"defend") end, -- Make this force as a defense force
**			-- Execute the instructions in simple_ai_loop
**			function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**		}
**
**		-- function that calls the instructions in simple_ai inside DefineAi
**		function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**		-- Make an A.I for the human race that calls the function custom_ai
**		<strong>DefineAi</strong>("ai-name","human","ai-class",custom_ai)</code></div>
*/
static int CclDefineAi(lua_State *l)
{
	const int args = lua_gettop(l);
	if (args != 4 && args != 5) {
		LuaError(l, "DefineAi expects 4 or 5 arguments");
	}
	if (!lua_isfunction(l, 4)) {
		LuaError(l, "DefineAi 4th argument must be a function");
	}
	unsigned long scriptInterval = 30;
	if (args == 5) {
		if (!lua_isnumber(l, 5)) {
			LuaError(l, "DefineAi 5th argument script interval must be a positive integer");
		}
		const lua_Number value = lua_tonumber(l, 5);
		if (!std::isfinite(value) || std::trunc(value) != value || value <= 0
		    || value > CYCLES_PER_SECOND) {
			LuaError(l,
			         "DefineAi 5th argument script interval must be between 1 and %d cycles",
			         CYCLES_PER_SECOND);
		}
		scriptInterval = static_cast<unsigned long>(value);
	}

	// AI Name
	const std::string_view aiName = LuaToString(l, 1);

#ifdef DEBUG
	if (GetAiTypesByName(aiName)) {
		LuaDebugPrint(l, "Warning two or more AI's with the same name '%s'\n", aiName.data());
	}
#endif
	AiTypes.insert(AiTypes.begin(), std::make_unique<CAiType>());
	CAiType *aitype = AiTypes.front().get();
	aitype->ScriptInterval = scriptInterval;
	aitype->Name = aiName;

	// AI Race
	const std::string_view value = LuaToString(l, 2);
	if (!value.empty() && value[0] != '*') {
		aitype->Race = value;
	} else {
		aitype->Race.clear();
	}

	// AI Class
	aitype->Class = LuaToString(l, 3);

	// AI Script
	lua_getglobal(l, "_ai_scripts_");
	if (lua_isnil(l, -1)) {
		lua_pop(l, 1);
		lua_newtable(l);
		lua_setglobal(l, "_ai_scripts_");
		lua_getglobal(l, "_ai_scripts_");
	}
	aitype->Script = aitype->Name + aitype->Race + aitype->Class;
	lua_pushstring(l, aitype->Script.c_str());
	lua_pushvalue(l, 4);
	lua_rawset(l, -3);
	lua_pop(l, 1);

	return 0;
}

/*----------------------------------------------------------------------------
--  AI script functions
----------------------------------------------------------------------------*/

/**
**  Append unit-type to request table.
**
**  @param type   Unit-type to be appended.
**  @param count  How many unit-types to build.
*/
static void InsertUnitTypeRequests(CUnitType *type, int count)
{
	AiRequestType ait;

	ait.Type = type;
	ait.Count = count;

	AiPlayer->UnitTypeRequests.push_back(ait);
}

/**
**  Find unit-type in request table.
**
**  @param type  Unit-type to be found.
*/
static AiRequestType *FindInUnitTypeRequests(const CUnitType *type)
{
	const auto it = ranges::find(AiPlayer->UnitTypeRequests, type, &AiRequestType::Type);
	return it != AiPlayer->UnitTypeRequests.end() ? &*it : nullptr;
}

/**
**  Append unit-type to request table.
**
**  @param type  Unit-type to be appended.
*/
static void InsertUpgradeToRequests(CUnitType *type)
{
	AiPlayer->UpgradeToRequests.push_back(type);
}

/**
**  Append unit-type to request table.
**
**  @param upgrade  Upgrade to be appended.
*/
static void InsertResearchRequests(CUpgrade *upgrade)
{
	AiPlayer->ResearchRequests.push_back(upgrade);
}

//----------------------------------------------------------------------------

/**
**  Get the race of the current AI player.
**
**  @param l  Lua state.
*/
static int CclAiGetRace(lua_State *l)
{
	LuaCheckArgs(l, 0);
	lua_pushstring(l, PlayerRaces.Name[AiPlayer->Player->Race].c_str());
	return 1;
}

/**
** <b>Description</b>
**
**  Get the number of cycles to sleep.
**
**  @param l  Lua state
**
**  @return   Number of return values
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**			-- Sleep for 5 in game minutes
**			function() return AiSleep(9000) end,
**			-- Repeat the instructions forever.
**			function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**		}
**
**		local simple_ai = {
**			-- Get the number of cycles to sleep.
**			function() return AiSleep(<strong>AiGetSleepCycles()</strong>) end,
**			-- Execute the instructions in simple_ai_loop
**			function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**		}
**
**		function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**		DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiGetSleepCycles(lua_State *l)
{
	LuaCheckArgs(l, 0);
	lua_pushnumber(l, AiSleepCycles);
	return 1;
}

//----------------------------------------------------------------------------

/**
**  Set debugging flag of AI script
**
**  @param l  Lua state
**
**  @return   Number of return values
*/
static int CclAiDebug(lua_State *l)
{
	LuaCheckArgs(l, 1);
	AiPlayer->ScriptDebug = LuaToBoolean(l, 1);
	return 0;
}

/**
**  Activate AI debugging for the given player(s)
**  Player can be a number for a specific player
**    "self" for current human player (ai me)
**    "none" to disable
**
**  @param l  Lua State
**
**  @return   Number of return values
*/
static int CclAiDebugPlayer(lua_State *l)
{
	const int args = lua_gettop(l);
	for (int j = 0; j < args; ++j) {
		std::string_view item;

		if (lua_isstring(l, j + 1)) {
			item = LuaToString(l, j + 1);
		}
		if (item == "none") {
			for (int i = 0; i != NumPlayers; ++i) {
				if (!Players[i].AiEnabled || !Players[i].Ai) {
					continue;
				}
				Players[i].Ai->ScriptDebug = false;
			}
		} else {
			int playerid;
			if (item == "self") {
				if (!ThisPlayer) {
					continue;
				}
				playerid = ThisPlayer->Index;
			} else {
				playerid = LuaToNumber(l, j + 1);
			}

			if (!Players[playerid].AiEnabled || !Players[playerid].Ai) {
				continue;
			}
			Players[playerid].Ai->ScriptDebug = true;
		}
	}
	return 0;
}

/**
** <b>Description</b>
**
**  Need a unit.
**
**  @param l  Lua state.
**
**  @return   Number of return values
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**			-- Sleep for 5 in game minutes
**			function() return AiSleep(9000) end,
**			-- Repeat the instructions forever.
**			function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**		}
**
**		local simple_ai = {
**			function() return AiSleep(AiGetSleepCycles()) end,
**			-- Tell to the A.I that it needs a Town Hall.
**			function() return <strong>AiNeed</strong>("unit-town-hall") end,
**			-- Execute the instructions in simple_ai_loop
**			function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**		}
**
**		function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**		DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiNeed(lua_State *l)
{
	LuaCheckArgs(l, 1);
	InsertUnitTypeRequests(CclGetUnitType(l), 1);

	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Set the number of units.
**
**  @param l  Lua state
**
**  @return   Number of return values
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		-- Sleep for 5 in game minutes
**		function() return AiSleep(9000) end,
**		-- Repeat the instructions forever.
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		-- Tell to the A.I that it needs a Town Hall.
**		function() return AiNeed("unit-town-hall") end,
**		-- Wait until the town-hall has been built.
**		function() return AiWait("unit-town-hall") end,
**		-- Tell to the A.I that it needs 4 peasants
**		function() return <strong>AiSet</strong>("unit-peasant",4) end,
**		-- Execute the instructions in simple_ai_loop
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiSet(lua_State *l)
{
	LuaCheckArgs(l, 2);
	lua_pushvalue(l, 1);
	CUnitType *type = CclGetUnitType(l);
	lua_pop(l, 1);

	AiRequestType *autt = FindInUnitTypeRequests(type);
	if (autt) {
		autt->Count = LuaToNumber(l, 2);
		// FIXME: 0 should remove it.
	} else {
		InsertUnitTypeRequests(type, LuaToNumber(l, 2));
	}
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Wait for a unit.
**
**  @param l  Lua State.
**
**  @return   Number of return values
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		-- Sleep for 5 in game minutes
**		function() return AiSleep(9000) end,
**		-- Repeat the instructions forever.
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		-- Tell to the A.I that it needs a Town Hall.
**		function() return AiNeed("unit-town-hall") end,
**		-- Wait until the Town Hall has been built.
**		function() return <strong>AiWait</strong>("unit-town-hall") end,
**		-- Execute the instructions in simple_ai_loop
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiWait(lua_State *l)
{
	LuaCheckArgs(l, 1);
	const CUnitType *type = CclGetUnitType(l);
	const int *unit_types_count = AiPlayer->Player->UnitTypesAiActiveCount;
	const AiRequestType *autt = FindInUnitTypeRequests(type);
	if (!autt) {
		// Look if we have this unit-type.
		if (unit_types_count[type->Slot]) {
			lua_pushboolean(l, 0);
			return 1;
		}

		// Look if we have equivalent unit-types.
		if (type->Slot < (int) AiHelpers.Equiv().size()) {
			for (size_t j = 0; j < AiHelpers.Equiv()[type->Slot].size(); ++j) {
				if (unit_types_count[AiHelpers.Equiv()[type->Slot][j]->Slot]) {
					lua_pushboolean(l, 0);
					return 1;
				}
			}
		}
		// Look if we have an upgrade-to request.
		if (ranges::contains(AiPlayer->UpgradeToRequests, type)) {
			lua_pushboolean(l, 1);
			return 1;
		}
		LuaDebugPrint(l, "Broken? waiting on %s which wasn't requested.\n", type->Ident.c_str());
		lua_pushboolean(l, 0);
		return 1;
	}
	//
	// Add equivalent units
	//
	unsigned int n = unit_types_count[type->Slot];
	if (type->Slot < (int) AiHelpers.Equiv().size()) {
		for (size_t j = 0; j < AiHelpers.Equiv()[type->Slot].size(); ++j) {
			n += unit_types_count[AiHelpers.Equiv()[type->Slot][j]->Slot];
		}
	}
	// units available?
	if (n >= autt->Count) {
		lua_pushboolean(l, 0);
		return 1;
	}
	lua_pushboolean(l, 1);
	return 1;
}

/**
**  Get number of active build requests for a unit type.
**
**  @param l  Lua State.
**
**  @return   Number of return values
*/
static int CclAiPendingBuildCount(lua_State *l)
{
	LuaCheckArgs(l, 1);
	const CUnitType *type = CclGetUnitType(l);

	// The assumption of this function is that UnitTypeBuilt will be always be
	// fairly small so we iterate each time instead of doing any caching
	for (auto b : AiPlayer->UnitTypeBuilt) {
		if (b.Type == type) {
			lua_pushinteger(l, b.Want);
			return 1;
		}
	}
	lua_pushinteger(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Define a force, a groups of units.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		-- Sleep for 5 in game minutes
**		function() return AiSleep(9000) end,
**		-- Repeat the instructions forever.
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		-- Tell to the A.I that it needs a Town Hall.
**		function() return AiNeed("unit-town-hall") end,
**		-- Wait until the Town Hall has been built.
**		function() return AiWait("unit-town-hall") end,
**		-- Tell to the A.I that it needs 4 peasants
**		function() return AiSet("unit-peasant",4) end,
**		-- Tell to the A.I that it needs a Barracks.
**		function() return AiNeed("unit-human-barracks") end,
**		-- Tell to the A.I that it needs a Lumbermill.
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		-- Wait until the Barracks has been built.
**		function() return AiWait("unit-human-barracks") end,
**		-- Wait until the Lumbermill has been built.
**		function() return AiWait("unit-elven-lumber-mill") end,
**		-- Specify the force number 1 made only of 3 footmen
**		function() return <strong>AiForce</strong>(1,{"unit-footman", 3}) end,
**		-- Specify the force number 2 made only of 2 archers
**		function() return <strong>AiForce</strong>(2,{"unit-archer", 2}) end,
**		-- Specify the force number 3 made of 2 footmen and 1 archer
**		function() return <strong>AiForce</strong>(3,{"unit-footman", 2, "unit-archer", 1}) end,
**		-- Wait for all three forces
**		function() return AiWaitForce(1) end,
**		function() return AiWaitForce(2) end,
**		function() return AiWaitForce(3) end,
**		-- Execute the instructions in simple_ai_loop
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiForce(lua_State *l)
{
	bool resetForce = false;
	const int arg = lua_gettop(l);
	Assert(0 < arg && arg <= 3);
	if (!lua_istable(l, 2)) {
		LuaError(l, "incorrect argument");
	}
	if (arg == 3) {
		resetForce = LuaToBoolean(l, 3);
	}
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		LuaError(l, "Force out of range: %d", force);
	}
	AiForce &aiforce = AiPlayer->Force[AiPlayer->Force.getScriptForce(force)];
	if (resetForce) {
		aiforce.Reset(true);
	}
	AiForceRole role = aiforce.Role;
	aiforce.State = AiForceAttackingState::Waiting;
	aiforce.Role = role;

	int args = lua_rawlen(l, 2);
	for (int j = 0; j < args; ++j) {
		lua_rawgeti(l, 2, j + 1);
		CUnitType *type = CclGetUnitType(l);
		lua_pop(l, 1);
		++j;
		int count = LuaToNumber(l, 2, j + 1);

		if (!type) { // bulletproof
			continue;
		}

		// Use the equivalent unittype.
		type = getUnitTypes()[UnitTypeEquivs[type->Slot]];

		if (resetForce) {
			// Append it.
			AiUnitType newaiut;
			newaiut.Want = count;
			newaiut.Type = type;
			aiforce.UnitTypes.push_back(newaiut);
		} else {
			// Look if already in force.
			size_t i;
			for (i = 0; i < aiforce.UnitTypes.size(); ++i) {
				AiUnitType *aiut = &aiforce.UnitTypes[i];
				if (aiut->Type->Slot == type->Slot) { // found
					if (count) {
						aiut->Want = count;
					} else {
						aiforce.UnitTypes.erase(aiforce.UnitTypes.begin() + i);
					}
					break;
				}
			}
			// New type append it.
			if (i == aiforce.UnitTypes.size()) {
				AiUnitType newaiut;
				newaiut.Want = count;
				newaiut.Type = type;
				aiforce.UnitTypes.push_back(newaiut);
			}
		}
	}
	AiAssignFreeUnitsToForce(force);
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Define the role of a force.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		-- Force 1 has the role of attacker
**		function() return <strong>AiForceRole</strong>(1,"<u>attack</u>") end,
**		-- Force 2 has the role of defender
**		function() return <strong>AiForceRole</strong>(2,"<u>defend</u>") end,
**		function() return AiForce(1,{"unit-footman", 3}) end,
**		function() return AiForce(2,{"unit-archer", 2}) end,
**		function() return AiWaitForce(1) end,
**		function() return AiWaitForce(2) end,
**		-- Execute the instructions in simple_ai_loop
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiForceRole(lua_State *l)
{
	LuaCheckArgs(l, 2);
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		LuaError(l, "Force %i out of range", force);
	}

	AiForce &aiforce = AiPlayer->Force[AiPlayer->Force.getScriptForce(force)];

	const std::string_view roleString = LuaToString(l, 2);
	if (auto role = AiForceRoleFromString(roleString)) {
		aiforce.Role = *role;
	} else {
		LuaError(l, "Unknown force role '%s'", roleString.data());
	}
	lua_pushboolean(l, 0);
	return 1;
}

/**
**  Release force.
**
**  @param l  Lua state.
*/
static int CclAiReleaseForce(lua_State *l)
{
	LuaCheckArgs(l, 1);
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		LuaError(l, "Force out of range: %d", force);
	}
	for (int i = AI_MAX_FORCE_INTERNAL; i < AI_MAX_FORCES; ++i) {
		if (AiPlayer->Force[i].FormerForce == force) {
			for (CUnit *aiunit : AiPlayer->Force[i].Units) {
				aiunit->GroupId = 0;
			}
			AiPlayer->Force[i].Units.clear();
			AiPlayer->Force[i].Reset(false);
		}
	}

	lua_pushboolean(l, 0);
	return 1;
}

/**
**  Check if a force ready.
**
**  @param l  Lua state.
*/
static int CclAiCheckForce(lua_State *l)
{
	LuaCheckArgs(l, 1);
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		lua_pushfstring(l, "Force out of range: %d", force);
	}
	if (AiPlayer->Force[AiPlayer->Force.getScriptForce(force)].Completed) {
		lua_pushboolean(l, 1);
		return 1;
	}
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Wait for a force ready.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiForce(1,{"unit-footman", 3}) end,
**		-- Wait until force 1 is completed
**		function() return <strong>AiWaitForce</strong>(1) end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiWaitForce(lua_State *l)
{
	LuaCheckArgs(l, 1);
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		lua_pushfstring(l, "Force out of range: %d", force);
	}
	if (AiPlayer->Force[AiPlayer->Force.getScriptForce(force)].Completed) {
		lua_pushboolean(l, 0);
		return 1;
	}
#if 0
	// Debugging
	AiRemoveDeadUnitInForces();
	Assert(!AiPlayer->Force.getScriptForce(f).Completed);
#endif
	lua_pushboolean(l, 1);
	return 1;
}

/**
** <b>Description</b>
**
**  Attack with one single force.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiForce(1,{"unit-footman", 3}) end,
**		function() return AiWaitForce(1) end,
**		-- Attack with Force 1
**		function() return <strong>AiAttackWithForce</strong>(<u>1</u>) end,
**
**		function() return AiForce(2,{"unit-footman",5}) end,
**		function() return AiWaitForce(2) end,
**		-- Attack with Force 2
**		function() return <strong>AiAttackWithForce</strong>(<u>2</u>) end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiAttackWithForce(lua_State *l)
{
	LuaCheckArgs(l, 1);
	int force = LuaToNumber(l, 1);
	if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
		LuaError(l, "Force out of range: %d", force);
	}
	AiAttackWithForce(force);
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Wait for a forces ready.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		function() return AiWait("unit-elven-lumber-mill") end,
**		function() return AiForce(1,{"unit-footman", 2}) end,
**		function() return AiForce(2,{"unit-archer",1}) end,
**		function() return AiForce(3,{"unit-archer",1,"unit-footman",3}) end,
**		-- Wait all three forces to be ready
**		function() return <strong>AiWaitForces</strong>({1,2,3}) end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiWaitForces(lua_State *l)
{
	LuaCheckArgs(l, 1);
	if (!lua_istable(l, 1)) {
		LuaError(l, "incorrect argument");
	}
	const int args = lua_rawlen(l, 1);
	for (int i = 0; i < args; ++i) {
		const int force = LuaToNumber(l, 1, i + 1);

		if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
			lua_pushfstring(l, "Force out of range: %d", force);
		}
		if (!AiPlayer->Force[AiPlayer->Force.getScriptForce(force)].Completed) {
			lua_pushboolean(l, 1);
			return 1;
		}
	}
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Attack with forces.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		function() return AiWait("unit-elven-lumber-mill") end,
**		function() return AiForce(1,{"unit-footman", 2}) end,
**		function() return AiForce(2,{"unit-archer",1}) end,
**		function() return AiForce(3,{"unit-archer",1,"unit-footman",3}) end,
**		-- Wait all three forces to be ready
**		function() return AiWaitForces({1,2,3}) end,
**		-- Attack with all three forces
**		function() return <strong>AiAttackWithForces</strong>({1,2,3}) end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiAttackWithForces(lua_State *l)
{
	int Forces[AI_MAX_FORCE_INTERNAL + 1];

	LuaCheckArgs(l, 1);
	if (!lua_istable(l, 1)) {
		LuaError(l, "incorrect argument");
	}
	int args = lua_rawlen(l, 1);
	for (int i = 0; i < args; ++i) {
		const int force = LuaToNumber(l, 1, i + 1);

		if (force < 0 || force >= AI_MAX_FORCE_INTERNAL) {
			lua_pushfstring(l, "Force out of range: %d", force);
		}
		Forces[i] = AiPlayer->Force.getScriptForce(force);
	}
	Forces[args] = -1;
	AiAttackWithForces(Forces);
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Sleep for n cycles.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**			-- Sleep for 5 in game minutes
**			function() return <strong>AiSleep</strong>(9000) end,
**			function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**		}
**
**		local simple_ai = {
**			-- Get the number of cycles to sleep
**			function() return <strong>AiSleep</strong>(AiGetSleepCycles()) end,
**			function() return AiNeed("unit-town-hall") end,
**			function() return AiWait("unit-town-hall") end,
**			function() return AiSet("unit-peasant",4) end,
**			-- Sleep for 1 in game minute
**			function() return <strong>AiSleep</strong>(1800) end,
**			function() return AiNeed("unit-human-blacksmith") end,
**			function() return AiWait("unit-human-blacksmith") end,
**			function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**		}
**
**		function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**		DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiSleep(lua_State *l)
{
	LuaCheckArgs(l, 1);
	int i = LuaToNumber(l, 1);
	if (AiPlayer->SleepCycles || i == 0) {
		if (AiPlayer->SleepCycles < GameCycle) {
			AiPlayer->SleepCycles = 0;
			lua_pushboolean(l, 0);
			return 1;
		}
	} else {
		AiPlayer->SleepCycles = GameCycle + i;
	}
	lua_pushboolean(l, 1);
	return 1;
}

/**
** <b>Description</b>
**
**  Research an upgrade.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		-- Get the number of cycles to sleep
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		function() return AiWait("unit-elven-lumber-mill") end,
**		function() return AiForce(1,{"unit-footman", 1, "unit-archer", 2}) end,
**		function() return AiWaitForce(1) end,
**		-- Upgrade the archers arrow.
**		function() return <strong>AiResearch</strong>("upgrade-arrow1") end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiResearch(lua_State *l)
{
	LuaCheckArgs(l, 1);
	const std::string_view str = LuaToString(l, 1);
	CUpgrade *upgrade;

	if (!str.empty()) {
		upgrade = CUpgrade::Get(str);
	} else {
		LuaError(l, "Upgrade needed");
		upgrade = nullptr;
	}
	InsertResearchRequests(upgrade);
	lua_pushboolean(l, 0);
	return 1;
}

/**
** <b>Description</b>
**
**  Upgrade an unit to an new unit-type.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiNeed("unit-human-barracks") end,
**		function() return AiWait("unit-human-barracks") end,
**		function() return AiNeed("unit-elven-lumber-mill") end,
**		function() return AiWait("unit-elven-lumber-mill") end,
**		function() return AiSleep(1800) end,
**		-- Upgrade the Town Hall to Keep
**		function() return <strong>AiUpgradeTo</strong>("unit-keep") end,
**		function() return AiWait("unit-keep") end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiUpgradeTo(lua_State *l)
{
	LuaCheckArgs(l, 1);
	CUnitType *type = CclGetUnitType(l);
	InsertUpgradeToRequests(type);

	lua_pushboolean(l, 0);
	return 1;
}

/**
**  Return the player of the running AI.
**
**  @param l  Lua state.
**
**  @return  Player number of the AI.
*/
static int CclAiPlayer(lua_State *l)
{
	LuaCheckArgs(l, 0);
	lua_pushnumber(l, AiPlayer->Player->Index);
	return 1;
}

/**
**  Set AI player resource reserve.
**
**  @param l  Lua state.
**
**  @return     Old resource vector
*/
static int CclAiSetReserve(lua_State *l)
{
	LuaCheckArgs(l, 1);
	if (!lua_istable(l, 1)) {
		LuaError(l, "incorrect argument");
	}
	lua_newtable(l);
	for (int i = 0; i < MaxCosts; ++i) {
		lua_pushnumber(l, AiPlayer->Reserve[i]);
		lua_rawseti(l, -2, i + 1);
	}
	for (int i = 0; i < MaxCosts; ++i) {
		AiPlayer->Reserve[i] = LuaToNumber(l, 1, i + 1);
	}
	return 1;
}

/**
** <b>Description</b>
**
**  Set AI player resource collect percent.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(9000) end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		-- The peasants will focus only on gathering gold
**		function() return <strong>AiSetCollect</strong>({0,100,0,0,0,0,0}) end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiWait("unit-peasant") end,
**		function() return AiSleep(1800) end,
**		-- The peasants will now focus 50% on gathering gold and 50% on gathering lumber
**		function() return <strong>AiSetCollect</strong>({0,50,50,0,0,0,0}) end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiSetCollect(lua_State *l)
{
	LuaCheckArgs(l, 1);
	if (!lua_istable(l, 1)) {
		LuaError(l, "incorrect argument");
	}
	for (int i = 0; i < MaxCosts; ++i) {
		AiPlayer->Collect[i] = LuaToNumber(l, 1, i + 1);
	}
	return 0;
}

/**
**  Set AI player build.
**
**  @param l  Lua state.
*/
static int CclAiSetBuildDepots(lua_State *l)
{
	LuaCheckArgs(l, 1);
	if (!lua_isboolean(l, 1)) {
		LuaError(l, "incorrect argument");
	}
	AiPlayer->BuildDepots = LuaToBoolean(l, 1);
	return 0;
}

/**
** <b>Description</b>
**
**  Dump some AI debug information.
**
**  @param l  Lua state.
**
** Example:
**
** <div class="example"><code>local simple_ai_loop = {
**		function() return AiSleep(3600) end,
**		-- Get the information from all the A.I players
**		function() return <strong>AiDump</strong>() end,
**		function() stratagus.gameData.AIState.loop_index[1 + AiPlayer()] = 0; return false; end,
**	}
**
**	local simple_ai = {
**		function() return AiSleep(AiGetSleepCycles()) end,
**		function() return AiNeed("unit-town-hall") end,
**		function() return AiWait("unit-town-hall") end,
**		function() return AiSet("unit-peasant",4) end,
**		function() return AiWait("unit-peasant") end,
**		function() return AiLoop(simple_ai_loop, stratagus.gameData.AIState.loop_index) end,
**	}
**
**	function custom_ai() return AiLoop(simple_ai,stratagus.gameData.AIState.index) end
**	DefineAi("example_ai","human","class_ai",custom_ai)</code></div>
*/
static int CclAiDump(lua_State *l)
{
	LuaCheckArgs(l, 0);
	for (int p = 0; p < PlayerMax - 1; ++p) {
		CPlayer &aip = Players[p];
		if (aip.AiEnabled) {
			//
			// Script
			//

			printf("------\n");
			for (int i = 0; i < MaxCosts; ++i) {
				printf("%s(%4d, %4d/%4d) ",
				       DefaultResourceNames[i].c_str(),
				       aip.Resources[i],
				       aip.StoredResources[i],
				       aip.MaxResources[i]);
			}
			printf("\n");
			printf("Player %d:", aip.Index);
#if 0
			gh_display(gh_car(AiPlayer->Script));
#endif
			//
			// Requests
			//
			printf("UnitTypeRequests(%u):\n",
			       static_cast<unsigned int>(aip.Ai->UnitTypeRequests.size()));
			for (const auto &requestType : aip.Ai->UnitTypeRequests) {
				printf("%s ", requestType.Type->Ident.c_str());
			}
			printf("\n");
			printf("UpgradeToRequests(%u):\n",
			       static_cast<unsigned int>(aip.Ai->UpgradeToRequests.size()));
			for (const auto *unittype : aip.Ai->UpgradeToRequests) {
				printf("%s ", unittype->Ident.c_str());
			}
			printf("\n");
			printf("ResearchRequests(%u):\n",
			       static_cast<unsigned int>(aip.Ai->ResearchRequests.size()));
			for (const auto *upgrade : aip.Ai->ResearchRequests) {
				printf("%s ", upgrade->Ident.c_str());
			}
			printf("\n");

			// Building queue
			printf("Building queue:\n");
			for (const AiBuildQueue &queue : aip.Ai->UnitTypeBuilt) {
				printf("%s(%d/%d) ", queue.Type->Ident.c_str(), queue.Made, queue.Want);
			}
			printf("\n");

			// PrintForce
			for (size_t i = 0; i < aip.Ai->Force.Size(); ++i) {
				printf("Force(%u%s%s):\n",
				       static_cast<unsigned int>(i),
				       aip.Ai->Force[i].Completed ? ",complete" : ",recruit",
				       aip.Ai->Force[i].Attacking ? ",attack" : "");
				for (const AiUnitType &aut : aip.Ai->Force[i].UnitTypes) {
					printf("%s(%d) ", aut.Type->Ident.c_str(), aut.Want);
				}
				printf("\n");
			}
			printf("\n");
		}
	}
	lua_pushboolean(l, 0);
	return 1;
}

/**
**  Parse AiBuildQueue building list
**
**  @param l     Lua state.
**  @param ai  PlayerAi pointer which should be filled with the data.
*/
static void CclParseBuildQueue(lua_State *l, PlayerAi &ai, int offset)
{
	if (!lua_istable(l, offset)) {
		LuaError(l, "incorrect argument");
	}

	Vec2i pos(-1, -1);

	const int args = lua_rawlen(l, offset);
	for (int k = 0; k < args; ++k) {
		const std::string_view value = LuaToString(l, offset, k + 1);
		++k;

		if (value == "onpos") {
			pos.x = LuaToNumber(l, offset, k + 1);
			++k;
			pos.y = LuaToNumber(l, offset, k + 1);
		} else {
			//ident = LuaToString(l, j + 1, k + 1);
			//++k;
			const int made = LuaToNumber(l, offset, k + 1);
			++k;
			const int want = LuaToNumber(l, offset, k + 1);

			AiBuildQueue queue;
			queue.Type = &UnitTypeByIdent(value);
			queue.Want = want;
			queue.Made = made;
			queue.Pos = pos;

			ai.UnitTypeBuilt.push_back(queue);
			pos.x = -1;
			pos.y = -1;
		}
	}
}

/**
** Define an AI player.
**
**  @param l  Lua state.
*/
static int CclDefineAiPlayer(lua_State *l)
{
	const unsigned int playerIdx = LuaToNumber(l, 0 + 1);

	Assert(playerIdx <= PlayerMax);
	LuaDebugPrint(l, "%p %d\n", (void *) Players[playerIdx].Ai.get(), Players[playerIdx].AiEnabled);
	// FIXME: lose this:
	// Assert(!Players[playerIdx].Ai && Players[playerIdx].AiEnabled);

	Players[playerIdx].Ai = std::make_unique<PlayerAi>();
	PlayerAi &ai = *Players[playerIdx].Ai;
	ai.Player = &Players[playerIdx];

	// Parse the list: (still everything could be changed!)
	const int args = lua_gettop(l);
	for (int j = 1; j < args; ++j) {
		const std::string_view value = LuaToString(l, j + 1);
		++j;

		if (value == "ai-type") {
			const std::string_view aiName = LuaToString(l, j + 1);
			CAiType *ait = GetAiTypesByName(aiName);
			if (ait == nullptr) {
				LuaError(l, "ai-type not found: %s", aiName.data());
			}
			ai.AiType = ait;
			ai.Script = ait->Script;
			ai.ScriptInterval = ait->ScriptInterval;
		} else if (value == "script") {
			ai.Script = LuaToString(l, j + 1);
		} else if (value == "script-debug") {
			ai.ScriptDebug = LuaToBoolean(l, j + 1);
		} else if (value == "sleep-cycles") {
			ai.SleepCycles = LuaToNumber(l, j + 1);
		} else if (value == "force") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			[[maybe_unused]] const int cclforceIdx = LuaToNumber(l, j + 1, 1);
			const int forceIdx = ai.Force.FindFreeForce(AiForceRole::Default);

			for (int k = 1; k < subargs; ++k) {
				std::string_view value = LuaToString(l, j + 1, k + 1);
				++k;
				if (value == "complete") {
					ai.Force[forceIdx].Completed = true;
					--k;
				} else if (value == "recruit") {
					ai.Force[forceIdx].Completed = false;
					--k;
				} else if (value == "attack") {
					ai.Force[forceIdx].Attacking = true;
					--k;
				} else if (value == "defend") {
					ai.Force[forceIdx].Defending = true;
					--k;
				} else if (value == "role") {
					value = LuaToString(l, j + 1, k + 1);
					if (auto role = AiForceRoleFromString(value)) {
						ai.Force[forceIdx].Role = *role;
					} else {
						LuaError(l, "Unsupported force tag: %s", value.data());
					}
				} else if (value == "types") {
					lua_rawgeti(l, j + 1, k + 1);
					if (!lua_istable(l, -1)) {
						LuaError(l, "incorrect argument");
					}
					const int subsubargs = lua_rawlen(l, -1);
					for (int subk = 0; subk < subsubargs; ++subk) {
						const int num = LuaToNumber(l, -1, subk + 1);
						++subk;
						const std::string_view ident = LuaToString(l, -1, subk + 1);
						AiUnitType queue;

						queue.Want = num;
						queue.Type = &UnitTypeByIdent(ident);
						ai.Force[forceIdx].UnitTypes.push_back(queue);
					}
					lua_pop(l, 1);
				} else if (value == "units") {
					lua_rawgeti(l, j + 1, k + 1);
					if (!lua_istable(l, -1)) {
						LuaError(l, "incorrect argument");
					}
					const int subsubargs = lua_rawlen(l, -1);
					for (int subk = 0; subk < subsubargs; ++subk) {
						const int num = LuaToNumber(l, -1, subk + 1);
						++subk;
#if 0
						[[maybe_unused]]const std::string_view ident = LuaToString(l, -1, subk + 1);
#endif
						ai.Force[forceIdx].Units.emplace_back(&UnitManager->GetSlotUnit(num));
					}
					lua_pop(l, 1);
				} else if (value == "state") {
					ai.Force[forceIdx].State = AiForceAttackingState(LuaToNumber(l, j + 1, k + 1));
				} else if (value == "goalx") {
					ai.Force[forceIdx].GoalPos.x = LuaToNumber(l, j + 1, k + 1);
				} else if (value == "goaly") {
					ai.Force[forceIdx].GoalPos.y = LuaToNumber(l, j + 1, k + 1);
				} else if (value == "must-transport") {
					// Keep for backward compatibility
				} else {
					LuaError(l, "Unsupported tag: %s", value.data());
				}
			}
		} else if (value == "reserve") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view type = LuaToString(l, j + 1, k + 1);
				++k;
				int num = LuaToNumber(l, j + 1, k + 1);
				const int resId = GetResourceIdByName(l, type);
				ai.Reserve[resId] = num;
			}
		} else if (value == "used") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view type = LuaToString(l, j + 1, k + 1);
				++k;
				const int num = LuaToNumber(l, j + 1, k + 1);
				const int resId = GetResourceIdByName(l, type);
				ai.Used[resId] = num;
			}
		} else if (value == "needed") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view type = LuaToString(l, j + 1, k + 1);
				++k;
				const int num = LuaToNumber(l, j + 1, k + 1);
				const int resId = GetResourceIdByName(l, type);
				ai.Needed[resId] = num;
			}
		} else if (value == "collect") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view type = LuaToString(l, j + 1, k + 1);
				++k;
				const int num = LuaToNumber(l, j + 1, k + 1);
				const int resId = GetResourceIdByName(l, type);
				ai.Collect[resId] = num;
			}
		} else if (value == "need-mask") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view type = LuaToString(l, j + 1, k + 1);
				const int resId = GetResourceIdByName(l, type);
				ai.NeededMask |= (1 << resId);
			}
		} else if (value == "need-supply") {
			ai.NeedSupply = true;
			--j;
		} else if (value == "exploration") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				Vec2i pos;

				lua_rawgeti(l, j + 1, k + 1);
				if (!lua_istable(l, -1) || lua_rawlen(l, -1) != 3) {
					LuaError(l, "incorrect argument");
				}
				pos.x = LuaToNumber(l, -1, 1);
				pos.y = LuaToNumber(l, -1, 2);
				const int mask = LuaToNumber(l, -1, 3);
				lua_pop(l, 1);
				AiExplorationRequest queue(pos, mask);
				ai.FirstExplorationRequest.push_back(queue);
			}
		} else if (value == "last-exploration-cycle") {
			ai.LastExplorationGameCycle = LuaToNumber(l, j + 1);
		} else if (value == "last-can-not-move-cycle") {
			ai.LastCanNotMoveGameCycle = LuaToNumber(l, j + 1);
		} else if (value == "unit-type") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			int i = 0;
			if (subargs) {
				ai.UnitTypeRequests.resize(subargs / 2);
			}
			for (int k = 0; k < subargs; ++k) {
				const std::string_view ident = LuaToString(l, j + 1, k + 1);
				++k;
				const int count = LuaToNumber(l, j + 1, k + 1);
				ai.UnitTypeRequests[i].Type = &UnitTypeByIdent(ident);
				ai.UnitTypeRequests[i].Count = count;
				++i;
			}
		} else if (value == "upgrade") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view ident = LuaToString(l, j + 1, k + 1);
				ai.UpgradeToRequests.push_back(&UnitTypeByIdent(ident));
			}
		} else if (value == "research") {
			if (!lua_istable(l, j + 1)) {
				LuaError(l, "incorrect argument");
			}
			const int subargs = lua_rawlen(l, j + 1);
			for (int k = 0; k < subargs; ++k) {
				const std::string_view ident = LuaToString(l, j + 1, k + 1);
				ai.ResearchRequests.push_back(CUpgrade::Get(ident));
			}
		} else if (value == "building") {
			CclParseBuildQueue(l, ai, j + 1);
		} else if (value == "repair-building") {
			ai.LastRepairBuilding = LuaToNumber(l, j + 1);
		} else {
			LuaError(l, "Unsupported tag: %s", value.data());
		}
	}
	return 0;
}

namespace
{
enum class AiExecutionEventKind
{
	Damage,
	Spell,
	Spawn,
	ConstructionStart,
	Deposit,
	BuildFailure,
	ConstructionCancelled,
	TrainingCancelled,
	ResearchCancelled
};

struct AiExecutionEvent
{
	AiExecutionEventKind kind;
	unsigned long cycle;
	int actor = -1;
	int target = -1;
	int amount = 0;
	int x = -1;
	int y = -1;
	bool automatic = false;
	int unit = -1;
	int owner = -1;
	int player = -1;
	int progress = 0;
	int refundGold = 0;
	int refundWood = 0;
	std::string ident;
	std::string reason;
	int blockedX = -1;
	int blockedY = -1;
	int blockedMask = 0;
	int blockingUnit = -1;
};

constexpr size_t AiExecutionEventLimit = 4096;
std::vector<AiExecutionEvent> AiExecutionEvents;
size_t AiExecutionEventsDropped = 0;

AiExecutionEvent *AiNextExecutionEvent(AiExecutionEventKind kind)
{
	if (AiExecutionEvents.size() == AiExecutionEventLimit) {
		++AiExecutionEventsDropped;
		return nullptr;
	}
	AiExecutionEvents.emplace_back(AiExecutionEvent{kind, GameCycle});
	return &AiExecutionEvents.back();
}
} // namespace

bool AiExecutionDiagnosticsEnabled = false;

void AiResetExecutionDiagnostics()
{
	AiExecutionDiagnosticsEnabled = false;
	AiExecutionEvents.clear();
	AiExecutionEventsDropped = 0;
}

void AiRecordDamage(const CUnit *attacker, const CUnit &target, int amount)
{
	if (AiExecutionDiagnosticsEnabled && amount > 0) {
		if (AiExecutionEvent *event = AiNextExecutionEvent(AiExecutionEventKind::Damage)) {
			event->actor = attacker ? UnitNumber(*attacker) : -1;
			event->target = UnitNumber(target);
			event->amount = amount;
			event->x = target.tilePos.x;
			event->y = target.tilePos.y;
		}
	}
}

void AiRecordSpell(
	const CUnit &caster, const SpellType &spell, const CUnit *target, int x, int y, bool automatic)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event = AiNextExecutionEvent(AiExecutionEventKind::Spell)) {
			event->actor = UnitNumber(caster);
			event->target = target ? UnitNumber(*target) : -1;
			event->ident = spell.Ident;
			event->x = x;
			event->y = y;
			event->automatic = automatic;
		}
	}
}

void AiRecordSpawn(const CUnit *actor, const CUnit &unit)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event = AiNextExecutionEvent(AiExecutionEventKind::Spawn)) {
			event->actor = actor ? UnitNumber(*actor) : -1;
			event->unit = UnitNumber(unit);
			event->ident = unit.Type->Ident;
			event->owner = unit.Player->Index;
			event->x = unit.tilePos.x;
			event->y = unit.tilePos.y;
		}
	}
}

void AiRecordConstructionStart(const CUnit &builder, const CUnit &building)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event =
		        AiNextExecutionEvent(AiExecutionEventKind::ConstructionStart)) {
			event->actor = UnitNumber(builder);
			event->unit = UnitNumber(building);
			event->ident = building.Type->Ident;
			event->owner = building.Player->Index;
			event->x = building.tilePos.x;
			event->y = building.tilePos.y;
		}
	}
}

void AiRecordConstructionCancelled(const CUnit &building, int goldRefund, int woodRefund)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event =
		        AiNextExecutionEvent(AiExecutionEventKind::ConstructionCancelled)) {
			event->actor = UnitNumber(building);
			event->unit = UnitNumber(building);
			event->ident = building.Type->Ident;
			event->owner = building.Player->Index;
			event->x = building.tilePos.x;
			event->y = building.tilePos.y;
			event->refundGold = goldRefund;
			event->refundWood = woodRefund;
		}
	}
}

void AiRecordTrainingCancelled(
	const CUnit &trainer, const CUnitType &type, int progress, int goldRefund, int woodRefund)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event =
		        AiNextExecutionEvent(AiExecutionEventKind::TrainingCancelled)) {
			event->actor = UnitNumber(trainer);
			event->owner = trainer.Player->Index;
			event->ident = type.Ident;
			event->progress = progress;
			event->refundGold = goldRefund;
			event->refundWood = woodRefund;
		}
	}
}

void AiRecordResearchCancelled(
	const CUnit &researcher, const CUpgrade &upgrade, int progress, int goldRefund, int woodRefund)
{
	if (AiExecutionDiagnosticsEnabled) {
		if (AiExecutionEvent *event =
		        AiNextExecutionEvent(AiExecutionEventKind::ResearchCancelled)) {
			event->actor = UnitNumber(researcher);
			event->owner = researcher.Player->Index;
			event->ident = upgrade.Ident;
			event->progress = progress;
			event->refundGold = goldRefund;
			event->refundWood = woodRefund;
		}
	}
}

void AiRecordBuildFailure(
	const CUnit &builder, const CUnitType &building, int x, int y, const char *reason)
{
	if (!AiExecutionDiagnosticsEnabled) {
		return;
	}
	AiExecutionEvent *event = AiNextExecutionEvent(AiExecutionEventKind::BuildFailure);
	if (event == nullptr) {
		return;
	}
	event->actor = UnitNumber(builder);
	event->ident = building.Ident;
	event->owner = builder.Player->Index;
	event->x = x;
	event->y = y;
	event->reason = reason;
	if (event->reason != "placement") {
		return;
	}
	const Vec2i pos(x, y);
	if (!CanBuildHere(&builder, building, pos).has_value()) {
		event->reason = "building-rule";
		if (!building.AiBuildingRules.empty()
		    && ranges::none_of(building.AiBuildingRules, [&](const auto &rule) {
				   CUnit *ontop = nullptr;
				   return rule->Check(&builder, building, pos, ontop);
			   })) {
			event->reason = "ai-building-rule";
		}
		return;
	}
	UnmarkUnitFieldFlags(builder);
	for (int dy = 0; dy < building.TileHeight && event->blockedX < 0; ++dy) {
		for (int dx = 0; dx < building.TileWidth; ++dx) {
			const CMapField &field = *Map.Field(Vec2i(x + dx, y + dy));
			const int mask = field.getFlags() & building.MovementMask;
			if (mask == 0) {
				continue;
			}
			event->reason = "footprint-mask";
			event->blockedX = x + dx;
			event->blockedY = y + dy;
			event->blockedMask = mask;
			for (const CUnit *occupant : field.UnitCache) {
				if (occupant != &builder) {
					event->blockingUnit = UnitNumber(*occupant);
					break;
				}
			}
			break;
		}
	}
	MarkUnitFieldFlags(builder);
	if (event->blockedX < 0) {
		event->reason = "placement-changed-after-check";
	}
}

void AiRecordDeposit(const CUnit &worker, int resource, int amount)
{
	if (AiExecutionDiagnosticsEnabled && amount > 0) {
		if (AiExecutionEvent *event = AiNextExecutionEvent(AiExecutionEventKind::Deposit)) {
			event->actor = UnitNumber(worker);
			event->player = worker.Player->Index;
			event->ident = DefaultResourceNames[resource];
			event->amount = amount;
		}
	}
}

static CUnit *AiCommandUnit(const int slot)
{
	if (slot < 0 || static_cast<unsigned int>(slot) >= UnitManager->GetUsedSlotCount()) {
		return nullptr;
	}

	CUnit &unit = UnitManager->GetSlotUnit(slot);
	if (unit.Released || unit.Type == nullptr || unit.Player == nullptr || !unit.IsAliveOnMap()) {
		return nullptr;
	}
	return &unit;
}

static CUnitType *AiCommandUnitType(const std::string_view ident)
{
	for (CUnitType *type : getUnitTypes()) {
		if (type != nullptr && type->Ident == ident) {
			return type;
		}
	}
	return nullptr;
}
static SpellType *AiCommandSpellType(const std::string_view ident)
{
	const auto it = ranges::find(SpellTypeTable, ident, &SpellType::Ident);
	return it != SpellTypeTable.end() ? it->get() : nullptr;
}

static int AiCommandResult(lua_State *l, const bool accepted)
{
	lua_pushboolean(l, accepted);
	return 1;
}

static int CclAiSetExecutionDiagnostics(lua_State *l)
{
	if (lua_gettop(l) != 1 || !lua_isboolean(l, 1)) {
		LuaError(l, "AiSetExecutionDiagnostics expects a boolean");
	}
	const bool enabled = lua_toboolean(l, 1);
	if (enabled) {
		const char *flag = std::getenv("WAR1GUS_AI_EXECUTION_DIAGNOSTICS");
		if (!flag || std::strcmp(flag, "1") != 0) {
			return AiCommandResult(l, false);
		}
		AiExecutionDiagnosticsEnabled = true;
	} else {
		AiResetExecutionDiagnostics();
	}
	return AiCommandResult(l, true);
}

static int CclAiDrainExecutionDiagnostics(lua_State *l)
{
	if (lua_gettop(l) != 0) {
		LuaError(l, "AiDrainExecutionDiagnostics expects no arguments");
	}
	lua_createtable(l, static_cast<int>(AiExecutionEvents.size()), 0);
	int index = 1;
	for (const AiExecutionEvent &event : AiExecutionEvents) {
		lua_createtable(l, 0, 9);
		lua_pushinteger(l, event.cycle);
		lua_setfield(l, -2, "cycle");
		lua_pushinteger(l, event.actor);
		lua_setfield(l, -2, "actor");
		switch (event.kind) {
			case AiExecutionEventKind::Damage:
				lua_pushliteral(l, "damage");
				lua_setfield(l, -2, "kind");
				lua_pushinteger(l, event.target);
				lua_setfield(l, -2, "target");
				lua_pushinteger(l, event.amount);
				lua_setfield(l, -2, "amount");
				lua_pushinteger(l, event.x);
				lua_setfield(l, -2, "x");
				lua_pushinteger(l, event.y);
				lua_setfield(l, -2, "y");
				break;
			case AiExecutionEventKind::Spell:
				lua_pushliteral(l, "spell");
				lua_setfield(l, -2, "kind");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "spell");
				lua_pushinteger(l, event.target);
				lua_setfield(l, -2, "target");
				lua_pushinteger(l, event.x);
				lua_setfield(l, -2, "x");
				lua_pushinteger(l, event.y);
				lua_setfield(l, -2, "y");
				lua_pushboolean(l, event.automatic);
				lua_setfield(l, -2, "automatic");
				break;
			case AiExecutionEventKind::ConstructionStart:
			case AiExecutionEventKind::Spawn:
				lua_pushstring(
					l, event.kind == AiExecutionEventKind::Spawn ? "spawn" : "construction-start");
				lua_setfield(l, -2, "kind");
				lua_pushinteger(l, event.unit);
				lua_setfield(l, -2, "unit");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "ident");
				lua_pushinteger(l, event.owner);
				lua_setfield(l, -2, "owner");
				lua_pushinteger(l, event.x);
				lua_setfield(l, -2, "x");
				lua_pushinteger(l, event.y);
				lua_setfield(l, -2, "y");
				break;
			case AiExecutionEventKind::ConstructionCancelled:
				lua_pushliteral(l, "construction-cancelled");
				lua_setfield(l, -2, "kind");
				lua_pushinteger(l, event.unit);
				lua_setfield(l, -2, "unit");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "ident");
				lua_pushinteger(l, event.owner);
				lua_setfield(l, -2, "owner");
				lua_pushinteger(l, event.x);
				lua_setfield(l, -2, "x");
				lua_pushinteger(l, event.y);
				lua_setfield(l, -2, "y");
				lua_pushinteger(l, event.refundGold);
				lua_setfield(l, -2, "refund_gold");
				lua_pushinteger(l, event.refundWood);
				lua_setfield(l, -2, "refund_wood");
				break;
			case AiExecutionEventKind::TrainingCancelled:
			case AiExecutionEventKind::ResearchCancelled:
				lua_pushstring(l,
				               event.kind == AiExecutionEventKind::TrainingCancelled
				                   ? "training-cancelled"
				                   : "research-cancelled");
				lua_setfield(l, -2, "kind");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "ident");
				lua_pushinteger(l, event.owner);
				lua_setfield(l, -2, "owner");
				lua_pushinteger(l, event.progress);
				lua_setfield(l, -2, "progress");
				lua_pushinteger(l, event.refundGold);
				lua_setfield(l, -2, "refund_gold");
				lua_pushinteger(l, event.refundWood);
				lua_setfield(l, -2, "refund_wood");
				break;
			case AiExecutionEventKind::BuildFailure:
				lua_pushliteral(l, "build-failure");
				lua_setfield(l, -2, "kind");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "ident");
				lua_pushinteger(l, event.owner);
				lua_setfield(l, -2, "owner");
				lua_pushinteger(l, event.x);
				lua_setfield(l, -2, "x");
				lua_pushinteger(l, event.y);
				lua_setfield(l, -2, "y");
				lua_pushlstring(l, event.reason.data(), event.reason.size());
				lua_setfield(l, -2, "reason");
				if (event.blockedX >= 0) {
					lua_pushinteger(l, event.blockedX);
					lua_setfield(l, -2, "blocked_x");
					lua_pushinteger(l, event.blockedY);
					lua_setfield(l, -2, "blocked_y");
					lua_pushinteger(l, event.blockedMask);
					lua_setfield(l, -2, "blocked_mask");
					lua_pushinteger(l, event.blockingUnit);
					lua_setfield(l, -2, "blocking_unit");
				}
				break;
			case AiExecutionEventKind::Deposit:
				lua_pushliteral(l, "deposit");
				lua_setfield(l, -2, "kind");
				lua_pushinteger(l, event.player);
				lua_setfield(l, -2, "player");
				lua_pushlstring(l, event.ident.data(), event.ident.size());
				lua_setfield(l, -2, "resource");
				lua_pushinteger(l, event.amount);
				lua_setfield(l, -2, "amount");
				break;
		}
		lua_rawseti(l, -2, index++);
	}
	lua_pushinteger(l, AiExecutionEventsDropped);
	AiExecutionEvents.clear();
	AiExecutionEventsDropped = 0;
	return 2;
}
static int AiCommandInteger(lua_State *l, const int index, const char *description)
{
	if (!lua_isnumber(l, index)) {
		LuaError(l, "%s must be an integer", description);
	}
	const lua_Number value = lua_tonumber(l, index);
	if (!std::isfinite(value) || std::trunc(value) != value
	    || value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
		LuaError(l, "%s must be a representable integer", description);
	}
	return static_cast<int>(value);
}

static int AiCommandTableInteger(lua_State *l,
                                 const int tableIndex,
                                 const char *field,
                                 const char *description)
{
	lua_getfield(l, tableIndex, field);
	const int value = AiCommandInteger(l, -1, description);
	lua_pop(l, 1);
	return value;
}
static bool AiCommandMapPosition(const int x, const int y, Vec2i &position)
{
	if (x < 0 || y < 0 || x > std::numeric_limits<decltype(position.x)>::max()
	    || y > std::numeric_limits<decltype(position.y)>::max() || x >= Map.Info.MapWidth
	    || y >= Map.Info.MapHeight) {
		return false;
	}
	position.x = static_cast<decltype(position.x)>(x);
	position.y = static_cast<decltype(position.y)>(y);
	return true;
}
static SpellType *AiCommandCastPosition(lua_State *l, const int argumentIndex, Vec2i &position)
{
	if (!lua_istable(l, argumentIndex)) {
		LuaError(l,
		         "AI batch cast-position argument must be table "
		         "{spell = ..., x = ..., y = ...}");
	}
	lua_getfield(l, argumentIndex, "spell");
	if (!lua_isstring(l, -1)) {
		LuaError(l, "AI batch cast-position spell must be a spell identifier");
	}
	SpellType *spell = AiCommandSpellType(LuaToString(l, -1));
	lua_pop(l, 1);
	const int x = AiCommandTableInteger(l, argumentIndex, "x", "AI batch cast-position x");
	const int y = AiCommandTableInteger(l, argumentIndex, "y", "AI batch cast-position y");
	return AiCommandMapPosition(x, y, position) ? spell : nullptr;
}

static CUnitType *AiCommandBuildAt(lua_State *l, const int argumentIndex, Vec2i &position)
{
	if (!lua_istable(l, argumentIndex)) {
		LuaError(l, "AI batch build-at argument must be table {type = ..., x = ..., y = ...}");
	}
	lua_getfield(l, argumentIndex, "type");
	if (!lua_isstring(l, -1)) {
		LuaError(l, "AI batch build-at type must be a unit type identifier");
	}
	CUnitType *type = AiCommandUnitType(LuaToString(l, -1));
	lua_pop(l, 1);
	const int x = AiCommandTableInteger(l, argumentIndex, "x", "AI batch build-at x");
	const int y = AiCommandTableInteger(l, argumentIndex, "y", "AI batch build-at y");
	return AiCommandMapPosition(x, y, position) ? type : nullptr;
}
static int CclAiCanProduceType(lua_State *l)
{
	if (lua_gettop(l) != 2) {
		LuaError(l, "AiCanProduceType expects player and type");
	}
	const int playerIndex = AiCommandInteger(l, 1, "AiCanProduceType player");
	if (!lua_isstring(l, 2)) {
		LuaError(l, "AiCanProduceType type must be a unit type identifier");
	}
	if (playerIndex < 0 || playerIndex >= PlayerMax) {
		return AiCommandResult(l, false);
	}
	CUnitType *type = AiCommandUnitType(LuaToString(l, 2));
	if (type == nullptr) {
		return AiCommandResult(l, false);
	}
	const CPlayer &player = Players[playerIndex];
	return AiCommandResult(l,
	                       CheckDependByType(player, *type) && AiBatchCanAffordType(player, *type));
}

static int CclAiCanBuildAt(lua_State *l)
{
	if (lua_gettop(l) != 4) {
		LuaError(l, "AiCanBuildAt expects player, actor slot, type, and {x, y}");
	}

	const int playerIndex = AiCommandInteger(l, 1, "AiCanBuildAt player");
	const int actorSlot = AiCommandInteger(l, 2, "AiCanBuildAt actor slot");
	if (!lua_isstring(l, 3)) {
		LuaError(l, "AiCanBuildAt type must be a unit type identifier");
	}
	if (!lua_istable(l, 4) || lua_rawlen(l, 4) != 2) {
		LuaError(l, "AiCanBuildAt position must be {x, y}");
	}
	lua_rawgeti(l, 4, 1);
	const int x = AiCommandInteger(l, -1, "AiCanBuildAt position x");
	lua_pop(l, 1);
	lua_rawgeti(l, 4, 2);
	const int y = AiCommandInteger(l, -1, "AiCanBuildAt position y");
	lua_pop(l, 1);
	Vec2i position;
	if (!AiCommandMapPosition(x, y, position)) {
		return AiCommandResult(l, false);
	}

	if (playerIndex < 0 || playerIndex >= PlayerMax) {
		return AiCommandResult(l, false);
	}
	CUnit *actor = AiCommandUnit(actorSlot);
	CUnitType *type = AiCommandUnitType(LuaToString(l, 3));

	if (actor == nullptr || actor->Player != &Players[playerIndex] || type == nullptr
	    || !type->Building || !Map.Info.IsPointOnMap(position)) {
		return AiCommandResult(l, false);
	}
	return AiCommandResult(l, CanBuildUnitType(actor, *type, position, 0).has_value());
}

static int CclAiUnitOnMap(lua_State *l)
{
	if (lua_gettop(l) != 1 || lua_type(l, 1) != LUA_TNUMBER) {
		return AiCommandResult(l, false);
	}
	const lua_Number value = lua_tonumber(l, 1);
	if (!std::isfinite(value) || std::trunc(value) != value || value < 0
	    || value > std::numeric_limits<int>::max()) {
		return AiCommandResult(l, false);
	}
	return AiCommandResult(l, AiCommandUnit(static_cast<int>(value)) != nullptr);
}

static int CclAiRegisterUnitMode(lua_State *l)
{
	if (lua_gettop(l) != 2 || !lua_isstring(l, 1) || !lua_isstring(l, 2)) {
		LuaError(l, "AiRegisterUnitMode expects source and target unit type identifiers");
	}
	CUnitType *source = AiCommandUnitType(LuaToString(l, 1));
	CUnitType *target = AiCommandUnitType(LuaToString(l, 2));
	if (!source || !target || source == target || source->Slot < 0 || target->Slot < 0
	    || source->Slot > std::numeric_limits<uint16_t>::max()
	    || target->Slot > std::numeric_limits<uint16_t>::max()) {
		LuaError(l, "AiRegisterUnitMode requires two distinct, defined unit types");
	}
	AiRegisterUnitMode(static_cast<uint16_t>(source->Slot), static_cast<uint16_t>(target->Slot));
	return 0;
}

static int CclAiActionCatalog(lua_State *l)
{
	if (lua_gettop(l) != 1) {
		LuaError(l, "AiActionCatalog expects a player index");
	}
	const int playerIndex = AiCommandInteger(l, 1, "AiActionCatalog player");
	lua_newtable(l);
	if (playerIndex < 0 || playerIndex >= NumPlayers) {
		return 1;
	}

	std::vector<const CUnitType *> actors;
	for (const CUnit *unit : Players[playerIndex].GetUnits()) {
		if (unit && !unit->Released && unit->Type && unit->IsAliveOnMap()) {
			actors.push_back(unit->Type);
		}
	}
	const std::less<const CUnitType *> actorOrder;
	std::sort(actors.begin(), actors.end(), actorOrder);
	actors.erase(std::unique(actors.begin(), actors.end()), actors.end());

	using Entry = std::tuple<std::string_view, std::string_view, std::string_view>;
	std::vector<Entry> entries;
	const auto &unitTypes = getUnitTypes();
	auto addUnitActions = [&](const std::vector<std::vector<CUnitType *>> &helpers,
	                          const char *verb) {
		for (size_t target = 0; target < helpers.size() && target < unitTypes.size()
		                        && target <= std::numeric_limits<uint16_t>::max();
		     ++target) {
			if (!unitTypes[target]
			    || (verb == std::string_view("build-at") && !unitTypes[target]->Building)
			    || (verb == std::string_view("train") && unitTypes[target]->Building)) {
				continue;
			}
			for (const CUnitType *producer : helpers[target]) {
				if (producer
				    && std::binary_search(actors.begin(), actors.end(), producer, actorOrder)) {
					entries.emplace_back(producer->Ident, verb, unitTypes[target]->Ident);
				}
			}
		}
	};
	addUnitActions(AiHelpers.Build(), "build-at");
	addUnitActions(AiHelpers.Train(), "train");
	addUnitActions(AiHelpers.Upgrade(), "upgrade-to");
	auto addResearch = [&](const std::vector<std::vector<CUnitType *>> &helpers) {
		for (size_t target = 0; target < helpers.size() && target < AllUpgrades.size()
		                        && target <= std::numeric_limits<uint16_t>::max();
		     ++target) {
			if (!AllUpgrades[target]) {
				continue;
			}
			for (const CUnitType *producer : helpers[target]) {
				if (producer
				    && std::binary_search(actors.begin(), actors.end(), producer, actorOrder)) {
					entries.emplace_back(producer->Ident, "research", AllUpgrades[target]->Ident);
				}
			}
		}
	};
	addResearch(AiHelpers.Research());
	addResearch(AiHelpers.SingleResearch());
	for (const CUnitType *actor : actors) {
		for (size_t slot = 0; slot < actor->CanCastSpell.size() && slot < SpellTypeTable.size()
		                      && slot <= std::numeric_limits<uint16_t>::max();
		     ++slot) {
			if (!actor->CanCastSpell[slot] || !SpellTypeTable[slot]) {
				continue;
			}
			const SpellType &spell = *SpellTypeTable[slot];
			const char *verb = spell.Target == ETarget::Unit     ? "cast-unit"
			                 : spell.Target == ETarget::Position ? "cast-position"
			                                                     : "cast-self";
			entries.emplace_back(actor->Ident, verb, spell.Ident);
			if ((Players[playerIndex].AiEnabled && spell.AICast) || spell.AutoCast) {
				entries.emplace_back(actor->Ident, "cast-auto", spell.Ident);
			}
		}
	}
	for (const auto &[source, target] : AiRegisteredUnitModes()) {
		if (source < unitTypes.size() && target < unitTypes.size() && unitTypes[source]
		    && unitTypes[target]
		    && std::binary_search(actors.begin(), actors.end(), unitTypes[source], actorOrder)
		    && AiUnitModeAvailable(*unitTypes[source], *unitTypes[target])) {
			entries.emplace_back(unitTypes[source]->Ident, "unit-mode", unitTypes[target]->Ident);
		}
	}
	std::sort(entries.begin(), entries.end());
	entries.erase(std::unique(entries.begin(), entries.end()), entries.end());
	int index = 1;
	for (const auto &[actor, verb, argument] : entries) {
		lua_createtable(l, 0, 3);
		lua_pushlstring(l, actor.data(), actor.size());
		lua_setfield(l, -2, "actor");
		lua_pushlstring(l, verb.data(), verb.size());
		lua_setfield(l, -2, "verb");
		lua_pushlstring(l, argument.data(), argument.size());
		lua_setfield(l, -2, "argument");
		lua_rawseti(l, -2, index++);
	}
	return 1;
}

static int CclAiExternalDecisionAuthority(lua_State *l)
{
	if (lua_gettop(l) != 0) {
		LuaError(l, "AiExternalDecisionAuthority expects no arguments");
	}
	return AiCommandResult(l, NetworkAiDecisionAuthority());
}

static bool AiBatchPosition(lua_State *l, const int index, Vec2i &position)
{
	if (!lua_istable(l, index) || lua_rawlen(l, index) != 2) {
		LuaError(l, "AI batch position must be {x, y}");
	}
	lua_rawgeti(l, index, 1);
	const int x = AiCommandInteger(l, -1, "AI batch position x");
	lua_pop(l, 1);
	lua_rawgeti(l, index, 2);
	const int y = AiCommandInteger(l, -1, "AI batch position y");
	lua_pop(l, 1);
	return AiCommandMapPosition(x, y, position);
}

static bool AiBatchParsePrimitive(lua_State *l,
                                  const int player,
                                  const int tableIndex,
                                  AiCommandPrimitive &primitive)
{
	if (!lua_istable(l, tableIndex)) {
		LuaError(l, "AI batch command must be a table");
	}
	const int slot = AiCommandTableInteger(l, tableIndex, "actor", "AI batch actor slot");
	if (slot < 0 || slot > std::numeric_limits<uint16_t>::max()) {
		return false;
	}
	CUnit *actor = AiCommandUnit(slot);
	if (!actor || actor->Player != &Players[player]) {
		return false;
	}
	primitive.actor = static_cast<uint16_t>(slot);
	lua_getfield(l, tableIndex, "verb");
	if (!lua_isstring(l, -1)) {
		LuaError(l, "AI batch verb must be a string");
	}
	const std::string verb(LuaToString(l, -1));
	lua_pop(l, 1);
	lua_getfield(l, tableIndex, "argument");
	const int argument = lua_gettop(l);
	bool valid = true;
	if (verb == "stop" || verb == "stand-ground" || verb == "cancel-build"
	    || verb == "cancel-research" || verb == "cancel-upgrade-to" || verb == "cancel-training") {
		if (!lua_isnil(l, argument)) {
			LuaError(l, "AI batch no-argument verb received an argument");
		}
		primitive.verb = verb == "stop"              ? AiCommandVerb::Stop
		               : verb == "stand-ground"      ? AiCommandVerb::StandGround
		               : verb == "cancel-build"      ? AiCommandVerb::CancelBuild
		               : verb == "cancel-research"   ? AiCommandVerb::CancelResearch
		               : verb == "cancel-upgrade-to" ? AiCommandVerb::CancelUpgradeTo
		                                             : AiCommandVerb::CancelTraining;
	} else if (verb == "attack" || verb == "resource" || verb == "repair" || verb == "follow"
	           || verb == "board" || verb == "return-goods") {
		const int target = AiCommandInteger(l, argument, "AI batch target slot");
		valid = target >= 0 && target <= std::numeric_limits<uint16_t>::max();
		primitive.target = valid ? static_cast<uint16_t>(target) : 0;
		primitive.verb = verb == "attack"   ? AiCommandVerb::Attack
		               : verb == "resource" ? AiCommandVerb::Resource
		               : verb == "repair"   ? AiCommandVerb::Repair
		               : verb == "follow"   ? AiCommandVerb::Follow
		               : verb == "board"    ? AiCommandVerb::Board
		                                    : AiCommandVerb::ReturnGoods;
	} else if (verb == "move" || verb == "explore" || verb == "patrol" || verb == "attack-ground"
	           || verb == "resource-location" || verb == "unload") {
		Vec2i position;
		valid = AiBatchPosition(l, argument, position);
		primitive.verb = verb == "move"              ? AiCommandVerb::Move
		               : verb == "explore"           ? AiCommandVerb::Explore
		               : verb == "patrol"            ? AiCommandVerb::Patrol
		               : verb == "attack-ground"     ? AiCommandVerb::AttackGround
		               : verb == "resource-location" ? AiCommandVerb::ResourceLocation
		                                             : AiCommandVerb::Unload;
		if (valid) {
			primitive.x = position.x;
			primitive.y = position.y;
		}
	} else if (verb == "cast-unit") {
		if (!lua_istable(l, argument)) {
			LuaError(l, "AI batch cast-unit argument must be {spell = ..., target = ...}");
		}
		lua_getfield(l, argument, "spell");
		if (!lua_isstring(l, -1)) {
			LuaError(l, "AI batch cast-unit spell must be an identifier");
		}
		SpellType *spell = AiCommandSpellType(LuaToString(l, -1));
		lua_pop(l, 1);
		const int target =
			AiCommandTableInteger(l, argument, "target", "AI batch cast-unit target");
		primitive.verb = AiCommandVerb::CastUnit;
		valid = spell && spell->Slot >= 0 && spell->Slot <= std::numeric_limits<uint16_t>::max()
		     && target >= 0 && target <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(spell->Slot);
			primitive.x = static_cast<uint16_t>(target);
		}
	} else if (verb == "build" || verb == "build-at" || verb == "train") {
		Vec2i position;
		CUnitType *type = nullptr;
		if (verb == "build-at") {
			type = AiCommandBuildAt(l, argument, position);
			primitive.verb = AiCommandVerb::BuildAt;
		} else {
			if (!lua_isstring(l, argument)) {
				LuaError(l, "AI batch type must be a unit type identifier");
			}
			type = AiCommandUnitType(LuaToString(l, argument));
			primitive.verb = verb == "train" ? AiCommandVerb::Train : AiCommandVerb::BuildAt;
			if (verb == "build" && type && type->Building) {
				const auto location = AiFindBuildingPlace(*actor, *type, actor->tilePos);
				valid = location.has_value();
				if (valid) {
					position = *location;
				}
			}
		}
		valid =
			valid && type && type->Slot >= 0 && type->Slot <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(type->Slot);
			primitive.x = position.x;
			primitive.y = position.y;
		}
	} else if (verb == "cast-position" || verb == "cast-auto" || verb == "cast-self") {
		SpellType *spell = nullptr;
		Vec2i position;
		if (verb == "cast-position") {
			spell = AiCommandCastPosition(l, argument, position);
			primitive.verb = AiCommandVerb::CastPosition;
		} else {
			if (!lua_isstring(l, argument)) {
				LuaError(l, "AI batch spell must be a spell identifier");
			}
			spell = AiCommandSpellType(LuaToString(l, argument));
			primitive.verb =
				verb == "cast-self" ? AiCommandVerb::CastSelf : AiCommandVerb::CastAuto;
		}
		valid = spell && spell->Slot >= 0 && spell->Slot <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(spell->Slot);
			if (verb == "cast-position") {
				primitive.x = position.x;
				primitive.y = position.y;
			}
		}
	} else if (verb == "research") {
		if (!lua_isstring(l, argument)) {
			LuaError(l, "AI batch upgrade must be an upgrade identifier");
		}
		CUpgrade *upgrade = CUpgrade::Get(LuaToString(l, argument));
		primitive.verb = AiCommandVerb::Research;
		valid = upgrade && upgrade->ID >= 0 && upgrade->ID <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(upgrade->ID);
		}
	} else if (verb == "upgrade-to") {
		if (!lua_isstring(l, argument)) {
			LuaError(l, "AI batch upgrade-to type must be an identifier");
		}
		CUnitType *type = AiCommandUnitType(LuaToString(l, argument));
		primitive.verb = AiCommandVerb::UpgradeTo;
		valid = type && type->Slot >= 0 && type->Slot <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(type->Slot);
		}
	} else if (verb == "unit-mode") {
		if (!lua_isstring(l, argument)) {
			LuaError(l, "AI batch unit-mode target must be a unit type identifier");
		}
		CUnitType *type = AiCommandUnitType(LuaToString(l, argument));
		primitive.verb = AiCommandVerb::UnitMode;
		valid = type && type->Slot >= 0 && type->Slot <= std::numeric_limits<uint16_t>::max();
		if (valid) {
			primitive.target = static_cast<uint16_t>(type->Slot);
		}
	} else {
		LuaError(l, "unsupported AI batch verb: %s", verb.c_str());
	}
	lua_pop(l, 1);
	return valid;
}

static bool
AiBatchParseCommands(lua_State *l, const int player, const int tableIndex, AiCommandBatch &batch)
{
	const size_t count = lua_rawlen(l, tableIndex);
	if (player < 0 || player >= NumPlayers || Players[player].Type != PlayerTypes::PlayerComputer
	    || count == 0 || count > AiCommandBatch::MaxCommands) {
		return false;
	}
	batch.player = static_cast<uint8_t>(player);
	batch.commands.reserve(count);
	for (size_t i = 1; i <= count; ++i) {
		lua_rawgeti(l, tableIndex, static_cast<int>(i));
		AiCommandPrimitive command;
		if (!AiBatchParsePrimitive(l, player, -1, command)) {
			lua_pop(l, 1);
			return false;
		}
		lua_pop(l, 1);
		batch.commands.push_back(command);
	}
	return true;
}

// Preview current simulation legality only; publishing still checks again when queued.
static int CclAiCanPublishCommandBatch(lua_State *l)
{
	if (lua_gettop(l) != 2 || !lua_istable(l, 2)) {
		LuaError(l, "AiCanPublishCommandBatch expects player, commands table");
	}
	const int player = AiCommandInteger(l, 1, "AI batch player");
	AiCommandBatch batch;
	return AiCommandResult(
		l, AiBatchParseCommands(l, player, 2, batch) && CanExecuteAiCommandBatch(batch));
}

static int CclAiPublishCommandBatch(lua_State *l)
{
	if (lua_gettop(l) != 3 || !lua_istable(l, 3)) {
		LuaError(l, "AiPublishCommandBatch expects player, sequence, commands table");
	}
	const int player = AiCommandInteger(l, 1, "AI batch player");
	if (!lua_isnumber(l, 2)) {
		LuaError(l, "AI batch sequence must be an unsigned 32-bit integer");
	}
	const lua_Number sequence = lua_tonumber(l, 2);
	if (!std::isfinite(sequence) || std::trunc(sequence) != sequence || sequence < 0
	    || sequence > std::numeric_limits<uint32_t>::max()) {
		LuaError(l, "AI batch sequence must be an unsigned 32-bit integer");
	}
	AiCommandBatch batch;
	batch.sequence = static_cast<uint32_t>(sequence);
	if (!NetworkAiDecisionAuthority() || !AiBatchParseCommands(l, player, 3, batch)) {
		return AiCommandResult(l, false);
	}
	return AiCommandResult(l, NetworkPublishAiCommandBatch(batch));
}

namespace
{
constexpr auto AiProcessorReconnectDelay = std::chrono::milliseconds(1000);
constexpr auto AiProcessorConnectTimeout = std::chrono::seconds(10);
constexpr auto AiProcessorResponseTimeout = std::chrono::seconds(60);
// Sync training/evaluation can wait for PackageCompiler startup and model updates,
// but a missing server must not stall the entire match indefinitely.
constexpr auto AiProcessorStepTimeout = std::chrono::seconds(120);
constexpr uint32_t AiProcessorProtocolVersion = 5;
constexpr size_t AiProcessorHeaderWords = 22;
constexpr size_t AiProcessorEntityWords = 19;
constexpr size_t AiProcessorCandidateWords = 13;
// Lua SEMANTIC_VERBS currently assigns positive IDs 1 through 27.
constexpr uint32_t AiProcessorOfferedVerbMaskLimit = (1u << 27) - 1;
constexpr size_t AiProcessorMaxWords = 1'048'576;
constexpr uint32_t AiProcessorMaxCandidates = 512;
constexpr char AiProcessorHandleType[] = "War1gusAiProcessorConnection";

struct AiProcessorResolution final
{
	std::atomic<bool> done{false};
	unsigned long address = INADDR_NONE;
};

enum class AiProcessorPhase
{
	Disconnected,
	Connecting,
	Setup,
	Writing,
	Reading
};
enum class AiProcessorResult
{
	Pending,
	Ready,
	Failed
};

struct AiProcessorConnection final
{
	std::string host;
	int port = 0;
	bool networkInitialized = false;
	uint32_t sequence = 0;
	std::shared_ptr<AiProcessorResolution> resolution;
	std::unique_ptr<CTCPSocket> socket;
	AiProcessorPhase phase = AiProcessorPhase::Disconnected;
	std::chrono::steady_clock::time_point phaseStarted{};
	std::chrono::steady_clock::time_point retryAfter{};
	std::vector<char> bytes;
	uint32_t candidateCount = 0;
	size_t setupOffset = 0;
	size_t writeOffset = 0;
	std::array<char, sizeof(uint32_t)> response{};
	size_t readOffset = 0;
	bool inFlight = false;
	bool terminal = false;
	bool cancelled = false;
	~AiProcessorConnection()
	{
		socket.reset(); // Close the TCP socket before the last Winsock cleanup.
		if (networkInitialized) {
			NetExit();
		}
	}
};

struct AiProcessorUserdata final
{
	AiProcessorConnection *connection = nullptr;
};

struct AiProcessorFrame final
{
	std::vector<char> bytes;
	uint32_t candidateCount;
};

// Name resolution must never run on the simulation thread. A detached resolver
// owns its result until it finishes, even if Lua releases the handle meanwhile.
static void AiProcessorResolve(AiProcessorConnection &connection)
{
	auto result = std::make_shared<AiProcessorResolution>();
	connection.resolution = result;
	const unsigned long address = inet_addr(connection.host.c_str());
	if (address != INADDR_NONE) {
		result->address = address;
		result->done.store(true, std::memory_order_release);
		return;
	}
	try {
		std::thread([result, host = connection.host]() {
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_STREAM;
			addrinfo *addresses = nullptr;
			if (getaddrinfo(host.c_str(), nullptr, &hints, &addresses) == 0 && addresses) {
				result->address =
					reinterpret_cast<const sockaddr_in *>(addresses->ai_addr)->sin_addr.s_addr;
				freeaddrinfo(addresses);
			}
			result->done.store(true, std::memory_order_release);
		}).detach();
	}
	catch (const std::system_error &) {
		result->done.store(true, std::memory_order_release);
	}
}

static void AiProcessorClose(AiProcessorConnection &connection)
{
	if (connection.socket) {
		if (connection.socket->IsValid()) {
			connection.socket->Close();
		}
		connection.socket.reset();
	}
	connection.phase = AiProcessorPhase::Disconnected;
	connection.setupOffset = 0;
	connection.writeOffset = 0;
	connection.readOffset = 0;
	connection.retryAfter = std::chrono::steady_clock::now() + AiProcessorReconnectDelay;
}

static void AiProcessorClear(AiProcessorConnection &connection)
{
	connection.inFlight = false;
	connection.terminal = false;
	connection.bytes.clear();
	connection.candidateCount = 0;
}

static AiProcessorConnection *AiProcessorHandle(lua_State *l)
{
	auto *owner = static_cast<AiProcessorUserdata *>(luaL_checkudata(l, 1, AiProcessorHandleType));
	if (owner->connection == nullptr) {
		LuaError(l, "AI processor handle is closed");
	}
	return owner->connection;
}

static int CclAiProcessorGc(lua_State *l)
{
	auto *owner = static_cast<AiProcessorUserdata *>(luaL_checkudata(l, 1, AiProcessorHandleType));
	auto *connection = owner->connection;
	owner->connection = nullptr;
	delete connection;
	return 0;
}

static void
AiProcessorStart(AiProcessorConnection &connection, AiProcessorFrame frame, const bool terminal)
{
	connection.bytes = std::move(frame.bytes);
	connection.candidateCount = frame.candidateCount;
	connection.terminal = terminal;
	connection.inFlight = true;
	connection.setupOffset = 0;
	connection.writeOffset = 0;
	connection.readOffset = 0;
	if (connection.phase == AiProcessorPhase::Reading && connection.socket) {
		connection.phase = AiProcessorPhase::Writing;
		connection.phaseStarted = std::chrono::steady_clock::now();
	}
}

// One non-blocking operation per invocation, including the two-byte v4 init
// frame. In particular no partial response can escape into a later request.
static AiProcessorResult AiProcessorProgress(AiProcessorConnection &connection, uint32_t &selected)
{
	const auto now = std::chrono::steady_clock::now();
	if (connection.phase == AiProcessorPhase::Disconnected) {
		if (now < connection.retryAfter) {
			return AiProcessorResult::Pending;
		}
		if (!connection.resolution) {
			AiProcessorResolve(connection);
		}
		if (!connection.resolution->done.load(std::memory_order_acquire)) {
			return AiProcessorResult::Pending;
		}
		if (connection.resolution->address == INADDR_NONE) {
			connection.resolution.reset();
			connection.retryAfter = now + AiProcessorReconnectDelay;
			return AiProcessorResult::Failed;
		}
		connection.socket = std::make_unique<CTCPSocket>();
		if (!connection.socket->Open(CHost()) || !connection.socket->SetNonBlocking()) {
			AiProcessorClose(connection);
			return AiProcessorResult::Failed;
		}
		const int connected = connection.socket->ConnectNonBlocking(
			CHost(connection.resolution->address, connection.port));
		if (connected < 0) {
			AiProcessorClose(connection);
			return AiProcessorResult::Failed;
		}
		connection.phase = connected ? AiProcessorPhase::Setup : AiProcessorPhase::Connecting;
		connection.phaseStarted = now;
		return AiProcessorResult::Pending;
	}
	if (now - connection.phaseStarted > (connection.phase == AiProcessorPhase::Reading
	                                         ? AiProcessorResponseTimeout
	                                         : AiProcessorConnectTimeout)) {
		AiProcessorClose(connection);
		return AiProcessorResult::Failed;
	}
	if (connection.phase == AiProcessorPhase::Connecting) {
		const int connected = connection.socket->ConnectStatus();
		if (connected < 0) {
			AiProcessorClose(connection);
			return AiProcessorResult::Failed;
		}
		if (connected) {
			connection.phase = AiProcessorPhase::Setup;
			connection.phaseStarted = now;
		}
		return AiProcessorResult::Pending;
	}
	if (connection.phase == AiProcessorPhase::Setup) {
		const char init[] = {'I', static_cast<char>(AiProcessorProtocolVersion)};
		const int sent = connection.socket->SendNonBlocking(init + connection.setupOffset,
		                                                    sizeof(init) - connection.setupOffset);
		if (sent < 0) {
			AiProcessorClose(connection);
			return AiProcessorResult::Failed;
		}
		connection.setupOffset += sent;
		if (connection.setupOffset == sizeof(init)) {
			connection.phase = AiProcessorPhase::Writing;
			connection.phaseStarted = now;
		}
		return AiProcessorResult::Pending;
	}
	if (connection.phase == AiProcessorPhase::Writing) {
		const int sent = connection.socket->SendNonBlocking(
			connection.bytes.data() + connection.writeOffset,
			static_cast<unsigned int>(connection.bytes.size() - connection.writeOffset));
		if (sent < 0) {
			AiProcessorClose(connection);
			return AiProcessorResult::Failed;
		}
		connection.writeOffset += sent;
		if (connection.writeOffset == connection.bytes.size()) {
			if (connection.terminal) {
				AiProcessorClose(connection);
				return AiProcessorResult::Ready;
			}
			connection.phase = AiProcessorPhase::Reading;
			connection.phaseStarted = now;
		}
		return AiProcessorResult::Pending;
	}
	const int received = connection.socket->Recv(
		connection.response.data() + connection.readOffset,
		static_cast<int>(connection.response.size() - connection.readOffset));
	if (received < 0) {
		AiProcessorClose(connection);
		return AiProcessorResult::Failed;
	}
	connection.readOffset += received;
	if (connection.readOffset != connection.response.size()) {
		return AiProcessorResult::Pending;
	}
	uint32_t networkIndex;
	memcpy(&networkIndex, connection.response.data(), sizeof(networkIndex));
	selected = ntohl(networkIndex);
	if (selected >= connection.candidateCount) {
		AiProcessorClose(connection);
		return AiProcessorResult::Failed;
	}
	return AiProcessorResult::Ready;
}

static uint32_t AiProcessorStateWord(lua_State *l,
                                     const int stateIndex,
                                     const size_t wordIndex,
                                     const char *description)
{
	lua_rawgeti(l, stateIndex, static_cast<int>(wordIndex));
	if (!lua_isnumber(l, -1)) {
		LuaError(l, "%s must be an unsigned 32-bit integer", description);
	}
	const lua_Number value = lua_tonumber(l, -1);
	if (!std::isfinite(value) || std::trunc(value) != value || value < 0
	    || value > static_cast<lua_Number>(std::numeric_limits<uint32_t>::max())) {
		LuaError(l, "%s must be an unsigned 32-bit integer", description);
	}
	lua_pop(l, 1);
	return static_cast<uint32_t>(value);
}

static int32_t AiProcessorReward(lua_State *l)
{
	if (!lua_isnumber(l, 2)) {
		LuaError(l, "AI processor reward must be a signed 32-bit integer");
	}
	const lua_Number value = lua_tonumber(l, 2);
	if (!std::isfinite(value) || std::trunc(value) != value
	    || value < std::numeric_limits<int32_t>::min()
	    || value > std::numeric_limits<int32_t>::max()) {
		LuaError(l, "AI processor reward must be a signed 32-bit integer");
	}
	return static_cast<int32_t>(value);
}

static uint32_t AiProcessorStateCount(lua_State *l,
                                      const int stateIndex,
                                      const int wordIndex,
                                      const char *description)
{
	return AiProcessorStateWord(l, stateIndex, static_cast<size_t>(wordIndex), description);
}

static AiProcessorFrame
AiProcessorMakeFrame(lua_State *l, const AiProcessorConnection &connection, const char prefix)
{
	const int expectedArgs = prefix == 'S' ? 4 : 3;
	if (lua_gettop(l) != expectedArgs) {
		LuaError(l, "AiProcessor%c expects %d arguments", prefix == 'S' ? 'S' : 'E', expectedArgs);
	}
	if (!lua_istable(l, 3)) {
		LuaError(l, "3rd argument to AI processor call must be a state word table");
	}

	const size_t wordCount = lua_rawlen(l, 3);
	if (wordCount < AiProcessorHeaderWords || wordCount > AiProcessorMaxWords) {
		LuaError(l,
		         "AI processor state must contain between %zu and %zu words",
		         AiProcessorHeaderWords,
		         AiProcessorMaxWords);
	}
	const uint32_t stateVersion = AiProcessorStateCount(l, 3, 1, "AI processor state version");
	if (stateVersion != AiProcessorProtocolVersion) {
		LuaError(l, "AI processor state version must be %u", AiProcessorProtocolVersion);
	}
	const uint32_t entityCount = AiProcessorStateCount(l, 3, 11, "AI processor state entity count");
	const uint32_t stateCandidateCount =
		AiProcessorStateCount(l, 3, 12, "AI processor state candidate count");
	if (entityCount > std::numeric_limits<uint16_t>::max()
	    || entityCount > (AiProcessorMaxWords - AiProcessorHeaderWords) / AiProcessorEntityWords) {
		LuaError(l, "AI processor state entity count exceeds the state size limit");
	}
	if (prefix == 'S') {
		if (stateCandidateCount == 0 || stateCandidateCount > AiProcessorMaxCandidates) {
			LuaError(l,
			         "AI processor state candidate count must be between 1 and %u",
			         AiProcessorMaxCandidates);
		}
	} else if (stateCandidateCount != 0) {
		LuaError(l, "AI processor terminal state candidate count must be 0");
	}
	const size_t expectedWords =
		AiProcessorHeaderWords + static_cast<size_t>(entityCount) * AiProcessorEntityWords
		+ static_cast<size_t>(stateCandidateCount) * AiProcessorCandidateWords;
	if (wordCount != expectedWords) {
		LuaError(l,
		         "AI processor state has %zu words; expected %zu from its entity and candidate "
		         "counts",
		         wordCount,
		         expectedWords);
	}

	uint32_t candidateCount = stateCandidateCount;
	if (prefix == 'S') {
		const int suppliedCandidateCount =
			AiCommandInteger(l, 4, "AiProcessorStep candidate count");
		if (suppliedCandidateCount <= 0
		    || static_cast<uint32_t>(suppliedCandidateCount) > AiProcessorMaxCandidates) {
			LuaError(l,
			         "AiProcessorStep candidate count must be between 1 and %u",
			         AiProcessorMaxCandidates);
		}
		candidateCount = static_cast<uint32_t>(suppliedCandidateCount);
		if (candidateCount != stateCandidateCount) {
			LuaError(l, "AiProcessorStep candidate count does not match the state candidate count");
		}
	}
	const int32_t reward = AiProcessorReward(l);
	const size_t firstCandidateWord =
		AiProcessorHeaderWords + static_cast<size_t>(entityCount) * AiProcessorEntityWords + 1;
	for (size_t wordIndex = 1; wordIndex < firstCandidateWord; ++wordIndex) {
		AiProcessorStateWord(l, 3, wordIndex, "AI processor state word");
	}
	for (uint32_t candidate = 0; candidate < candidateCount; ++candidate) {
		const size_t candidateWord =
			firstCandidateWord + static_cast<size_t>(candidate) * AiProcessorCandidateWords;
		const uint32_t kind =
			AiProcessorStateWord(l, 3, candidateWord, "AI processor candidate kind");
		for (size_t field = 1; field < AiProcessorCandidateWords - 1; ++field) {
			AiProcessorStateWord(l, 3, candidateWord + field, "AI processor state word");
		}
		const uint32_t offeredVerbMask = AiProcessorStateWord(
			l, 3, candidateWord + AiProcessorCandidateWords - 1, "AI processor offered verb mask");
		if (candidate == 0 && kind != 0) {
			LuaError(l, "AI processor state candidate 1 must be wait");
		}
		if ((kind == 13
		     && (offeredVerbMask == 0 || offeredVerbMask > AiProcessorOfferedVerbMaskLimit))
		    || (kind != 13 && offeredVerbMask != 0)) {
			LuaError(l, "AI processor offered verb mask must be positive only for actor choices");
		}
	}

	AiProcessorFrame frame{std::vector<char>(1 + sizeof(uint32_t) * (4 + wordCount)),
	                       candidateCount};
	frame.bytes[0] = prefix;
	auto writeWord = [&frame](const size_t index, const uint32_t value) {
		const uint32_t networkValue = htonl(value);
		memcpy(
			frame.bytes.data() + 1 + sizeof(uint32_t) * index, &networkValue, sizeof(networkValue));
	};
	writeWord(0, connection.sequence);
	writeWord(1, static_cast<uint32_t>(reward));
	writeWord(2, static_cast<uint32_t>(wordCount));
	writeWord(3, candidateCount);
	for (size_t index = 0; index < wordCount; ++index) {
		writeWord(4 + index, AiProcessorStateWord(l, 3, index + 1, "AI processor state word"));
	}
	return frame;
}
} // namespace
/**
 * AiProcessorSetup(host, port) constructs a managed handle without waiting
 * for name resolution, connection establishment, or the v5 init exchange.
 */
static int CclAiProcessorSetup(lua_State *l)
{
	if (lua_gettop(l) != 2) {
		LuaError(l, "AiProcessorSetup expects host and port");
	}
	if (!lua_isstring(l, 1) || LuaToString(l, 1).empty()) {
		LuaError(l, "AiProcessorSetup host must be a non-empty string");
	}
	const int port = AiCommandInteger(l, 2, "AiProcessorSetup port");
	if (port <= 0 || port > UINT16_MAX) {
		LuaError(l, "AiProcessorSetup port must be between 1 and %u", UINT16_MAX);
	}

	auto *owner = new (lua_newuserdata(l, sizeof(AiProcessorUserdata))) AiProcessorUserdata{};
	luaL_getmetatable(l, AiProcessorHandleType);
	lua_setmetatable(l, -2);
	owner->connection = new AiProcessorConnection{};
	auto *connection = owner->connection;
	connection->host = LuaToString(l, 1);
	connection->port = port;
	if (NetInit() != 0) {
		owner->connection = nullptr;
		delete connection;
		lua_pop(l, 1);
		lua_pushnil(l);
		lua_pushliteral(l, "TCP network initialization failed");
		return 2;
	}
	connection->networkInitialized = true;
	AiProcessorResolve(*connection);
	return 1;
}

/**
 * AiProcessorBegin(handle, reward, state, candidate_count) starts one request.
 * Poll performs all network work; a second outstanding request is rejected.
 */
static int CclAiProcessorBegin(lua_State *l)
{
	AiProcessorConnection *connection = AiProcessorHandle(l);
	if (connection->inFlight) {
		lua_pushnil(l);
		lua_pushliteral(l, "AI processor request already pending");
		return 2;
	}
	if (connection->cancelled) {
		lua_pushnil(l);
		lua_pushliteral(l, "AI processor handle was canceled");
		return 2;
	}
	AiProcessorFrame frame = AiProcessorMakeFrame(l, *connection, 'S');
	if (!connection->bytes.empty() && connection->bytes != frame.bytes) {
		lua_pushnil(l);
		lua_pushliteral(l, "AI processor retry must use the original frame");
		return 2;
	}
	AiProcessorStart(*connection, std::move(frame), false);
	lua_pushnumber(l, connection->sequence);
	return 1;
}

/**
 * AiProcessorPoll(handle) -> "pending"|"ready"|"failed", sequence, index.
 * The index is one-based, and exists only for a complete valid response.
 */
static int CclAiProcessorPoll(lua_State *l)
{
	AiProcessorConnection *connection = AiProcessorHandle(l);
	if (lua_gettop(l) != 1) {
		LuaError(l, "AiProcessorPoll expects a handle");
	}
	if (!connection->inFlight) {
		lua_pushliteral(l, "failed");
		lua_pushnil(l);
		lua_pushnil(l);
		return 3;
	}
	const uint32_t sequence = connection->sequence;
	uint32_t selected = 0;
	const AiProcessorResult result = AiProcessorProgress(*connection, selected);
	if (result == AiProcessorResult::Ready) {
		++connection->sequence;
		AiProcessorClear(*connection);
		lua_pushliteral(l, "ready");
	} else if (result == AiProcessorResult::Failed) {
		// An ambiguous disconnect must be retried with this exact frame and
		// sequence: Julia may already have cached its selected action.
		connection->inFlight = false;
		lua_pushliteral(l, "failed");
	} else {
		lua_pushliteral(l, "pending");
	}
	lua_pushnumber(l, sequence);
	if (result == AiProcessorResult::Ready) {
		lua_pushnumber(l, selected + 1);
	} else {
		lua_pushnil(l);
	}
	return 3;
}

static int CclAiProcessorCancel(lua_State *l)
{
	AiProcessorConnection *connection = AiProcessorHandle(l);
	if (lua_gettop(l) != 1) {
		LuaError(l, "AiProcessorCancel expects a handle");
	}
	AiProcessorClose(*connection); // A late reply on this socket cannot reach another request.
	AiProcessorClear(*connection);
	connection->cancelled = true;
	return 0;
}

// The synchronous adapter alone may wait. Poll still performs exactly one
// non-blocking operation; here a completed phase or partial transfer proceeds
// immediately, while a would-block waits for the socket's next relevant event.
static AiProcessorResult
AiProcessorSynchronousProgress(AiProcessorConnection &connection,
                               uint32_t &selected,
                               const std::chrono::steady_clock::time_point deadline =
                                   std::chrono::steady_clock::time_point::max())
{
	const AiProcessorPhase previousPhase = connection.phase;
	const size_t previousOffset = previousPhase == AiProcessorPhase::Setup ? connection.setupOffset
	                            : previousPhase == AiProcessorPhase::Writing
	                                ? connection.writeOffset
	                                : connection.readOffset;
	const AiProcessorResult result = AiProcessorProgress(connection, selected);
	if (result == AiProcessorResult::Ready || connection.phase != previousPhase
	    || (connection.phase == AiProcessorPhase::Setup && connection.setupOffset != previousOffset)
	    || (connection.phase == AiProcessorPhase::Writing
	        && connection.writeOffset != previousOffset)
	    || (connection.phase == AiProcessorPhase::Reading
	        && connection.readOffset != previousOffset)) {
		return result;
	}

	const auto now = std::chrono::steady_clock::now();
	auto waitUntil = deadline;
	if (connection.phase == AiProcessorPhase::Disconnected) {
		// No descriptor exists during DNS resolution or reconnect backoff.
		waitUntil = std::min(waitUntil,
		                     connection.retryAfter > now ? connection.retryAfter
		                                                 : now + std::chrono::milliseconds(10));
	} else {
		waitUntil = std::min(waitUntil,
		                     connection.phaseStarted
		                         + (connection.phase == AiProcessorPhase::Reading
		                                ? AiProcessorResponseTimeout
		                                : AiProcessorConnectTimeout));
	}
	if (waitUntil <= now) {
		return result;
	}
	const auto remaining = waitUntil - now;
	const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
	if (connection.phase == AiProcessorPhase::Disconnected || milliseconds.count() == 0) {
		std::this_thread::sleep_for(remaining);
	} else {
		const int ready =
			connection.phase == AiProcessorPhase::Reading
				? connection.socket->HasDataToRead(static_cast<int>(milliseconds.count()))
				: connection.socket->HasSpaceToWrite(static_cast<int>(milliseconds.count()));
		if (ready < 0) {
			// Do not spin if select fails before Progress can diagnose the socket.
			std::this_thread::sleep_for(std::min(
				remaining, std::chrono::steady_clock::duration(std::chrono::milliseconds(10))));
		}
	}
	return result;
}

/**
 * AiProcessorStep is the synchronous training/evaluation adapter over the
 * same non-blocking codec and connection, retrying an identical sequence on
 * disconnect (Julia de-duplicates that sequence) until the overall deadline.
 * It returns the one-based selection and its original sequence, or raises a
 * Lua error naming the server when it times out.
 */
static int CclAiProcessorStep(lua_State *l)
{
	AiProcessorConnection *connection = AiProcessorHandle(l);
	if (connection->inFlight) {
		LuaError(l, "AI processor request already pending");
	}
	if (connection->cancelled) {
		LuaError(l, "AI processor handle was canceled");
	}
	AiProcessorFrame frame = AiProcessorMakeFrame(l, *connection, 'S');
	if (!connection->bytes.empty() && connection->bytes != frame.bytes) {
		LuaError(l, "AI processor retry must use the original frame");
	}
	AiProcessorStart(*connection, std::move(frame), false);
	const auto deadline = std::chrono::steady_clock::now() + AiProcessorStepTimeout;
	while (std::chrono::steady_clock::now() < deadline) {
		uint32_t selected = 0;
		const AiProcessorResult result =
			AiProcessorSynchronousProgress(*connection, selected, deadline);
		if (result == AiProcessorResult::Ready) {
			const uint32_t sequence = connection->sequence;
			++connection->sequence;
			AiProcessorClear(*connection);
			lua_pushnumber(l, selected + 1);
			lua_pushnumber(l, sequence);
			return 2;
		}
	}
	AiProcessorClose(*connection);
	AiProcessorClear(*connection);
	LuaError(l,
	         "AiProcessorStep timed out after %d seconds waiting for AI server at %s:%d",
	         static_cast<int>(AiProcessorStepTimeout.count()),
	         connection->host.c_str(),
	         connection->port);
	return 0;
}

/**
 * End(handle) is an immediate local teardown. Training End(handle,reward,state)
 * sends the terminal v5 E frame before teardown, with a bounded retry window.
 */
static int CclAiProcessorEnd(lua_State *l)
{
	AiProcessorConnection *connection = AiProcessorHandle(l);
	bool delivered = true;
	if (lua_gettop(l) == 3) {
		AiProcessorFrame frame = AiProcessorMakeFrame(l, *connection, 'E');
		if (connection->inFlight) {
			AiProcessorClose(*connection);
		}
		AiProcessorClear(*connection);
		AiProcessorStart(*connection, std::move(frame), true);
		delivered = false;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline) {
			uint32_t unused = 0;
			const AiProcessorResult result =
				AiProcessorSynchronousProgress(*connection, unused, deadline);
			if (result == AiProcessorResult::Ready) {
				delivered = true;
				break;
			}
		}
	} else if (lua_gettop(l) != 1) {
		LuaError(l, "AiProcessorEnd expects a handle or a handle, reward and state");
	}
	AiProcessorClose(*connection);
	AiProcessorClear(*connection);
	auto *owner = static_cast<AiProcessorUserdata *>(luaL_checkudata(l, 1, AiProcessorHandleType));
	owner->connection = nullptr;
	delete connection;
	lua_pushboolean(l, delivered);
	return 1;
}

/**
**  Register CCL features for unit-type.
*/
void AiCclRegister()
{
	// FIXME: Need to save memory here.
	// Loading all into memory isn't necessary.

	lua_register(Lua, "DefineAiHelper", CclDefineAiHelper);
	lua_register(Lua, "DefineAi", CclDefineAi);

	lua_register(Lua, "AiGetRace", CclAiGetRace);
	lua_register(Lua, "AiGetSleepCycles", CclAiGetSleepCycles);

	lua_register(Lua, "AiDebug", CclAiDebug);
	lua_register(Lua, "AiDebugPlayer", CclAiDebugPlayer);
	lua_register(Lua, "AiNeed", CclAiNeed);
	lua_register(Lua, "AiSet", CclAiSet);
	lua_register(Lua, "AiWait", CclAiWait);
	lua_register(Lua, "AiGetPendingBuilds", CclAiPendingBuildCount);

	lua_register(Lua, "AiForce", CclAiForce);

	lua_register(Lua, "AiReleaseForce", CclAiReleaseForce);
	lua_register(Lua, "AiForceRole", CclAiForceRole);
	lua_register(Lua, "AiCheckForce", CclAiCheckForce);
	lua_register(Lua, "AiWaitForce", CclAiWaitForce);

	lua_register(Lua, "AiAttackWithForce", CclAiAttackWithForce);
	lua_register(Lua, "AiSleep", CclAiSleep);
	lua_register(Lua, "AiResearch", CclAiResearch);
	lua_register(Lua, "AiUpgradeTo", CclAiUpgradeTo);

	lua_register(Lua, "AiPlayer", CclAiPlayer);
	lua_register(Lua, "AiSetReserve", CclAiSetReserve);
	lua_register(Lua, "AiSetCollect", CclAiSetCollect);

	lua_register(Lua, "AiSetBuildDepots", CclAiSetBuildDepots);

	lua_register(Lua, "AiDump", CclAiDump);

	lua_register(Lua, "DefineAiPlayer", CclDefineAiPlayer);
	lua_register(Lua, "AiAttackWithForces", CclAiAttackWithForces);
	lua_register(Lua, "AiWaitForces", CclAiWaitForces);

	// for external AI processors
	lua_register(Lua, "AiExternalDecisionAuthority", CclAiExternalDecisionAuthority);
	lua_register(Lua, "AiPublishCommandBatch", CclAiPublishCommandBatch);
	lua_register(Lua, "AiCanPublishCommandBatch", CclAiCanPublishCommandBatch);
	lua_register(Lua, "AiCanBuildAt", CclAiCanBuildAt);
	lua_register(Lua, "AiCanProduceType", CclAiCanProduceType);
	lua_register(Lua, "AiActionCatalog", CclAiActionCatalog);
	lua_register(Lua, "AiRegisterUnitMode", CclAiRegisterUnitMode);
	lua_register(Lua, "AiUnitOnMap", CclAiUnitOnMap);
	lua_register(Lua, "AiSetExecutionDiagnostics", CclAiSetExecutionDiagnostics);
	lua_register(Lua, "AiDrainExecutionDiagnostics", CclAiDrainExecutionDiagnostics);
	luaL_newmetatable(Lua, AiProcessorHandleType);
	lua_pushcfunction(Lua, CclAiProcessorGc);
	lua_setfield(Lua, -2, "__gc");
	lua_pushliteral(Lua, "protected");
	lua_setfield(Lua, -2, "__metatable");
	lua_pop(Lua, 1);
	lua_register(Lua, "AiProcessorSetup", CclAiProcessorSetup);
	lua_register(Lua, "AiProcessorBegin", CclAiProcessorBegin);
	lua_register(Lua, "AiProcessorPoll", CclAiProcessorPoll);
	lua_register(Lua, "AiProcessorCancel", CclAiProcessorCancel);
	lua_register(Lua, "AiProcessorStep", CclAiProcessorStep);
	lua_register(Lua, "AiProcessorEnd", CclAiProcessorEnd);
}

//@}
