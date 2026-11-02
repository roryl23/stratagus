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
/**@name commands.cpp - Global command handler - network support. */
//
//      (c) Copyright 2000-2007 by Lutz Sammer, Andreas Arens, and Jimmy Salmon.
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

#include "commands.h"

#include "../ai/ai_local.h"
#include "actions.h"
#include "depend.h"
#include "fov.h"
#include "map.h"
#include "net_message.h"
#include "network.h"
#include "player.h"
#include "replay.h"
#include "spells.h"
#include "stratagus.h"
#include "unit.h"
#include "unit_manager.h"
#include "unittype.h"
#include "upgrade_structs.h"

#include <algorithm>

/*----------------------------------------------------------------------------
--  Functions
----------------------------------------------------------------------------*/

namespace
{
std::vector<std::pair<uint16_t, uint16_t>> AiUnitModes;
} // namespace

void AiRegisterUnitMode(uint16_t source, uint16_t target)
{
	const auto pair = std::make_pair(source, target);
	const auto it = std::lower_bound(AiUnitModes.begin(), AiUnitModes.end(), pair);
	if (it == AiUnitModes.end() || *it != pair) {
		AiUnitModes.insert(it, pair);
	}
}

bool AiUnitModeRegistered(uint16_t source, uint16_t target)
{
	return std::binary_search(
		AiUnitModes.begin(), AiUnitModes.end(), std::make_pair(source, target));
}
bool AiUnitModeAvailable(const CUnitType &source, const CUnitType &target)
{
	// Instant upgrades refund their cost on placement failure. Restrict mode
	// changes to identical footprints so a failed order cannot duplicate funds.
	return source.Slot >= 0 && source.Slot <= std::numeric_limits<uint16_t>::max()
	    && target.Slot >= 0 && target.Slot <= std::numeric_limits<uint16_t>::max()
	    && AiUnitModeRegistered(static_cast<uint16_t>(source.Slot),
	                            static_cast<uint16_t>(target.Slot))
	    && source.FieldFlags == target.FieldFlags && source.MovementMask == target.MovementMask
	    && source.TileHeight == target.TileHeight && source.TileWidth == target.TileWidth;
}

const std::vector<std::pair<uint16_t, uint16_t>> &AiRegisteredUnitModes()
{
	return AiUnitModes;
}
void AiClearRegisteredUnitModes()
{
	AiUnitModes.clear();
}

