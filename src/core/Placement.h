#pragma once
// «Автоматическое размещение» (F12): the components not locked are put where their connections are shortest, by
// TopoR's scheme — a force algorithm (each component at the weighted mean of what it is connected with), the area cut
// in two again and again with the components shared out between the halves, each iteration from the coordinates of the
// one before, the best variant kept (TopoR's help; Бессонов, Кноп, Лячек, Изв. СПбГЭТУ «ЛЭТИ» 2014 № 1). Beyond
// TopoR's: a chip goes with the two-pin parts that serve it, the components may turn by quarters, they keep the
// rules' clearances, the board's edge (in an area on the board) and the placement keepouts, and the crossings of the connections count with
// their length (Zhang et al., Cypress, ISPD 2025: they tell a routable placement better than the density does).
//
// What moves: the components not locked, with a connected pad, whose middle is in the area. The rest stand as they
// are, are kept clear of and pull. No component changes its side.
#include <atomic>
#include <functional>
#include <vector>

#include "core/Board.h"

namespace xr {

// Where the components stand, one of each per component of the board.
struct PlacementPoses {
  std::vector<Point> pos;
  std::vector<double> angle;
};

struct PlacementMeasure {
  double length = 0;  // of the connections, as net lines: the nets' trees over their pads, no routing considered, nm
  int crossings = 0;  // of connections of different nets that share a layer
  int faults = 0;     // components (of those that move) too near each other or the edge, off the board, in a keepout
};

struct PlacementState {
  PlacementPoses poses;
  PlacementMeasure measure;
  int round = 0;
};

struct PlacementOptions {
  BBox area;           // not valid: placementArea(); with nothing of the board in it, the edge does not count
  bool turn = true;    // by 90, 180, 270 degrees
  bool groups = true;  // the chips' two-pin parts stand at their chips
  double crossing = 4e6;  // a crossing is as bad as this much length, nm
  std::uint64_t seed = 1;
  int rounds = 0;      // 0: until cancelled or the time is out
  double seconds = 0;  // 0: no limit
  const std::atomic<bool>* cancel = nullptr;
  // The best so far, each time it is better and as each round ends; from the thread that called, one at a time.
  std::function<void(const PlacementState&)> progress;
};

struct PlacementResult {
  enum class Status { Ok, NoNets, NoneInArea, LockedInArea, AllLocked } status = Status::Ok;
  PlacementMeasure before;
  PlacementState best;  // never worse than the start: fewer faults, or as many and a lower cost
  int movable = 0;
  bool better = false;  // than the start
  bool cancelled = false;
};

// The rectangle round the board's outline; without one, round all the components.
BBox placementArea(const Board& b);
// The box of the component: its outline on the layers told to count, or what is drawn of it on the silk screen; and
// its pads.
BBox componentBody(const Board& b, int c);
// The components that would move, and why there are none.
std::vector<int> placementMovable(const Board& b, const BBox& area, PlacementResult::Status* why = nullptr);
PlacementMeasure measurePlacement(const Board& b, const BBox& area = {});

// The routing is not looked at (the caller has it removed: removeRoutingAndPours) and the board not changed.
PlacementResult placeComponents(const Board& b, const PlacementOptions& opt);

// All the routing goes, the locked too, and the pours: what the components are moved without.
void removeRoutingAndPours(Board& b);

PlacementPoses placementOf(const Board& b);
// Puts the components so; the pads, drawings and labels go along.
void applyPlacement(Board& b, const PlacementPoses& p);
// «Перенести все компоненты в область размещения»: those not locked whose middle is out of it go to the nearest free
// places in it. Returns how many went; the ones there is no place for stay.
int bringIntoArea(Board& b, const BBox& area);

}  // namespace xr
