#pragma once
// «Автоматическое размещение» (F12), as in TopoR: the components not locked go, until stopped, to where their
// connections are shorter; the best placement found is on the board all the while. Stopped, it may be continued or
// the auxiliary operations done; the area is a rectangle set and dragged on the board. A run is one step of undo.
#include <QDialog>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "core/Placement.h"
#include "gui/Document.h"

class QCheckBox;
class QLabel;
class QPushButton;
class QTimer;

namespace xr::gui {

class AutoplaceWindow : public QDialog {
  Q_OBJECT
 public:
  explicit AutoplaceWindow(Document* doc, QWidget* parent = nullptr);
  ~AutoplaceWindow() override;

  bool running() const { return watcher_ != nullptr; }
  const BBox& area() const { return area_; }  // not valid: none set
  void setOptions(bool turn, bool groups);
  // What the runs since the window opened (or the design did) have done: the lengths and crossings before and now.
  const PlacementMeasure& before() const { return before_; }
  const PlacementMeasure& now() const { return now_; }
  int rounds() const { return rounds_; }
  int movable() const { return movable_; }
  // The message shown: why it cannot start, what starting does, that it runs.
  QString message() const;

  // Asked before a run begins with its flag of cancelling: false, and it does not (another procedure runs).
  void setGate(std::function<bool(std::shared_ptr<std::atomic<bool>>, QFutureWatcherBase*)> gate) { gate_ = std::move(gate); }

 public slots:
  void setArea(const BBox& area);
  bool start(double seconds = 0);  // 0: until stopped; false: it cannot, message() says why
  void stop();
  void finishNow();      // stopped, waited for, and what it found settled on the board (the design is being closed)
  void computeArea();    // «Рассчитать область размещения»: round the components that can move
  void bringAll();       // «Перенести все компоненты в область размещения»
  void removeRouting();  // «Удалить имеющуюся разводку»
  void removePours();    // «Удалить заливку областей металлизации»
  void reject() override;  // while it runs: asked first

 signals:
  void areaChanged(const xr::BBox& area);
  void runningChanged(bool on);
  void shown(bool on);  // the window opened or closed
  void placed();        // a better placement is on the board
  void finished();
  void status(const QString& text);

 protected:
  void showEvent(QShowEvent* e) override;
  void hideEvent(QHideEvent* e) override;

 private:
  void refresh();       // the state of the board and the area: the message, the buttons
  void refreshNumbers();
  void take(const PlacementState& s);  // onto the board
  void ran();  // the thread is done
  void settle(const PlacementResult& r);
  void forget();  // another design

  Document* doc_;
  std::function<bool(std::shared_ptr<std::atomic<bool>>, QFutureWatcherBase*)> gate_;
  BBox area_;
  PlacementMeasure before_, now_;
  bool measured_ = false;   // before_ is
  int rounds_ = 0, movable_ = 0;
  std::uint64_t seed_ = 1;
  qint64 worked_ = 0;       // ms of the runs before this one
  QElapsedTimer clock_;
  std::shared_ptr<std::atomic<bool>> cancel_;
  QFutureWatcher<PlacementResult>* watcher_ = nullptr;
  std::shared_ptr<const Board> base_;     // as the run began, the routing off
  std::optional<EditSnapshot> undo_;
  bool own_ = false;  // the change of the board is ours

  QLabel* areaText_;
  QLabel* length_;
  QLabel* crossings_;
  QLabel* time_;
  QLabel* icon_;
  QLabel* message_;
  QCheckBox* turn_;
  QCheckBox* groups_;
  QPushButton* run_;
  QList<QPushButton*> actions_;
  QPushButton* close_;
  QTimer* tick_;
};

}  // namespace xr::gui