// Unlike CPlayer::CheckLimits, this preflight must not notify or play sounds
// merely because a stale network decision is being rejected.
bool AiBatchCanAffordType(const CPlayer &player, const CUnitType &type)
{
	const int units = player.GetUnitCount();
	const int demand = type.Stats[player.Index].Variables[DEMAND_INDEX].Value;
	return !(type.Building && player.NumBuildings >= player.BuildingLimit)
	    && !(!type.Building && units - player.NumBuildings >= player.UnitLimit)
	    && !(demand && player.Demand + demand > player.Supply) && units < player.TotalUnitLimit
	    && player.GetUnitTotalCount(type) < player.Allow.Units[type.Slot]
	    && !player.CheckCosts(type.Stats[player.Index].Costs, false);
}
namespace
{
static CUnit *AiBatchUnit(uint16_t slot)
{
	if (slot >= UnitManager->GetUsedSlotCount()) {
		return nullptr;
	}
	CUnit &unit = UnitManager->GetSlotUnit(slot);
	return !unit.Released && unit.Type && unit.Player && unit.IsAliveOnMap() ? &unit : nullptr;
}

static bool AiBatchProducer(const std::vector<std::vector<CUnitType *>> &table,
                            size_t index,
                            const CUnitType *actorType)
{
	return index < table.size() && ranges::find(table[index], actorType) != table[index].end();
}

static bool AiBatchValidPrimitive(const AiCommandPrimitive &command, const CPlayer &player)
{
	CUnit *actor = AiBatchUnit(command.actor);
	if (!actor || actor->Player != &player) {
		return false;
	}
	const auto position = Vec2i(command.x, command.y);
	switch (command.verb) {
		case AiCommandVerb::Stop:
		case AiCommandVerb::StandGround: return true;
		case AiCommandVerb::CancelBuild: return actor->CurrentAction() == UnitAction::Built;
		case AiCommandVerb::CancelResearch: return actor->CurrentAction() == UnitAction::Research;
		case AiCommandVerb::CancelUpgradeTo: return actor->CurrentAction() == UnitAction::UpgradeTo;
		case AiCommandVerb::CancelTraining:
			return !actor->Orders.empty() && actor->Orders[0]->Action == UnitAction::Train;
		case AiCommandVerb::Attack:
		case AiCommandVerb::Resource:
		case AiCommandVerb::Repair:
		case AiCommandVerb::Follow:
		case AiCommandVerb::Board:
		case AiCommandVerb::ReturnGoods:
		{
			CUnit *target = AiBatchUnit(command.target);
			if (!target) {
				return false;
			}
			switch (command.verb) {
				case AiCommandVerb::Attack:
					return actor->Type->CanAttack && target->IsEnemy(player)
					    && CanTarget(*actor->Type, *target->Type);
				case AiCommandVerb::Resource:
				{
					const int resource = target->Type->GivesResource;
					return (actor->Type->Building || actor->Type->BoolFlag[HARVESTER_INDEX].value)
					    && resource > 0 && resource < MaxCosts
					    && actor->Type->ResInfo[resource] != nullptr;
				}
				case AiCommandVerb::Repair:
					return target->Player == &player && actor->Type->RepairRange > 0
					    && target->Type->RepairHP > 0
					    && target->Variable[HP_INDEX].Value < target->Variable[HP_INDEX].Max;
				case AiCommandVerb::Follow: return actor->CanMove();
				case AiCommandVerb::Board:
					return actor->CanMove() && target->Player == &player
					    && CanTransport(*target, *actor);
				case AiCommandVerb::ReturnGoods:
					return (actor->Type->Building || actor->Type->BoolFlag[HARVESTER_INDEX].value)
					    && target->Player == &player && actor->ResourcesHeld > 0
					    && actor->CurrentResource > 0 && actor->CurrentResource < MaxCosts
					    && target->Type->CanStore[actor->CurrentResource] > 0;
				default: return false;
			}
		}
		case AiCommandVerb::ResourceLocation:
		{
			if (!Map.Info.IsPointOnMap(position)
			    || (!actor->Type->Building && !actor->Type->BoolFlag[HARVESTER_INDEX].value)) {
				return false;
			}
			const CMapField *field = Map.Field(position);
			const int resource = field->Cost4OnMap() ? Cost4
			                   : field->Cost5OnMap() ? Cost5
			                   : field->Cost6OnMap() ? Cost6
			                                         : WoodCost;
			return actor->Type->ResInfo[resource]
			    && actor->Type->ResInfo[resource]->TerrainHarvester;
		}
		case AiCommandVerb::Move:
		case AiCommandVerb::Explore:
		case AiCommandVerb::Patrol: return actor->CanMove() && Map.Info.IsPointOnMap(position);
		case AiCommandVerb::AttackGround:
			return actor->Type->CanAttack && Map.Info.IsPointOnMap(position);
		case AiCommandVerb::Unload:
			return actor->Type->CanTransport() && actor->BoardCount > 0
			    && Map.Info.IsPointOnMap(position);
		case AiCommandVerb::CastPosition:
		case AiCommandVerb::CastUnit:
		case AiCommandVerb::CastSelf:
		case AiCommandVerb::CastAuto:
		{
			if (command.target >= SpellTypeTable.size() || !SpellTypeTable[command.target]) {
				return false;
			}
			const SpellType &spell = *SpellTypeTable[command.target];
			if (spell.Slot >= actor->Type->CanCastSpell.size()
			    || !actor->Type->CanCastSpell[spell.Slot] || !SpellIsAvailable(player, spell.Slot)
			    || actor->Variable[MANA_INDEX].Value < spell.ManaCost
			    || player.CheckCosts(spell.Costs, false)
			    || (spell.Slot < actor->SpellCoolDownTimers.size()
			        && actor->SpellCoolDownTimers[spell.Slot])) {
				return false;
			}
			if (command.verb == AiCommandVerb::CastAuto) {
				return (player.AiEnabled && spell.AICast) || spell.AutoCast;
			}
			if (command.verb == AiCommandVerb::CastUnit) {
				CUnit *target = AiBatchUnit(command.x);
				return spell.Target == ETarget::Unit && target
				    && CanCastSpell(*actor, spell, target, target->tilePos);
			}
			if (command.verb == AiCommandVerb::CastSelf) {
				return spell.Target == ETarget::Self
				    && CanCastSpell(*actor, spell, actor, actor->tilePos);
			}
			return spell.Target == ETarget::Position && Map.Info.IsPointOnMap(position)
			    && CanCastSpell(*actor, spell, nullptr, position);
		}
		case AiCommandVerb::BuildAt:
		case AiCommandVerb::Train:
		{
			const auto &types = getUnitTypes();
			if (command.target >= types.size() || !types[command.target]) {
				return false;
			}
			const CUnitType &type = *types[command.target];
			if ((!actor->IsIdle()
			     && (command.verb != AiCommandVerb::BuildAt
			         || actor->CurrentAction() != UnitAction::Resource))
			    || !CheckDependByType(player, type) || !AiBatchCanAffordType(player, type)) {
				return false;
			}
			if (command.verb == AiCommandVerb::Train) {
				return !type.Building && AiBatchProducer(AiHelpers.Train(), type.Slot, actor->Type);
			}
			return type.Building && AiBatchProducer(AiHelpers.Build(), type.Slot, actor->Type)
			    && Map.Info.IsPointOnMap(position)
			    && CanBuildUnitType(actor, type, position, 0).has_value();
		}
		case AiCommandVerb::UpgradeTo:
		{
			const auto &types = getUnitTypes();
			if (command.target >= types.size() || !types[command.target] || !actor->IsIdle()) {
				return false;
			}
			const CUnitType &type = *types[command.target];
			return AiBatchProducer(AiHelpers.Upgrade(), type.Slot, actor->Type)
			    && CheckDependByType(player, type) && !player.CheckUnitType(type)
			    && !player.CheckCosts(type.Stats[player.Index].Costs, false);
		}
		case AiCommandVerb::Research:
		{
			if (command.target >= AllUpgrades.size() || !AllUpgrades[command.target]
			    || !actor->IsIdle()) {
				return false;
			}
			const CUpgrade &upgrade = *AllUpgrades[command.target];
			return CheckDependByIdent(player, upgrade.Ident)
			    && !player.CheckCosts(upgrade.Costs, false)
			    && (AiBatchProducer(AiHelpers.Research(), command.target, actor->Type)
			        || AiBatchProducer(AiHelpers.SingleResearch(), command.target, actor->Type));
		}
		case AiCommandVerb::UnitMode:
		{
			const auto &types = getUnitTypes();
			return command.target < types.size() && types[command.target]
			    && AiUnitModeAvailable(*actor->Type, *types[command.target]);
		}
		case AiCommandVerb::Build: return false; // Resolved into BuildAt before publication.
	}
	return false;
}

} // namespace

