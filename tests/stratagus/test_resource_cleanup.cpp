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

#include <doctest.h>

// Engine utility headers define L as a macro; doctest must precede them.
#include "action/action_resource.h"
#include "actions.h"
#include "commands.h"
#include "stratagus.h"
#include "unit.h"

struct ResourceOrderTestAccess
{
	static void DropResource(COrder_Resource &order, CUnit &unit) { order.DropResource(unit); }

	static CUnit *Mine(COrder_Resource &order) { return order.Resource.Mine; }
};

namespace
{

void PrepareUnit(CUnit &unit, CUnitType &type, CPlayer &player)
{
	unit.Type = &type;
	unit.Player = &player;
	unit.Refs = 1;
	unit.Orders.push_back(COrder::NewActionStill());
}

} // namespace

TEST_CASE("Resource order destructor deassigns live mine workers")
{
	CPlayer player;
	player.Index = 0;
	CUnitType workerType;
	CUnitType mineType;
	mineType.TileWidth = 1;
	mineType.TileHeight = 1;
	mineType.GivesResource = GoldCost;
	CUnit worker;
	CUnit mine;
	PrepareUnit(worker, workerType, player);
	PrepareUnit(mine, mineType, player);

	{
		auto order = COrder::NewActionResource(worker, mine);
		worker.AssignWorkerToMine(mine);

		REQUIRE(mine.Resource.AssignedWorkers.size() == 1);
		CHECK(mine.Resource.AssignedWorkers.front() == &worker);
		CHECK(worker.Refs == 3);
		CHECK(mine.Refs == 3);
	}

	CHECK(mine.Resource.AssignedWorkers.empty());
	CHECK(worker.Refs == 1);
	CHECK(mine.Refs == 1);
}

TEST_CASE("Pending resource orders distinguish workers before they carry anything")
{
	CPlayer player;
	player.Index = 0;
	CUnitType workerType;
	workerType.BoolFlag.resize(HARVESTER_INDEX + 1);
	workerType.BoolFlag[HARVESTER_INDEX].value = true;
	CUnitType goldMineType;
	CUnitType woodSourceType;
	goldMineType.GivesResource = GoldCost;
	woodSourceType.GivesResource = WoodCost;
	CUnit goldWorker;
	CUnit woodWorker;
	CUnit goldMine;
	CUnit woodSource;
	PrepareUnit(goldWorker, workerType, player);
	PrepareUnit(woodWorker, workerType, player);
	PrepareUnit(goldMine, goldMineType, player);
	PrepareUnit(woodSource, woodSourceType, player);

	CommandResource(goldWorker, goldMine, EFlushMode::On);
	CommandResource(woodWorker, woodSource, EFlushMode::On);
	REQUIRE(goldWorker.Orders.size() == 2);
	REQUIRE(woodWorker.Orders.size() == 2);
	CHECK(goldWorker.CurrentOrder()->Finished);
	CHECK(woodWorker.CurrentOrder()->Finished);

	CHECK(goldWorker.CurrentResource == 0);
	CHECK(woodWorker.CurrentResource == 0);
	CHECK(goldWorker.ResourcesHeld == 0);
	CHECK(woodWorker.ResourcesHeld == 0);
	CHECK(
		static_cast<const COrder_Resource &>(*goldWorker.CurrentPendingOrder()).GetCurrentResource()
		== GoldCost);
	CHECK(
		static_cast<const COrder_Resource &>(*woodWorker.CurrentPendingOrder()).GetCurrentResource()
		== WoodCost);

	CUnit queuedWorker;
	PrepareUnit(queuedWorker, workerType, player);
	CommandResource(queuedWorker, goldMine, EFlushMode::Off);
	REQUIRE(queuedWorker.Orders.size() == 2);
	CHECK(queuedWorker.CurrentPendingOrder()->Action == UnitAction::Still);
	queuedWorker.Orders.clear();

	goldWorker.Orders.clear();
	woodWorker.Orders.clear();
}

TEST_CASE("Dropping carried resources clears mine assignment")
{
	CPlayer player;
	player.Index = 0;
	CUnitType workerType;
	CUnitType mineType;
	auto goldInfo = std::make_unique<ResourceInfo>();
	goldInfo->TerrainHarvester = false;
	workerType.ResInfo[GoldCost] = std::move(goldInfo);
	mineType.TileWidth = 1;
	mineType.TileHeight = 1;
	mineType.GivesResource = GoldCost;
	CUnit worker;
	CUnit mine;
	PrepareUnit(worker, workerType, player);
	PrepareUnit(mine, mineType, player);

	auto baseOrder = COrder::NewActionResource(worker, mine);
	auto &order = static_cast<COrder_Resource &>(*baseOrder);
	worker.AssignWorkerToMine(mine);
	worker.CurrentResource = GoldCost;
	worker.ResourcesHeld = 100;

	ResourceOrderTestAccess::DropResource(order, worker);

	CHECK(worker.CurrentResource == 0);
	CHECK(worker.ResourcesHeld == 0);
	CHECK(mine.Resource.AssignedWorkers.empty());
	CHECK(ResourceOrderTestAccess::Mine(order) == nullptr);
	CHECK(worker.Refs == 2);
	CHECK(mine.Refs == 2);
}
