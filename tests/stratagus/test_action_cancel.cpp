#include <chrono>
#include <doctest.h>
#include <fstream>
#include <iterator>
#include <string>

// Engine utility headers define L as a macro; doctest must precede them.
#include "action/action_train.h"
#include "actions.h"
#include "ai.h"
#include "animation.h"
#include "commands.h"
#include "iolib.h"
#include "player.h"
#include "script.h"
#include "unit.h"
#include "unittype.h"
#include "upgrade_structs.h"

namespace
{
struct DiagnosticsFixture
{
	DiagnosticsFixture()
	{
		InitLua();
		AiCclRegister();
		AiExecutionDiagnosticsEnabled = true;
	}

	~DiagnosticsFixture()
	{
		AiResetExecutionDiagnostics();
		lua_close(Lua);
		Lua = nullptr;
	}
};

void Prepare(CUnit &unit, CUnitType &type, CPlayer &player)
{
	player.Index = 0;
	player.Resources[GoldCost] = 1000;
	player.Resources[WoodCost] = 500;
	player.MaxResources[GoldCost] = -1;
	player.MaxResources[WoodCost] = -1;
	unit.Type = &type;
	unit.Player = &player;
	unit.Refs = 1;
	unit.Orders.push_back(COrder::NewActionStill());
}

int DrainCount()
{
	lua_getglobal(Lua, "AiDrainExecutionDiagnostics");
	REQUIRE(lua_pcall(Lua, 0, 1, 0) == 0);
	const int count = static_cast<int>(lua_rawlen(Lua, -1));
	lua_pop(Lua, 1);
	return count;
}

void CheckReceipt(const char *kind, const char *ident, int progress, int gold, int wood)
{
	lua_getglobal(Lua, "AiDrainExecutionDiagnostics");
	REQUIRE(lua_pcall(Lua, 0, 1, 0) == 0);
	REQUIRE(lua_rawlen(Lua, -1) == 1);
	lua_rawgeti(Lua, -1, 1);
	lua_getfield(Lua, -1, "kind");
	CHECK(std::string(lua_tostring(Lua, -1)) == kind);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "ident");
	CHECK(std::string(lua_tostring(Lua, -1)) == ident);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "actor");
	CHECK(lua_tointeger(Lua, -1) == -1); // Stack fixture has no allocated unit slot.
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "owner");
	CHECK(lua_tointeger(Lua, -1) == 0);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "progress");
	CHECK(lua_tointeger(Lua, -1) == progress);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "refund_gold");
	CHECK(lua_tointeger(Lua, -1) == gold);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "refund_wood");
	CHECK(lua_tointeger(Lua, -1) == wood);
	lua_pop(Lua, 1);
	lua_getfield(Lua, -1, "cycle");
	CHECK(lua_isnumber(Lua, -1));
	lua_pop(Lua, 3);
}

void SetTrainTicks(CUnit &unit, int ticks)
{
	lua_createtable(Lua, 2, 0);
	lua_pushliteral(Lua, "ticks");
	lua_rawseti(Lua, -2, 1);
	lua_pushinteger(Lua, ticks);
	lua_rawseti(Lua, -2, 2);
	int index = 0;
	CHECK(unit.CurrentOrder()->ParseSpecificData(Lua, index, "ticks", unit));
	lua_pop(Lua, 1);
}
} // namespace

TEST_CASE("Paid active training cancellation refunds and emits its native receipt")
{
	DiagnosticsFixture diagnostics;
	CPlayer player;
	CUnitType trainerType;
	CUnitType recruitType;
	recruitType.Ident = "unit-recruit";
	recruitType.Stats[0].Costs[GoldCost] = 120;
	recruitType.Stats[0].Costs[WoodCost] = 40;
	recruitType.Stats[0].Costs[TimeCost] = 100;
	CUnit trainer;
	Prepare(trainer, trainerType, player);
	trainer.Orders[0] = COrder::NewActionTrain(trainer, recruitType);
	CHECK(player.GetResource(GoldCost, EStoreType::Both) == 880);
	CHECK(player.GetResource(WoodCost, EStoreType::Both) == 460);
	SetTrainTicks(trainer, 7);
	CommandCancelTraining(trainer, 0, nullptr);
	CHECK(trainer.CurrentAction() != UnitAction::Train);
	CHECK(player.GetResource(GoldCost, EStoreType::Both) == 1000);
	CHECK(player.GetResource(WoodCost, EStoreType::Both) == 500);
	CheckReceipt("training-cancelled", "unit-recruit", 7, 120, 40);
	CommandCancelTraining(trainer, 0, nullptr);
	CHECK(DrainCount() == 0);
}

