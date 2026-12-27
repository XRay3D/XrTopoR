#pragma once
// Editable board document: the Board, its display settings, selection and the undo stack.
#include <QColor>
#include <QObject>
#include <QUndoStack>
#include <expected>
#include <memory>
#include <optional>
#include <vector>

#include "core/Connectivity.h"
#include "core/Delay.h"
#include "core/Serpents.h"
#include "core/Teardrops.h"
#include "drc/Drc.h"
#include "geom/Ranges.h"
#include "gui/Units.h"
#include "topo/Topology.h"

namespace xr::gui {

// «Фильтр выделения»: kinds of objects a click may select.
enum SelFilter : uint32_t {
  SelComponents = 1 << 0,
  SelPins = 1 << 1,
  SelCompDetails = 1 << 2,
  SelCoppers = 1 << 3,
  SelWires = 1 << 4,
  SelVias = 1 << 5,
  SelNetlines = 1 << 6,
  SelViolations = 1 << 7,
  SelTexts = 1 << 8,
  SelKeepouts = 1 << 9,
  SelBoard = 1 << 10,
  SelMechDetails = 1 << 11,
  SelAll = (1 << 12) - 1,
};

// Everything the user can edit, copied whole for undo (boards of this class are small enough).
struct EditSnapshot {
  std::vector<Component> components;
  std::vector<Pad> pads;
  std::vector<Track> tracks;
  std::vector<Via> vias;
  std::vector<Zone> zones;
  std::vector<Keepout> keepouts;
  std::vector<Text> texts;
  std::vector<Graphic> graphics;
  std::vector<std::vector<Vec2>> outline;
  std::vector<Net> nets;  // their flags (the flexible fixation) are edited too
  std::vector<Padstack> padstacks;
  std::vector<TextStyle> textStyles;
  std::vector<ZippedWire> zips;  // the differential pairs' zipped sections (their conductors are tracks)
  DesignSettings settings;       // labels, pad corners, the warnings shown: changed by their dialogs
  // What names nets and pins: a net taken out, pins swapped, a serpent made change these too, and the parameters'
  // dialog.
  std::vector<Serpent> serpents;
  HiSpeed hispeed;
  std::optional<DesignRules> rules;
  std::vector<char> placement;  // the layers' «учитывать при размещении» (the parameters' dialog)
  // What the rules compiled to: a design may have none of its own, only the classes and clearances its file gave.
  CompiledRules compiled;
  static EditSnapshot take(const Board& b) {
    std::vector<char> placement;
    for (const Layer& l : b.layers) placement.push_back(l.placement);
    return {b.components, b.pads, b.tracks, b.vias, b.zones, b.keepouts, b.texts, b.graphics, b.outline, b.nets,
            b.padstacks, b.textStyles, b.zips, b.settings, b.serpents, b.hispeed, b.rules, std::move(placement), b.compiledRules()};
  }
  void apply(Board& b) const {
    b.components = components;
    b.pads = pads;
    b.tracks = tracks;
    b.vias = vias;
    b.zones = zones;
    b.keepouts = keepouts;
    b.texts = texts;
    b.graphics = graphics;
    b.outline = outline;
    b.nets = nets;
    b.rebuildNetIndex();  // (nets taken out or put back: a name is looked up under its number of this state)
    b.padstacks = padstacks;
    b.textStyles = textStyles;
    b.settings = settings;
    b.zips = zips;
    b.serpents = serpents;
    b.hispeed = hispeed;
    b.rules = rules;
    for (size_t l = 0; l < b.layers.size() && l < placement.size(); ++l) b.layers[l].placement = placement[l];
    b.setCompiledRules(compiled);
  }
  // The compiled rules are other with this one: the nets' numbers or names, the rules or the signals differ.
  bool rulesDiffer(const EditSnapshot& o) const {
    return !r::equal(nets, o.nets, {}, &Net::name, &Net::name) || !(rules == o.rules) || !(hispeed == o.hispeed);
  }
};

// A line of the «Окно сообщений» besides the DRC and unrouted nets (program and procedure output).
struct LogMessage {
  enum class Kind { Info, Warning, Error } kind = Kind::Info;
  QString group;  // messages of one group are listed under one entry
  QString text;
};

class Document : public QObject {
  Q_OBJECT
 public:
  explicit Document(QObject* parent = nullptr);
  static constexpr int kUndoLimit = 300;  // steps of undo kept (each holds the parts of the board its edit changed)

  Board* board() const { return board_.get(); }
  bool hasBoard() const { return board_ != nullptr; }
  const QString& path() const { return path_; }
  void setPath(const QString& p);  // the open design's file is another now (saved as, renamed)
  void setBoard(std::unique_ptr<Board> b, const QString& path);
  QUndoStack* undoStack() { return &undo_; }

  Unit unit() const { return unit_; }
  void setUnit(Unit u);

  // Display settings of the board (saved with it in .fst). Call displayChanged() after editing them.
  DisplayControl& display() { return board_->display.value(); }
  const DisplayControl& display() const { return board_->display.value(); }
  void displayChanged() { emit layersChanged(); }
  // Visible copper/technical layer, with «Только активный слой» and the layer groups applied.
  bool layerVisible(LayerId l) const;
  QColor color(const std::string& name, uint32_t def) const;
  QColor layerColor(LayerId l) const;  // details colour of a layer

  uint32_t selectionFilter() const { return selFilter_; }
  void setSelectionFilter(uint32_t f);