bool CanExecuteAiCommandBatch(const AiCommandBatch &batch)
{
	if (batch.player >= NumPlayers || Players[batch.player].Type != PlayerTypes::PlayerComputer
	    || batch.commands.empty() || batch.commands.size() > AiCommandBatch::MaxCommands) {
		return false;
	}
	const CPlayer &player = Players[batch.player];
	if (batch.commands.size() > 1) {
		// Orders on different actors cannot consume each other's resources or
		// invalidate later orders. Economy and spell actions remain singletons.
		for (size_t i = 0; i < batch.commands.size(); ++i) {
			const AiCommandPrimitive &command = batch.commands[i];
			if (command.verb != AiCommandVerb::Move && command.verb != AiCommandVerb::Attack) {
				return false;
			}
			for (size_t earlier = 0; earlier < i; ++earlier) {
				if (batch.commands[earlier].actor == command.actor) {
					return false;
				}
			}
		}
	}
	for (const AiCommandPrimitive &command : batch.commands) {
		if (!AiBatchValidPrimitive(command, player)) {
			return false;
		}
	}
	return true;
}

bool ExecuteAiCommandBatch(const AiCommandBatch &batch)
{
	if (!CanExecuteAiCommandBatch(batch)) {
		return false;
	}
	CommandLogAiBatch(batch);
	for (const AiCommandPrimitive &command : batch.commands) {
		CUnit &actor = UnitManager->GetSlotUnit(command.actor);
		const Vec2i position(command.x, command.y);
		switch (command.verb) {
			case AiCommandVerb::Stop: CommandStopUnit(actor); break;
			case AiCommandVerb::StandGround: CommandStandGround(actor, EFlushMode::On); break;
			case AiCommandVerb::Explore: CommandMove(actor, position, EFlushMode::On); break;
			case AiCommandVerb::Attack:
			{
				CUnit &target = UnitManager->GetSlotUnit(command.target);
				CommandAttack(actor, target.tilePos, &target, EFlushMode::On);
				break;
			}
			case AiCommandVerb::Follow:
				CommandFollow(actor, UnitManager->GetSlotUnit(command.target), EFlushMode::On);
				break;
			case AiCommandVerb::Board:
				CommandBoard(actor, UnitManager->GetSlotUnit(command.target), EFlushMode::On);
				break;
			case AiCommandVerb::ReturnGoods:
				CommandReturnGoods(
					actor, &UnitManager->GetSlotUnit(command.target), EFlushMode::On);
				break;
			case AiCommandVerb::Resource:
				CommandResource(actor, UnitManager->GetSlotUnit(command.target), EFlushMode::On);
				break;
			case AiCommandVerb::Repair:
			{
				CUnit &target = UnitManager->GetSlotUnit(command.target);
				CommandRepair(actor, target.tilePos, &target, EFlushMode::On);
				break;
			}
			case AiCommandVerb::ResourceLocation:
				CommandResourceLoc(actor, position, EFlushMode::On);
				break;
			case AiCommandVerb::Move: CommandMove(actor, position, EFlushMode::On); break;
			case AiCommandVerb::Patrol: CommandPatrolUnit(actor, position, EFlushMode::On); break;
			case AiCommandVerb::AttackGround:
				CommandAttackGround(actor, position, EFlushMode::On);
				break;
			case AiCommandVerb::Unload:
				CommandUnload(actor, position, nullptr, EFlushMode::On);
				break;
			case AiCommandVerb::CastUnit:
			{
				CUnit &target = UnitManager->GetSlotUnit(command.x);
				CommandSpellCast(actor,
				                 target.tilePos,
				                 &target,
				                 *SpellTypeTable[command.target],
				                 EFlushMode::On,
				                 false);
				break;
			}
			case AiCommandVerb::CastSelf:
				CommandSpellCast(actor,
				                 actor.tilePos,
				                 &actor,
				                 *SpellTypeTable[command.target],
				                 EFlushMode::On,
				                 false);
				break;
			case AiCommandVerb::CastPosition:
				CommandSpellCast(actor,
				                 position,
				                 nullptr,
				                 *SpellTypeTable[command.target],
				                 EFlushMode::On,
				                 false);
				break;
			case AiCommandVerb::BuildAt:
				CommandBuildBuilding(
					actor, position, *getUnitTypes()[command.target], EFlushMode::On);
				break;
			case AiCommandVerb::Train:
				CommandTrainUnit(actor, *getUnitTypes()[command.target], EFlushMode::On);
				break;
			case AiCommandVerb::UpgradeTo:
				CommandUpgradeTo(actor, *getUnitTypes()[command.target], EFlushMode::On);
				break;
			case AiCommandVerb::CancelBuild: CommandDismiss(actor); break;
			case AiCommandVerb::CancelResearch: CommandCancelResearch(actor); break;
			case AiCommandVerb::CancelUpgradeTo: CommandCancelUpgradeTo(actor); break;
			case AiCommandVerb::CancelTraining: CommandCancelTraining(actor, 0, nullptr); break;
			case AiCommandVerb::CastAuto:
				AutoCastSpell(actor, *SpellTypeTable[command.target]);
				break;
			case AiCommandVerb::Research:
				CommandResearch(actor, *AllUpgrades[command.target], EFlushMode::On);
				break;
			case AiCommandVerb::UnitMode:
			{
				CUnitType &type = *getUnitTypes()[command.target];
				// TransformUnit's instant upgrade charges the destination type. Refund it
				// before the command, as the UI mode callback does for fire-at-will.
				actor.Player->AddUnitType(type);
				CommandUpgradeTo(actor, type, EFlushMode::On, true);
				break;
			}
			case AiCommandVerb::Build: break; // Rejected by preflight.
		}
	}
	return true;
}

