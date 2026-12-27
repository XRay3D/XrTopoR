#pragma once
// «Автотрассировка» (F11), as in TopoR: the search for routing variants runs until stopped, each
// variant listed with its length, vias, violations and cost; one opens in the editor, any can be added
// to the project. Tabs «Цепи» (what to route) and «Настройки».
#include <QDialog>
#include <QFutureWatcher>
#include <atomic>
#include <functional>
#include <memory>

#include "gui/Document.h"
#include "router/topo/TopoRouter.h"

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QTableWidget;
class QTreeWidget;

namespace xr::gui::mcp {
class Tools;
}

namespace xr::gui {

struct RoutingVariant {
  QString name;
  std::vector<Track> tracks;
  std::vector<Via> vias;
  std::vector<Zone> zones;
  std::vector<ZippedWire> zips;     // of those tracks
  std::vector<Serpent> serpents;
  std::shared_ptr<const Board> base;  // the board it was found for
  double length = 0;  // nm
  int viaCount = 0, violations = 0, unrouted = 0, level = 0;
  bool buses = false;  // the buses laid first, each on one layer
  double seconds = 0;
};

class AutorouteWindow : public QDialog {
  Q_OBJECT
 public:
  explicit AutorouteWindow(Document* doc, QWidget* parent = nullptr);
  ~AutorouteWindow() override;

  // The project the variants are added to: its folder, and how to add a file.
  void setProjectHooks(std::function<QString()> dir, std::function<void(const QString&)> add);
  const std::vector<RoutingVariant>& variants() const { return variants_; }
  bool running() const { return running_; }
  // The board has been edited since the search started: a variant opened now takes the wires laid since away.
  bool boardChangedSince() const;

 public slots:
  void start();
  void stop();
  bool openInEditor(int variant, QString* error = nullptr);  // false: why, in `error` and the messages

 signals:
  void variantFound(int index);
  void finished();
  // What the router has laid so far, while «Показывать процесс трассировки» is on; null when it stops.
  void sketchChanged(std::shared_ptr<const xr::topo::RouteSketch> sketch);

 private:
  friend class mcp::Tools;  // sets the options of the window as the user would, and starts it
  void resetVariants();  // the design changed: earlier variants no longer apply
  void addVariant(RoutingVariant v);
  // The variant on a board that may have been edited since: its nets by their names, the areas as they are now. Not
  // possible when the pads, the outline or the keepouts it was routed among are other.
  std::expected<void, QString> applyVariant(Board& b, const RoutingVariant& v) const;
  void refreshTable();
  void fillNets();
  void setDefaults();
  topo::RouterOptions options(int strategy) const;
  QString saveVariant(const RoutingVariant& v);  // as a .fst next to the project; empty on failure
  void setRunning(bool on);

  Document* doc_;
  std::function<QString()> projectDir_;
  std::function<void(const QString&)> addToProject_;
  std::vector<RoutingVariant> variants_;
  bool running_ = false;
  bool hasBuses_ = false;  // the board has buses: the variants are searched with them and without, in turn
  std::shared_ptr<std::atomic<bool>> cancel_;
  QFutureWatcher<void>* watcher_ = nullptr;  // the run's, till its thread is done
  uint64_t baseRevision_ = 0;  // Document::revision as the run started
  int epoch_ = 0;  // the variants' set: a new one when they are reset (the board replaced); a run's of an older one go

  // «Варианты»
  QLabel* hint_;
  QCheckBox* showProcess_;
  QTableWidget* table_;
  QCheckBox* addOpened_;
  QDoubleSpinBox* viaWeight_;
  QLabel* operation_;
  QProgressBar* progress_;
  QPushButton* startButton_;
  QPushButton* stopButton_;
  QPushButton* openButton_;
  // «Цепи»
  QTreeWidget* nets_;
  // «Настройки»
  QRadioButton* shapeArcs_;
  QCheckBox* singleLayer_;
  QRadioButton* singleTop_;
  QCheckBox* keepRouting_;
  bool useFanouts_ = true;  // RouterOptions::useFanouts (no control in the window: set by the MCP tool)
  QSpinBox* passes_;
  QDoubleSpinBox* viaCost_;
  QSpinBox* optimize_;
  QCheckBox* pour_;
};

}  // namespace xr::gui