  // The active layer: any of the «Слои» tab, a metal one or a mechanical or documenting one. It is drawn over
  // the others of its kind (a non-metal one over everything), and «Только активный слой» shows it alone.
  LayerId activeLayer() const { return activeLayer_; }
  void setActiveLayer(LayerId l);
  // The metal layer routing goes on: the active layer when it is a metal one, else the last metal one active.
  LayerId activeCopper() const { return activeCopper_; }

  // Derived data, rebuilt lazily after edits.
  const SpatialIndex& index();
  const Connectivity& connectivity();
  const std::vector<Teardrop>& teardrops();  // «Капельки» of the wires as they lie (core/Teardrops.h)
  void invalidate();  // call after any board edit (the index and the connections; the model follows commitEdit)
  // Counts the board's changes, another board opened among them: a work begun on a copy of the board may hand its
  // result back only while this is what it was then.
  quint64 revision() const { return revision_; }
  void invalidateModel() { topoStale_ = true; }
  bool topologyFresh() const { return topo_ && !topoStale_; }  // the model followed the edits (not to be built anew)  // a change the model cannot follow (the rules, the stack)
  // The model brought to the board as it is now from `was`, the board it matched (an edit, an undo): the vias and
  // pads moved, the wires of the changed tracks laid again; else, or when `follow` is false, stale (built anew
  // when asked for).
  void followModel(const EditSnapshot& was, bool follow = true);

  // The topological model of the board as it is (F5 and F7 work in it): the one a tool left when the
  // board has not changed since, else the file next to the board when that is fresh, else built from
  // the tracks. Gives the tracks and vias their ids.
  topo::Topology& topology();
  // A tool drew the board from this model: it is the board's now.
  void setTopology(std::unique_ptr<topo::Topology> t);
  void markTopologyFresh();  // the model matches the board as the tool left it
  // Writes the model next to the board file (the board's model: a tool's, the file's, or built).
  std::expected<void, std::string> saveTopologyFile(const QString& boardPath);

  // Selection
  // (references: a loop over them must not change the selection)
  const std::vector<ItemRef>& selectedItems() const { return selection_; }
  const std::vector<int>& selectedComponents() const { return selComponents_; }
  void setSelection(std::vector<ItemRef> items, std::vector<int> comps);
  void clearSelection() { setSelection({}, {}); }
  bool itemExists(ItemRef r) const;  // the item a reference names is there (its index within its list)
  void validateSelection();  // drops references to items that no longer exist (after undo/redo)
  // The nets lit on the board (a signal's nets «Подсветить», a net found, a message of a net): they go out with the
  // next change of the selection — a click in the open, Esc, another object picked (a selection made with a light
  // is made first).
  const std::vector<int>& highlightedNets() const { return highlightNets_; }
  void setHighlightedNet(int net);
  void setHighlightedNets(std::vector<int> nets);

  // DRC results
  const std::vector<DrcViolation>& drc() const { return drc_; }
  void setDrc(std::vector<DrcViolation> v);
  bool drcRun() const { return drcRun_; }
  // The delay rules the board does not keep (core/Delay.h), found when DRC was run.
  // What the serpents' areas meet (TopoR's 5042–5053), found with the DRC.
  const std::vector<SerpentConflict>& serpentConflicts() const { return serpentConflicts_; }
  const std::vector<DelayViolation>& delayViolations() const { return delays_; }  // DRC was run on this board (an empty result means «no violations»)
  void clearDrc();

  // Messages of procedures (load, autoroute, optimiser, …).
  const std::vector<LogMessage>& log() const { return log_; }
  void addLog(LogMessage m);
  void clearLog(const QString& group = {});  // empty: all

  // Edits: snapshot-based undo. Call begin, edit the board, then commit with a title.
  EditSnapshot beginEdit();
  // `markEdited`: tracks that are new or changed since `before` get Track::edited (F5 re-lays those
  // first); the shape computation itself commits without it.
  void commitEdit(const EditSnapshot& before, const QString& title, bool markEdited = true);

 signals:
  void boardReplaced();
  void aboutToEdit();  // beginEdit: what is held over the board (a paste in progress) is set down first
  void pathChanged();  // the same board under another path
  void boardChanged();
  void highlightChanged();  // the nets lit (the board's marks; the properties stay as they are)
  void selectionChanged();
  void layersChanged();
  void drcChanged();
  void unitChanged();
  void selectionFilterChanged();
  void logChanged();
  void appearanceChanged();  // a setting of the program that changes the picture, not the design (the copper's transparency)

 private:
  std::unique_ptr<Board> board_;
  quint64 revision_ = 0;
  QString path_;
  QUndoStack undo_;
  uint32_t selFilter_ = SelAll;
  LayerId activeLayer_ = 0;
  LayerId activeCopper_ = 0;
  Unit unit_ = Unit::Mm;
  std::optional<SpatialIndex> index_;
  std::optional<Connectivity> conn_;
  std::optional<std::vector<Teardrop>> drops_;
  std::unique_ptr<topo::Topology> topo_;
  bool topoStale_ = true;  // the model is not the board's (built anew when asked for)
  bool syncModelFrom(const EditSnapshot& was);
  std::vector<ItemRef> selection_;
  std::vector<int> selComponents_;
  std::vector<int> highlightNets_;
  std::vector<DrcViolation> drc_;
  std::vector<DelayViolation> delays_;
  std::vector<SerpentConflict> serpentConflicts_;
  bool drcRun_ = false;
  std::vector<LogMessage> log_;
};

}  // namespace xr::gui