/**
** Send command: Unit stop.
**
** @param unit pointer to unit.
*/
void SendCommandStopUnit(CUnit &unit)
{
	if (IsReplayGame()) {
		CommandLog("stop", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
		CommandStopUnit(unit);
	} else {
		NetworkSendCommand(MessageCommandStop, unit, 0, 0, nullptr, 0, EFlushMode::On);
	}
}

/**
** Send command: Unit stand ground.
**
** @param unit     pointer to unit.
** @param flush    Flag flush all pending commands.
*/
void SendCommandStandGround(CUnit &unit, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("stand-ground", &unit, flush, -1, -1, nullptr, nullptr, -1);
		CommandStandGround(unit, flush);
	} else {
		NetworkSendCommand(MessageCommandStand, unit, 0, 0, nullptr, 0, flush);
	}
}

/**
** Send command: Defend some unit.
**
** @param unit    pointer to unit.
** @param dest    defend this unit.
** @param flush   Flag flush all pending commands.
*/
void SendCommandDefend(CUnit &unit, CUnit &dest, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("defend", &unit, flush, -1, -1, &dest, nullptr, -1);
		CommandDefend(unit, dest, flush);
	} else {
		NetworkSendCommand(MessageCommandDefend, unit, 0, 0, &dest, 0, flush);
	}
}

/**
** Send command: Follow unit to position.
**
** @param unit    pointer to unit.
** @param dest    follow this unit.
** @param flush   Flag flush all pending commands.
*/
void SendCommandFollow(CUnit &unit, CUnit &dest, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("follow", &unit, flush, -1, -1, &dest, nullptr, -1);
		CommandFollow(unit, dest, flush);
	} else {
		NetworkSendCommand(MessageCommandFollow, unit, 0, 0, &dest, 0, flush);
	}
}

/**
** Send command: Move unit to position.
**
** @param unit    pointer to unit.
** @param pos     map tile position to move to.
** @param flush   Flag flush all pending commands.
*/
void SendCommandMove(CUnit &unit, const Vec2i &pos, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("move", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
		CommandMove(unit, pos, flush);
	} else {
		NetworkSendCommand(MessageCommandMove, unit, pos.x, pos.y, nullptr, 0, flush);
	}
}

/**
** Send command: Unit repair.
**
** @param unit    Pointer to unit.
** @param pos     map tile position to repair.
** @param dest    Unit to be repaired.
** @param flush   Flag flush all pending commands.
*/
void SendCommandRepair(CUnit &unit, const Vec2i &pos, CUnit *dest, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("repair", &unit, flush, pos.x, pos.y, dest, nullptr, -1);
		CommandRepair(unit, pos, dest, flush);
	} else {
		NetworkSendCommand(MessageCommandRepair, unit, pos.x, pos.y, dest, 0, flush);
	}
}

/**
** Send command: Unit auto repair.
**
** @param unit      pointer to unit.
** @param on        1 for auto repair on, 0 for off.
*/
void SendCommandAutoRepair(CUnit &unit, int on)
{
	if (IsReplayGame()) {
		CommandLog("auto-repair", &unit, EFlushMode::On, on, -1, nullptr, nullptr, 0);
		CommandAutoRepair(unit, on);
	} else {
		NetworkSendCommand(
			MessageCommandAutoRepair, unit, on, -1, nullptr, nullptr, EFlushMode::On);
	}
}

/**
** Send command: Unit attack unit or at position.
**
** @param unit     pointer to unit.
** @param pos      map tile position to attack.
** @param attack   or !=nullptr unit to be attacked.
** @param flush    Flag flush all pending commands.
*/
void SendCommandAttack(CUnit &unit, const Vec2i &pos, CUnit *attack, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("attack", &unit, flush, pos.x, pos.y, attack, nullptr, -1);
		CommandAttack(unit, pos, attack, flush);
	} else {
		NetworkSendCommand(MessageCommandAttack, unit, pos.x, pos.y, attack, 0, flush);
	}
}

/**
** Send command: Unit attack ground.
**
** @param unit     pointer to unit.
** @param pos      map tile position to fire on.
** @param flush    Flag flush all pending commands.
*/
void SendCommandAttackGround(CUnit &unit, const Vec2i &pos, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("attack-ground", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
		CommandAttackGround(unit, pos, flush);
	} else {
		NetworkSendCommand(MessageCommandGround, unit, pos.x, pos.y, nullptr, 0, flush);
	}
}

/**
** Send command: Unit patrol between current and position.
**
** @param unit     pointer to unit.
** @param pos      map tile position to patrol between.
** @param flush    Flag flush all pending commands.
*/
void SendCommandPatrol(CUnit &unit, const Vec2i &pos, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("patrol", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
		CommandPatrolUnit(unit, pos, flush);
	} else {
		NetworkSendCommand(MessageCommandPatrol, unit, pos.x, pos.y, nullptr, 0, flush);
	}
}