TEST_CASE("Training without active progress or after completion has no cancellation receipt")
{
	DiagnosticsFixture diagnostics;
	CPlayer player;
	CUnitType trainerType;
	CUnitType recruitType;
	recruitType.Stats[0].Costs[GoldCost] = 120;
	CUnit trainer;
	Prepare(trainer, trainerType, player);
	CommandCancelTraining(trainer, 0, nullptr); // No job exists.
	CHECK(DrainCount() == 0);
	trainer.Orders[0] = COrder::NewActionTrain(trainer, recruitType);
	CommandCancelTraining(trainer, 0, nullptr); // Paid but never advanced.
	CHECK(DrainCount() == 0);
	trainer.Orders[0] = COrder::NewActionTrain(trainer, recruitType);
	SetTrainTicks(trainer, 7);
	trainer.CurrentOrder()->Finished = true; // Completed orders must not count.
	CommandCancelTraining(trainer, 0, nullptr);
	CHECK(DrainCount() == 0);
	trainer.Orders[0] = COrder::NewActionTrain(trainer, recruitType);
	SetTrainTicks(trainer, 7);
	AiExecutionDiagnosticsEnabled = false;
	CommandCancelTraining(trainer, 0, nullptr);
	CHECK(player.GetResource(GoldCost, EStoreType::Both) == 1000);
	CHECK(DrainCount() == 0);
}

TEST_CASE("Paid active research cancellation resets timer, refunds and emits its native receipt")
{
	DiagnosticsFixture diagnostics;
	CPlayer player;
	CUnitType researcherType;
	CUpgrade upgrade("upgrade-test");
	upgrade.Ident = "upgrade-test";
	upgrade.ID = 2;
	upgrade.Costs[GoldCost] = 150;
	upgrade.Costs[WoodCost] = 50;
	upgrade.Costs[TimeCost] = 100;
	CUnit researcher;
	Prepare(researcher, researcherType, player);
	researcher.Orders[0] = COrder::NewActionResearch(researcher, upgrade);
	CHECK(player.GetResource(GoldCost, EStoreType::Both) == 850);
	CHECK(player.GetResource(WoodCost, EStoreType::Both) == 450);
	player.UpgradeTimers.Upgrades[upgrade.ID] = 11;
	CommandCancelResearch(researcher);
	CHECK(researcher.CurrentAction() != UnitAction::Research);
	CHECK(player.UpgradeTimers.Upgrades[upgrade.ID] == 0);
	CHECK(player.GetResource(GoldCost, EStoreType::Both) == 1000);
	CHECK(player.GetResource(WoodCost, EStoreType::Both) == 500);
	CheckReceipt("research-cancelled", "upgrade-test", 11, 150, 50);
	CommandCancelResearch(researcher);
	CHECK(DrainCount() == 0);
}

TEST_CASE("Research without active progress or after completion has no cancellation receipt")
{
	DiagnosticsFixture diagnostics;
	CPlayer player;
	CUnitType researcherType;
	CUpgrade upgrade("upgrade-test");
	upgrade.ID = 2;
	upgrade.Costs[GoldCost] = 150;
	upgrade.Costs[TimeCost] = 100;
	CUnit researcher;
	Prepare(researcher, researcherType, player);
	CommandCancelResearch(researcher); // No job exists.
	CHECK(DrainCount() == 0);
	researcher.Orders[0] = COrder::NewActionResearch(researcher, upgrade);
	CommandCancelResearch(researcher); // Paid but never advanced.
	CHECK(DrainCount() == 0);
	researcher.Orders[0] = COrder::NewActionResearch(researcher, upgrade);
	player.UpgradeTimers.Upgrades[upgrade.ID] = 100;
	researcher.CurrentOrder()->Finished = true;
	CommandCancelResearch(researcher);
	CHECK(DrainCount() == 0);
	researcher.Orders[0] = COrder::NewActionResearch(researcher, upgrade);
	player.UpgradeTimers.Upgrades[upgrade.ID] = upgrade.Costs[TimeCost];
	CommandCancelResearch(researcher); // Another researcher completed the shared timer.
	CHECK(DrainCount() == 0);
}

