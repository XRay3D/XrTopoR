#pragma once
// The board as the autoplacement (core/Placement.h) sees it: the components as bodies in four turns, what each must
// keep from the others and from the edge, the nets as trees of straight links, the parts that belong to a chip. Made
// once, read by all the threads; a layout of it is the poses alone.
#include <cstdint>
#include <vector>

#include "core/Placement.h"

namespace xr::place {

// A convex piece of a component about its origin: the core's points and a radius round them.
struct Part {
  struct Face {
    Vec2 n;           // outward
    double most = 0;  // of the core's points along it
  };
  Polyline pts;
  double r = 0;
  std::vector<Face> faces;
  Vec2 mid;
  BBox box;                // with the radius
  std::uint8_t sides = 0;  // 1 the top, 2 the bottom
  bool body = false;       // the outline of the component on its side, not a lone pad
};

struct Body {
  std::vector<Part> parts;  // first those that can meet a component of the same side, `outer` of them; the rest are
  size_t outer = 0;         // the pads under it, on the other side
  BBox box, near;           // near: with half the room anything may want of it
  std::uint8_t sides = 0, own = 0;  // own: the component's side
};

struct Pose {
  Vec2 pos;
  int rot = 0;  // quarter turns from the angle the component had
  bool operator==(const Pose&) const = default;
};
using Layout = std::vector<Pose>;  // per component of the board

struct Pin {
  int comp = -1, k = -1;  // the pin's place in Model::Comp::pins
};

struct Model {
  struct Comp {
    bool moves = false;    // placed by us; else it stands where it is
    Pose start;
    Body body[4];
    std::vector<int> pins;              // pads of the board, those of the nets that count
    std::vector<Vec2> off[4];           // the pins about the origin
    std::vector<LayerMask> pinLayers;
    std::vector<int> nets;              // of those pins, each once
    std::vector<int> ties;              // into Model::ties
    std::vector<int> crew;              // of a chip: its parts, the first to stand at it first
    int chip = -1;                      // of a part: whose it is
    int chipPin = -1, ownPin = -1;      // ... by which pins (into `pins` of the chip and of the part)
    double halo = 0;                    // the room its wires want round the body
    Vec2 centre(int rot) const { return body[rot].box.center(); }
  };
  struct Net {
    std::vector<Pin> pins;
    double weight = 1;  // of its length in the cost
    bool crosses = true;
  };
  // A part held at a chip by a link the net's tree does not show: a decoupling capacitor on the supply nets.
  struct Tie {
    Pin a, b;
    double weight = 1;
  };

  const Board& board;
  PlacementOptions opt;
  BBox area;
  std::vector<Comp> comps;
  std::vector<int> movable;
  std::vector<Net> nets;
  std::vector<Tie> ties;
  double haloScale = 1;
  bool offBoard = false;  // the area has nothing of the board: its edge keeps nobody
  void setHaloScale(double s);
  double step = 1e5;       // the grid the components are put on
  double wire = 0, gap = 0;  // the usual width and clearance

  Model(const Board& b, const PlacementOptions& o, std::vector<int> movers);

  Vec2 pinAt(const Layout& l, Pin p) const { return l[size_t(p.comp)].pos + comps[size_t(p.comp)].off[l[size_t(p.comp)].rot][size_t(p.k)]; }
  Vec2 snap(Vec2 p) const { return {std::round(p.x / step) * step, std::round(p.y / step) * step}; }
  // The component stands in the pose within the area, on the board and off the keepouts.
  bool inPlace(int c, Pose p) const;
  // How much it lacks of being clear of the component o in its pose, with the room for the wires; `any`: whether it
  // does, some value above nought.
  double lacks(int c, Pose p, int o, Pose q, bool any = false) const;
  // Too far apart for that: most pairs.
  bool far(int c, Pose p, int o, Pose q) const {
    const Body &x = comps[size_t(c)].body[p.rot], &y = comps[size_t(o)].body[q.rot];
    const double dx = q.pos.x - p.pos.x, dy = q.pos.y - p.pos.y;
    return y.near.minX + dx > x.near.maxX || y.near.maxX + dx < x.near.minX || y.near.minY + dy > x.near.maxY || y.near.maxY + dy < x.near.minY ||
           !(x.sides & y.sides);
  }
  bool clear(int c, Pose p, int o, Pose q) const { return far(c, p, o, q) || lacks(c, p, o, q, true) == 0; }
  // In its place and clear of every component marked in `there` but those of `skip`.
  bool fits(int c, Pose p, const Layout& l, const std::vector<char>& there, const std::vector<int>* skip = nullptr) const;
  // How much of the box is board that no fixed component takes.
  double freeArea(const BBox& b) const;
  Layout start() const;
  PlacementPoses poses(const Layout& l) const;

 private:
  void makeBodies();
  void makeNets();
  void makeCrews();
  void makeHalos();
  void makeField();
  std::vector<float> required_;  // comps × comps: the rules' clearance
  double widest_ = 0;            // of them
  struct Side {
    Vec2 a, b;
    BBox box;
  };
  std::vector<Side> edge_;
  struct Barred {
    Shape shape;
    BBox box;
    std::uint8_t sides;
  };
  std::vector<Barred> barred_;
  // The distance to the edge (below nought off the board) at the nodes of a grid, and the free cells summed.
  double cell_ = 0;
  int nx_ = 0, ny_ = 0;
  std::vector<float> field_;
  std::vector<double> freeSum_;  // (nx + 1) × (ny + 1)
};

// The room between a chip's row of contacts and the parts standing across it in `tiers` rows, `parts` in all, so that
// every contact's wire gets out between the wires of its neighbours (Бессонов, Кноп, Лячек, Изв. СПбГЭТУ «ЛЭТИ» 2014
// № 1): d1 the wire, d2 the clearance, d3 a part's width.
double rowDistance(double d1, double d2, double d3, int tiers, int parts);

// A layout with the lengths and crossings of its nets kept up as components move.
class Score {
 public:
  Score(const Model& m, Layout l);
  const Layout& layout() const { return l_; }
  double cost() const { return cost_; }
  double length() const;     // of all the nets' trees, unweighted
  int crossings() const { return crossings_; }
  struct Move {
    int comp;
    Pose to;
  };
  // Makes the move when it changes the cost by no more than `most`.
  bool move(const std::vector<Move>& moves, double most);

 private:
  struct Link {
    Vec2 a, b;
    LayerMask layers;  // it can lie on without a via; 0: none
  };
  struct Tree {
    std::vector<Link> links;
    BBox box;
    double length = 0;
    int crossings = 0;  // with the links of the other nets
  };
  void grow(int net, Tree& t);
  static int crossingsOf(const Tree& a, const Tree& b);
  double tieLength(int tie) const;

  const Model& m_;
  Layout l_;
  std::vector<Tree> trees_;
  double cost_ = 0;
  int crossings_ = 0;
  // of the move being tried
  std::vector<int> nets_, ties_;
  std::vector<char> inMove_, tieIn_;
  std::vector<Tree> fresh_;
  std::vector<double> near_;
  std::vector<int> from_;
  std::vector<Vec2> at_;
  std::vector<LayerMask> on_;
  std::vector<int> others_;
};

}  // namespace xr::place