/**
** Send command: Unit board unit.
**
** @param unit     pointer to unit.
** @param dest     Destination to be boarded.
** @param flush    Flag flush all pending commands.
*/
void SendCommandBoard(CUnit &unit, CUnit &dest, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("board", &unit, flush, -1, -1, &dest, nullptr, -1);
		CommandBoard(unit, dest, flush);
	} else {
		NetworkSendCommand(MessageCommandBoard, unit, -1, -1, &dest, 0, flush);
	}
}

/**
** Send command: Unit unload unit.
**
** @param unit    pointer to unit.
** @param pos     map tile position of unload.
** @param what    Passagier to be unloaded.
** @param flush   Flag flush all pending commands.
*/
void SendCommandUnload(CUnit &unit, const Vec2i &pos, CUnit *what, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("unload", &unit, flush, pos.x, pos.y, what, nullptr, -1);
		CommandUnload(unit, pos, what, flush);
	} else {
		NetworkSendCommand(MessageCommandUnload, unit, pos.x, pos.y, what, 0, flush);
	}
}

/**
** Send command: Unit builds building at position.
**
** @param unit    pointer to unit.
** @param pos     map tile position of construction.
** @param what    pointer to unit-type of the building.
** @param flush   Flag flush all pending commands.
*/
void SendCommandBuildBuilding(CUnit &unit, const Vec2i &pos, CUnitType &what, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("build", &unit, flush, pos.x, pos.y, nullptr, what.Ident.c_str(), -1);
		CommandBuildBuilding(unit, pos, what, flush);
	} else {
		NetworkSendCommand(MessageCommandBuild, unit, pos.x, pos.y, nullptr, &what, flush);
	}
}

/**
** Send command: Unit explores the map.
**
** @param unit     pointer to unit.
** @param flush    Flag flush all pending commands.
*/
void SendCommandExplore(CUnit &unit, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("explore", &unit, flush, -1, -1, nullptr, nullptr, -1);
		CommandExplore(unit, flush);
	} else {
		NetworkSendCommand(MessageCommandExplore, unit, 0, 0, nullptr, 0, flush);
	}
}

/**
**  Send command: Cancel this building construction.
**
**  @param unit  pointer to unit.
*/
void SendCommandDismiss(CUnit &unit)
{
	// FIXME: currently unit and worker are same?
	if (IsReplayGame()) {
		CommandLog("dismiss", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
		CommandDismiss(unit);
	} else {
		NetworkSendCommand(MessageCommandDismiss, unit, 0, 0, nullptr, 0, EFlushMode::On);
	}
}

/**
**  Send command: Unit harvests a location (wood for now).
**
** @param unit     pointer to unit.
** @param pos      map tile position where to harvest.
** @param flush    Flag flush all pending commands.
*/
void SendCommandResourceLoc(CUnit &unit, const Vec2i &pos, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("resource-loc", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
		CommandResourceLoc(unit, pos, flush);
	} else {
		NetworkSendCommand(MessageCommandResourceLoc, unit, pos.x, pos.y, nullptr, 0, flush);
	}
}

/**
** Send command: Unit harvest resources
**
** @param unit    pointer to unit.
** @param dest    pointer to destination (oil-platform,gold mine).
** @param flush   Flag flush all pending commands.
*/
void SendCommandResource(CUnit &unit, CUnit &dest, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("resource", &unit, flush, -1, -1, &dest, nullptr, -1);
		CommandResource(unit, dest, flush);
	} else {
		NetworkSendCommand(MessageCommandResource, unit, 0, 0, &dest, 0, flush);
	}
}

/**
** Send command: Unit return goods.
**
** @param unit    pointer to unit.
** @param goal    pointer to destination of the goods. (nullptr=search best)
** @param flush   Flag flush all pending commands.
*/
void SendCommandReturnGoods(CUnit &unit, CUnit *goal, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("return", &unit, flush, -1, -1, goal, nullptr, -1);
		CommandReturnGoods(unit, goal, flush);
	} else {
		NetworkSendCommand(MessageCommandReturn, unit, 0, 0, goal, 0, flush);
	}
}

/**
** Send command: Building/unit train new unit.
**
** @param unit    pointer to unit.
** @param what    pointer to unit-type of the unit to be trained.
** @param flush   Flag flush all pending commands.
*/
void SendCommandTrainUnit(CUnit &unit, CUnitType &what, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("train", &unit, flush, -1, -1, nullptr, what.Ident.c_str(), -1);
		CommandTrainUnit(unit, what, flush);
	} else {
		NetworkSendCommand(MessageCommandTrain, unit, 0, 0, nullptr, &what, flush);
	}
}

/**
** Send command: Cancel training.
**
** @param unit    Pointer to unit.
** @param slot    Slot of training queue to cancel.
** @param type    Unit-type of unit to cancel.
*/
void SendCommandCancelTraining(CUnit &unit, int slot, const CUnitType *type)
{
	if (IsReplayGame()) {
		CommandLog("cancel-train",
		           &unit,
		           EFlushMode::On,
		           -1,
		           -1,
		           nullptr,
		           type ? type->Ident.c_str() : nullptr,
		           slot);
		CommandCancelTraining(unit, slot, type);
	} else {
		NetworkSendCommand(MessageCommandCancelTrain, unit, slot, 0, nullptr, type, EFlushMode::On);
	}
}

