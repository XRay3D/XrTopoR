#include "core/HiSpeed.h"

#include <set>

#include "core/Board.h"

namespace xr {

const Impedance* HiSpeed::impedance(std::string_view name) const {
  for (const Impedance& z : impedances)
    if (z.name == name) return &z;
  return nullptr;
}

const SignalCluster* HiSpeed::clusterOf(std::string_view signal) const {
  for (const SignalCluster& c : clusters)
    for (const Signal& s : c.signalList)
      if (s.name == signal) return &c;
  return nullptr;
}

int HiSpeed::diffSignal(std::string_view name) const {
  for (size_t i = 0; i < diffSignals.size(); ++i)
    if (diffSignals[i].name == name) return int(i);
  return -1;
}

std::vector<std::string> HiSpeed::netsOf(const ObjectSignal& o) const {
  std::vector<std::string> out;
  std::set<std::string> seenGroups;
  auto add = [&](auto&& self, const ObjectSignal& x) -> void {
    switch (x.kind) {
      case ObjectSignal::Kind::Signal:
        if (const SignalCluster* c = clusterOf(x.name)) out.insert(out.end(), c->nets.begin(), c->nets.end());
        break;
      case ObjectSignal::Kind::DiffSignal:
        if (int d = diffSignal(x.name); d >= 0) {
          self(self, {ObjectSignal::Kind::Signal, diffSignals[size_t(d)].signalA});
          self(self, {ObjectSignal::Kind::Signal, diffSignals[size_t(d)].signalB});
        }
        break;
      case ObjectSignal::Kind::SignalGroup:
        if (!seenGroups.insert(x.name).second) break;
        for (const SignalGroup& g : groups)
          if (g.name == x.name)
            for (const ObjectSignal& m : g.members) self(self, m);
        break;
    }
  };
  add(add, o);
  return out;
}

bool Board::pairRule(int pair, LayerId layer, Coord& width, Coord& gap) const {
  if (pair < 0 || pair >= int(hispeed.diffSignals.size()) || layer < 0 || layer >= LayerId(layers.size())) return false;
  const Impedance* z = hispeed.impedance(hispeed.diffSignals[size_t(pair)].impedance);
  if (!z) return false;
  const ImpedanceLayerRule* r = z->on(layers[size_t(layer)].name);
  if (!r) return false;
  width = r->width;
  gap = r->gap;
  return true;
}

int Board::zipPair(int zip) const {
  if (zip < 0 || zip >= int(zips.size())) return -1;
  const ZippedWire& z = zips[size_t(zip)];
  if (z.pair >= 0) return z.pair;
  for (int i = 0; i <= zip; ++i) {
    const ZippedWire& y = zips[size_t(i)];
    if (y.pair < 0 && std::minmax(y.netP, y.netN) == std::minmax(z.netP, z.netN)) return kZipPair + i;
  }
  return -1;
}

std::vector<int> Board::netPairsWithZips() const {
  std::vector<int> out = netPair;
  out.resize(nets.size(), -1);
  for (int i = 0; i < int(zips.size()); ++i)
    if (zips[size_t(i)].pair < 0)
      for (int n : {zips[size_t(i)].netP, zips[size_t(i)].netN})
        if (n >= 0 && n < int(out.size()) && out[size_t(n)] < 0) out[size_t(n)] = zipPair(i);
  return out;
}

void Board::removeZip(int z) {
  if (z < 0 || z >= int(zips.size())) return;
  zips.erase(zips.begin() + z);
  for (Track& t : tracks) {
    if (t.zip == z) t.zip = -1;
    else if (t.zip > z) --t.zip;
  }
}

void Board::removeSerpent(int s) {
  if (s < 0 || s >= int(serpents.size())) return;
  serpents.erase(serpents.begin() + s);
  auto fix = [&](Track& t) {
    if (t.serp == s) t.serp = -1;
    else if (t.serp > s) --t.serp;
  };
  for (Track& t : tracks) fix(t);
  for (ZippedWire& z : zips)
    for (Track& t : z.axis) fix(t);
}

}  // namespace xr