static void CheckUpgradeOrderSaveRoundtrip(bool instant)
{
	struct OrderSaveFixture
	{
		fs::path path =
			fs::temp_directory_path()
			/ ("stratagus-upgrade-order-"
		       + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

		OrderSaveFixture() { InitLua(); }
		~OrderSaveFixture()
		{
			CleanUnitTypes();
			lua_close(Lua);
			Lua = nullptr;
			fs::remove(path);
		}
	} fixture;

	auto [sourcePtr, sourceExisting] = NewUnitTypeSlot("unit-test-mode-source");
	auto [destinationPtr, destinationExisting] = NewUnitTypeSlot("unit-test-mode-destination");
	REQUIRE_FALSE(sourceExisting);
	REQUIRE_FALSE(destinationExisting);
	CUnitType &source = *sourcePtr;
	CUnitType &destination = *destinationPtr;
	source.TileWidth = destination.TileWidth = 1;
	source.TileHeight = destination.TileHeight = 1;
	destination.Stats[0].Costs[TimeCost] = 120;
	const size_t variableCount = std::max<size_t>(
		UnitTypeVar.GetNumberVariable(), std::max(SIGHTRANGE_INDEX, UPGRADINGTO_INDEX) + 1);
	source.Stats[0].Variables.resize(variableCount);
	destination.Stats[0].Variables.resize(variableCount);
	CAnimations animations;
	source.Animations = &animations;

	CPlayer player;
	player.Index = 0;
	for (int &limit : player.MaxResources) {
		limit = -1;
	}
	player.UnitTypesCount[source.Slot] = 1;
	// A completed upgrade notifies the local player. Keep the test observer
	// separate from the upgrading player so notification stops before UI/map
	// handling, and restore the global even if an assertion throws.
	CPlayer observer;
	observer.Team = player.Team + 1;
	struct LocalPlayerGuard
	{
		CPlayer *previous = ThisPlayer;
		explicit LocalPlayerGuard(CPlayer &local) { ThisPlayer = &local; }
		~LocalPlayerGuard() { ThisPlayer = previous; }
	} localPlayer(observer);
	CUnit unit;
	unit.Type = &source;
	unit.Stats = &source.Stats[player.Index];
	unit.Player = &player;
	unit.Refs = 1;
	unit.Variable.resize(variableCount);
	unit.Orders.push_back(COrder::NewActionStill());

	if (instant) {
		CommandUpgradeTo(unit, destination, EFlushMode::On, true);
	} else {
		CommandUpgradeTo(unit, destination, EFlushMode::On);
		lua_createtable(Lua, 2, 0);
		lua_pushliteral(Lua, "ticks");
		lua_rawseti(Lua, -2, 1);
		lua_pushinteger(Lua, 7);
		lua_rawseti(Lua, -2, 2);
		int index = 0;
		REQUIRE(unit.CurrentPendingOrder()->ParseSpecificData(Lua, index, "ticks", unit));
		lua_pop(Lua, 1);
	}

	REQUIRE(unit.CurrentPendingOrder() != nullptr);
	{
		CFile saved;
		REQUIRE(saved.open(fixture.path.string().c_str(), CL_OPEN_WRITE) == 0);
		unit.CurrentPendingOrder()->Save(saved, unit);
		REQUIRE(saved.close() == 0);
	}
	std::ifstream input(fixture.path);
	REQUIRE(input.good());
	const std::string serialized((std::istreambuf_iterator<char>(input)),
	                             std::istreambuf_iterator<char>());
	const std::string chunk = "return " + serialized;
	REQUIRE(luaL_loadbuffer(Lua, chunk.data(), chunk.size(), "saved-order") == 0);
	REQUIRE(lua_pcall(Lua, 0, 1, 0) == 0);
	auto loaded = CclParseOrder(Lua, unit);
	lua_pop(Lua, 1);
	REQUIRE(loaded != nullptr);
	unit.Orders.clear();
	unit.Orders.push_back(std::move(loaded));
	unit.CurrentOrder()->UpdateUnitVariables(unit);
	CHECK(unit.Variable[UPGRADINGTO_INDEX].Value == (instant ? 0 : 7));
	// The current animation is already waiting, as it would be mid-game.
	unit.Anim.Wait = 2;
	unit.CurrentOrder()->Execute(unit);
	CHECK(unit.CurrentOrder()->Finished == instant);
	if (instant) {
		CHECK(unit.Type == &destination);
		CHECK(player.UnitTypesCount[destination.Slot] == 1);
	} else {
		CHECK(unit.Type == &source);
		CHECK(unit.Wait > 0);
	}
}

TEST_CASE("Saved instant unit-mode upgrade transforms on the next tick")
{
	CheckUpgradeOrderSaveRoundtrip(true);
}

TEST_CASE("Saved ordinary upgrade retains progress and duration")
{
	CheckUpgradeOrderSaveRoundtrip(false);
}