/**
** Send command: Building starts upgrading to.
**
** @param unit     pointer to unit.
** @param what     pointer to unit-type of the unit upgrade.
** @param flush    Flag flush all pending commands.
*/
void SendCommandUpgradeTo(CUnit &unit, CUnitType &what, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("upgrade-to", &unit, flush, -1, -1, nullptr, what.Ident.c_str(), -1);
		CommandUpgradeTo(unit, what, flush);
	} else {
		NetworkSendCommand(MessageCommandUpgrade, unit, 0, 0, nullptr, &what, flush);
	}
}

/**
** Send command: Cancel building upgrading to.
**
** @param unit  Pointer to unit.
*/
void SendCommandCancelUpgradeTo(CUnit &unit)
{
	if (IsReplayGame()) {
		CommandLog("cancel-upgrade-to", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
		CommandCancelUpgradeTo(unit);
	} else {
		NetworkSendCommand(
			MessageCommandCancelUpgrade, unit, 0, 0, nullptr, nullptr, EFlushMode::On);
	}
}

/**
** Send command: Building/unit research.
**
** @param unit     pointer to unit.
** @param what     research-type of the research.
** @param flush    Flag flush all pending commands.
*/
void SendCommandResearch(CUnit &unit, CUpgrade &what, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("research", &unit, flush, -1, -1, nullptr, what.Ident.c_str(), -1);
		CommandResearch(unit, what, flush);
	} else {
		NetworkSendCommand(MessageCommandResearch, unit, what.ID, 0, nullptr, nullptr, flush);
	}
}

/**
** Send command: Cancel Building/unit research.
**
** @param unit pointer to unit.
*/
void SendCommandCancelResearch(CUnit &unit)
{
	if (IsReplayGame()) {
		CommandLog("cancel-research", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
		CommandCancelResearch(unit);
	} else {
		NetworkSendCommand(
			MessageCommandCancelResearch, unit, 0, 0, nullptr, nullptr, EFlushMode::On);
	}
}

/**
** Send command: Unit spell cast on position/unit.
**
** @param unit      pointer to unit.
** @param pos       map tile position where to cast spell.
** @param dest      Cast spell on unit (if exist).
** @param spellid   Spell type id.
** @param flush     Flag flush all pending commands.
*/
void SendCommandSpellCast(CUnit &unit, const Vec2i &pos, CUnit *dest, int spellid, EFlushMode flush)
{
	if (IsReplayGame()) {
		CommandLog("spell-cast", &unit, flush, pos.x, pos.y, dest, nullptr, spellid);
		CommandSpellCast(unit, pos, dest, *SpellTypeTable[spellid], flush);
	} else {
		NetworkSendCommand(
			MessageCommandSpellCast + spellid, unit, pos.x, pos.y, dest, nullptr, flush);
	}
}

/**
** Send command: Unit auto spell cast.
**
** @param unit      pointer to unit.
** @param spellid   Spell type id.
** @param on        1 for auto cast on, 0 for off.
*/
void SendCommandAutoSpellCast(CUnit &unit, int spellid, int on)
{
	if (IsReplayGame()) {
		CommandLog("auto-spell-cast", &unit, EFlushMode::On, on, -1, nullptr, nullptr, spellid);
		CommandAutoSpellCast(unit, spellid, on);
	} else {
		NetworkSendCommand(
			MessageCommandSpellCast + spellid, unit, on, -1, nullptr, nullptr, EFlushMode::On);
	}
}

/**
** Send command: Diplomacy changed.
**
** @param player     Player which changes his state.
** @param state      New diplomacy state.
** @param opponent   Opponent.
*/
void SendCommandDiplomacy(int player, EDiplomacy state, int opponent)
{
	if (IsReplayGame()) {
		CommandLog("diplomacy",
		           nullptr,
		           EFlushMode::Off,
		           player,
		           opponent,
		           nullptr,
		           ToString(state).data(),
		           -1);
		CommandDiplomacy(player, state, opponent);
	} else {
		NetworkSendExtendedCommand(ExtendedMessageDiplomacy, -1, player, int(state), opponent, 0);
	}
}

/**
** Send command: Shared vision changed.
**
** @param player     Player which changes his state.
** @param state      New shared vision state.
** @param opponent   Opponent.
*/
void SendCommandSharedVision(int player, bool state, int opponent)
{
	if (IsReplayGame()) {
		if (state == false) {
			CommandLog(
				"shared-vision", nullptr, EFlushMode::Off, player, opponent, nullptr, "0", -1);
		} else {
			CommandLog(
				"shared-vision", nullptr, EFlushMode::Off, player, opponent, nullptr, "1", -1);
		}
		CommandSharedVision(player, state, opponent);
	} else {
		NetworkSendExtendedCommand(ExtendedMessageSharedVision, -1, player, state, opponent, 0);
	}
}

//@}

//----------------------------------------------------------------------------
// Parse the message, from the network.
//----------------------------------------------------------------------------

/**@name parse */
//@{

/**
** Execute a command (from network).
**
** @param msgnr    Network message type
** @param unum     Unit number (slot) that receive the command.
** @param x        optional X map position.
** @param y        optional y map position.
** @param dstnr    optional destination unit.
*/
void ExecCommand(
	unsigned char msgnr, UnitRef unum, unsigned short x, unsigned short y, UnitRef dstnr)
{
	CUnit &unit = UnitManager->GetSlotUnit(unum);
	const Vec2i pos(x, y);
	const int arg1 = x;
	const int arg2 = y;
	//
	// Check if unit is already killed?
	//
	if (unit.Destroyed) {
		DebugPrint(" destroyed unit skipping %d\n", UnitNumber(unit));
		return;
	}
	Assert(unit.Type);

	const EFlushMode flush = (msgnr & 0x80) ? EFlushMode::On : EFlushMode::Off;
	// Note: destroyed destination unit is handled by the action routines.

	switch (msgnr & 0x7F) {
		case MessageSync: return;
		case MessageQuit: return;
		case MessageChat: return;

		case MessageCommandStop:
			CommandLog("stop", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
			CommandStopUnit(unit);
			break;
		case MessageCommandStand:
			CommandLog("stand-ground", &unit, flush, -1, -1, nullptr, nullptr, -1);
			CommandStandGround(unit, flush);
			break;
		case MessageCommandDefend:
		{
			if (dstnr != (unsigned short) 0xFFFF) {
				CUnit &dest = UnitManager->GetSlotUnit(dstnr);
				Assert(dest.Type);
				CommandLog("defend", &unit, flush, -1, -1, &dest, nullptr, -1);
				CommandDefend(unit, dest, flush);
			}
			break;
		}
		case MessageCommandFollow:
		{
			if (dstnr != (unsigned short) 0xFFFF) {
				CUnit &dest = UnitManager->GetSlotUnit(dstnr);
				Assert(dest.Type);
				CommandLog("follow", &unit, flush, -1, -1, &dest, nullptr, -1);
				CommandFollow(unit, dest, flush);
			}
			break;
		}
		case MessageCommandMove:
			CommandLog("move", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
			CommandMove(unit, pos, flush);
			break;
		case MessageCommandRepair:
		{
			CUnit *dest = nullptr;
			if (dstnr != (unsigned short) 0xFFFF) {
				dest = &UnitManager->GetSlotUnit(dstnr);
				Assert(dest->Type);
			}
			CommandLog("repair", &unit, flush, pos.x, pos.y, dest, nullptr, -1);
			CommandRepair(unit, pos, dest, flush);
			break;
		}
		case MessageCommandAutoRepair:
			CommandLog("auto-repair", &unit, flush, arg1, arg2, nullptr, nullptr, 0);
			CommandAutoRepair(unit, arg1);
			break;
		case MessageCommandAttack:
		{
			CUnit *dest = nullptr;
			if (dstnr != (unsigned short) 0xFFFF) {
				dest = &UnitManager->GetSlotUnit(dstnr);
				Assert(dest->Type);
			}
			CommandLog("attack", &unit, flush, pos.x, pos.y, dest, nullptr, -1);
			CommandAttack(unit, pos, dest, flush);
			break;
		}
		case MessageCommandGround:
			CommandLog("attack-ground", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
			CommandAttackGround(unit, pos, flush);
			break;
		case MessageCommandPatrol:
			CommandLog("patrol", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
			CommandPatrolUnit(unit, pos, flush);
			break;
		case MessageCommandBoard:
		{
			if (dstnr != (unsigned short) 0xFFFF) {
				CUnit &dest = UnitManager->GetSlotUnit(dstnr);
				Assert(dest.Type);
				CommandLog("board", &unit, flush, arg1, arg2, &dest, nullptr, -1);
				CommandBoard(unit, dest, flush);
			}
			break;
		}
		case MessageCommandUnload:
		{
			CUnit *dest = nullptr;
			if (dstnr != (unsigned short) 0xFFFF) {
				dest = &UnitManager->GetSlotUnit(dstnr);
				Assert(dest->Type);
			}
			CommandLog("unload", &unit, flush, pos.x, pos.y, dest, nullptr, -1);
			CommandUnload(unit, pos, dest, flush);
			break;
		}
		case MessageCommandBuild:
			CommandLog("build",
			           &unit,
			           flush,
			           pos.x,
			           pos.y,
			           nullptr,
			           getUnitTypes()[dstnr]->Ident.c_str(),
			           -1);
			CommandBuildBuilding(unit, pos, *getUnitTypes()[dstnr], flush);
			break;
		case MessageCommandExplore:
			CommandLog("explore", &unit, flush, -1, -1, nullptr, nullptr, -1);
			CommandExplore(unit, flush);
			break;
		case MessageCommandDismiss:
			CommandLog("dismiss", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
			CommandDismiss(unit);
			break;
		case MessageCommandResourceLoc:
			CommandLog("resource-loc", &unit, flush, pos.x, pos.y, nullptr, nullptr, -1);
			CommandResourceLoc(unit, pos, flush);
			break;
		case MessageCommandResource:
		{
			if (dstnr != (unsigned short) 0xFFFF) {
				CUnit &dest = UnitManager->GetSlotUnit(dstnr);
				Assert(dest.Type);
				CommandLog("resource", &unit, flush, -1, -1, &dest, nullptr, -1);
				CommandResource(unit, dest, flush);
			}
			break;
		}
		case MessageCommandReturn:
		{
			CUnit *dest =
				(dstnr != (unsigned short) 0xFFFF) ? &UnitManager->GetSlotUnit(dstnr) : nullptr;
			CommandLog("return", &unit, flush, -1, -1, dest, nullptr, -1);
			CommandReturnGoods(unit, dest, flush);
			break;
		}
		case MessageCommandTrain:
			CommandLog(
				"train", &unit, flush, -1, -1, nullptr, getUnitTypes()[dstnr]->Ident.c_str(), -1);
			CommandTrainUnit(unit, *getUnitTypes()[dstnr], flush);
			break;
		case MessageCommandCancelTrain:
			// We need (short)x for the last slot -1
			if (dstnr != (unsigned short) 0xFFFF) {
				CommandLog("cancel-train",
				           &unit,
				           EFlushMode::On,
				           -1,
				           -1,
				           nullptr,
				           getUnitTypes()[dstnr]->Ident.c_str(),
				           (short) x);
				CommandCancelTraining(unit, (short) x, getUnitTypes()[dstnr]);
			} else {
				CommandLog(
					"cancel-train", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, (short) x);
				CommandCancelTraining(unit, (short) x, nullptr);
			}
			break;
		case MessageCommandUpgrade:
			CommandLog("upgrade-to",
			           &unit,
			           flush,
			           -1,
			           -1,
			           nullptr,
			           getUnitTypes()[dstnr]->Ident.c_str(),
			           -1);
			CommandUpgradeTo(unit, *getUnitTypes()[dstnr], flush);
			break;
		case MessageCommandCancelUpgrade:
			CommandLog("cancel-upgrade-to", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
			CommandCancelUpgradeTo(unit);
			break;
		case MessageCommandResearch:
			CommandLog(
				"research", &unit, flush, -1, -1, nullptr, AllUpgrades[arg1]->Ident.c_str(), -1);
			CommandResearch(unit, *AllUpgrades[arg1], flush);
			break;
		case MessageCommandCancelResearch:
			CommandLog("cancel-research", &unit, EFlushMode::On, -1, -1, nullptr, nullptr, -1);
			CommandCancelResearch(unit);
			break;
		default:
		{
			int id = (msgnr & 0x7f) - MessageCommandSpellCast;
			if (arg2 != (unsigned short) 0xFFFF) {
				CUnit *dest = nullptr;
				if (dstnr != (unsigned short) 0xFFFF) {
					dest = &UnitManager->GetSlotUnit(dstnr);
					Assert(dest->Type);
				}
				CommandLog("spell-cast", &unit, flush, pos.x, pos.y, dest, nullptr, id);
				CommandSpellCast(unit, pos, dest, *SpellTypeTable[id], flush);
			} else {
				CommandLog("auto-spell-cast", &unit, flush, arg1, -1, nullptr, nullptr, id);
				CommandAutoSpellCast(unit, id, arg1);
			}
			break;
		}
	}
}

/**
** Execute an extended command (from network).
**
** @param type     Network extended message type
** @param status   Bit 7 of message type
** @param arg1     Messe argument 1
** @param arg2     Messe argument 2
** @param arg3     Messe argument 3
** @param arg4     Messe argument 4
*/
void ExecExtendedCommand(unsigned char type,
                         int status,
                         unsigned char arg1,
                         unsigned short arg2,
                         unsigned short arg3,
                         unsigned short arg4)
{
	// Note: destroyed units are handled by the action routines.

	switch (type) {
		case ExtendedMessageDiplomacy:
		{
			const auto diplomacy = EDiplomacy(arg3);
			CommandLog("diplomacy",
			           nullptr,
			           EFlushMode::Off,
			           arg2,
			           arg4,
			           nullptr,
			           ToString(diplomacy).data(),
			           -1);
			CommandDiplomacy(arg2, diplomacy, arg4);
			break;
		}
		case ExtendedMessageSharedVision:
			if (arg3 == 0) {
				CommandLog("shared-vision", nullptr, EFlushMode::Off, arg2, arg4, nullptr, "0", -1);
			} else {
				CommandLog("shared-vision", nullptr, EFlushMode::Off, arg2, arg4, nullptr, "1", -1);
			}
			CommandSharedVision(arg2, arg3 ? true : false, arg4);
			break;
		case ExtendedMessageAutoTargetingDB:
			/// arg1: 0:true / 1:false
			if (arg1 == 0 || arg1 == 1) {
				GameSettings.SimplifiedAutoTargeting = arg1 ? true : false;
				/// CommandLog(...);
			} else {
				/// CommandLog(...);
			}
			break;
		case ExtendedMessageFieldOfViewDB:
		{
			/// arg1: 0:cShadowCasting / 1:cSimpleRadial
			FieldOfViewTypes fovType = arg1 == 0 ? FieldOfViewTypes::cShadowCasting
			                         : arg1 == 1 ? FieldOfViewTypes::cSimpleRadial
			                                     : FieldOfViewTypes::NumOfTypes;
			if (fovType < FieldOfViewTypes::NumOfTypes) {
				FieldOfView.SetType(fovType);
				/// CommandLog(...);
			} else {
				/// CommandLog(...);
			}
		} break;
		case ExtendedMessageMapFieldsOpacityDB:
			/// Arg2: Opaque fields flags
			FieldOfView.SetOpaqueFields(arg2);
			/// CommandLog(...);
			break;
		case ExtendedMessageRevealMapDB:
			Map.Reveal(static_cast<MapRevealModes>(arg1));
			/// CommandLog(...);
			break;
		case ExtendedMessageFogOfWarDB:
			/// arg1: enable/disable fog
			Map.NoFogOfWar = arg1 == 0;
			/// arg2: request for update
			if (arg2 != 0) {
				UpdateFogOfWarChange();
			}
			/// CommandLog(...);
			break;
		default:
			DebugPrint("Unknown extended message %u/%s %u %u %u %u\n",
			           type,
			           status ? "flush" : "-",
			           arg1,
			           arg2,
			           arg3,
			           arg4);
			break;
	}
}

//@}
