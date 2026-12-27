#include "gui/AutoplaceWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QShowEvent>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrent>
#include <mutex>

#include "core/ZoneFill.h"
#include "gui/Units.h"

namespace xr::gui {

AutoplaceWindow::AutoplaceWindow(Document* doc, QWidget* parent) : QDialog(parent), doc_(doc) {
  setWindowTitle(tr("Автоматическое размещение"));
  setModal(false);
  auto* v = new QVBoxLayout(this);
  auto* head = new QLabel(tr("Автоматическая расстановка компонентов в области размещения с минимизацией длины связей"));
  head->setWordWrap(true);
  v->addWidget(head);

  auto* numbers = new QFormLayout;
  length_ = new QLabel;
  crossings_ = new QLabel;
  time_ = new QLabel;
  length_->setObjectName("length");
  crossings_->setObjectName("crossings");
  time_->setObjectName("time");
  numbers->addRow(tr("Длина связей:"), length_);
  numbers->addRow(tr("Пересечения связей:"), crossings_);
  numbers->addRow(tr("Время работы:"), time_);
  v->addLayout(numbers);

  turn_ = new QCheckBox(tr("Поворачивать компоненты"));
  turn_->setToolTip(tr("На 90, 180 и 270° от угла, под которым компонент стоит"));
  groups_ = new QCheckBox(tr("Группировать обвязку микросхем"));
  groups_->setToolTip(tr("Развязывающие конденсаторы и другие двухконтактные компоненты ставятся у выводов своей микросхемы"));
  turn_->setChecked(true);
  groups_->setChecked(true);
  v->addWidget(turn_);
  v->addWidget(groups_);

  areaText_ = new QLabel;
  areaText_->setObjectName("area");
  areaText_->setWordWrap(true);
  v->addWidget(areaText_);
  auto action = [&](const QString& text, void (AutoplaceWindow::*fn)()) {
    auto* b = new QPushButton(text);
    b->setAutoDefault(false);
    connect(b, &QPushButton::clicked, this, fn);
    v->addWidget(b);
    actions_ << b;
  };
  action(tr("Рассчитать область размещения"), &AutoplaceWindow::computeArea);
  action(tr("Перенести все компоненты в область размещения"), &AutoplaceWindow::bringAll);
  action(tr("Удалить имеющуюся разводку"), &AutoplaceWindow::removeRouting);
  action(tr("Удалить заливку областей металлизации"), &AutoplaceWindow::removePours);

  auto* row = new QHBoxLayout;
  icon_ = new QLabel;
  message_ = new QLabel;
  message_->setObjectName("message");
  message_->setWordWrap(true);
  row->addWidget(icon_, 0, Qt::AlignTop);
  row->addWidget(message_, 1);
  v->addLayout(row);
  v->addStretch(1);

  auto* buttons = new QHBoxLayout;
  run_ = new QPushButton(tr("Запустить"));
  run_->setObjectName("run");
  run_->setDefault(true);
  close_ = new QPushButton(tr("Закрыть"));
  close_->setAutoDefault(false);
  buttons->addStretch(1);
  buttons->addWidget(run_);
  buttons->addWidget(close_);
  v->addLayout(buttons);
  connect(run_, &QPushButton::clicked, this, [this] { running() ? stop() : void(start()); });
  connect(close_, &QPushButton::clicked, this, &AutoplaceWindow::reject);

  tick_ = new QTimer(this);
  tick_->setInterval(500);
  connect(tick_, &QTimer::timeout, this, &AutoplaceWindow::refresh);
  connect(doc_, &Document::boardReplaced, this, &AutoplaceWindow::forget);
  connect(doc_, &Document::boardChanged, this, [this] {
    if (own_ || running() || !isVisible()) return;
    measured_ = false;  // (undone, or edited: counted anew from what there is)
    refresh();
  });
  connect(doc_, &Document::unitChanged, this, &AutoplaceWindow::refresh);
  refresh();
}

AutoplaceWindow::~AutoplaceWindow() {
  if (cancel_) cancel_->store(true);
  if (watcher_) {
    watcher_->disconnect(this);
    watcher_->waitForFinished();
  }
}

void AutoplaceWindow::showEvent(QShowEvent* e) {
  QDialog::showEvent(e);
  if (!area_.valid() && doc_->hasBoard()) area_ = placementArea(*doc_->board());
  measured_ = running();  // (the board may have changed since it was closed)
  refresh();
  emit shown(true);
  emit areaChanged(area_);
}

void AutoplaceWindow::hideEvent(QHideEvent* e) {
  QDialog::hideEvent(e);
  if (!e->spontaneous()) emit shown(false);
}

void AutoplaceWindow::reject() {
  if (running()) {
    if (QMessageBox::question(this, windowTitle(), tr("Прервать размещение?")) != QMessageBox::Yes) return;
    stop();
  }
  hide();
}

void AutoplaceWindow::forget() {
  if (cancel_) cancel_->store(true);  // (what it still finds is of the old board: dropped)
  base_.reset();
  undo_.reset();
  area_ = {};
  measured_ = false;
  before_ = now_ = {};
  rounds_ = movable_ = 0;
  worked_ = 0;
  if (doc_->hasBoard() && isVisible()) area_ = placementArea(*doc_->board());
  refresh();
  emit areaChanged(area_);
}

void AutoplaceWindow::setOptions(bool turn, bool groups) {
  turn_->setChecked(turn);
  groups_->setChecked(groups);
}

void AutoplaceWindow::setArea(const BBox& area) {
  if (running()) return;
  area_ = area;
  measured_ = false;
  refresh();
  emit areaChanged(area_);
}

QString AutoplaceWindow::message() const { return message_->text(); }

void AutoplaceWindow::refresh() {
  const bool open = doc_->hasBoard();
  QStyle::StandardPixmap sign = QStyle::SP_MessageBoxInformation;
  QString text;
  bool can = false;
  if (running()) {
    text = tr("Автоматическое размещение будет продолжаться, пока не будет остановлено");
    if (now_.faults > 0 && worked_ + clock_.elapsed() > 2000) {
      text = tr("Компонентов без места по правилам: %1 (мала область или велики зазоры)").arg(now_.faults);
      sign = QStyle::SP_MessageBoxWarning;
    }
  } else if (open) {
    const Board& b = *doc_->board();
    using S = PlacementResult::Status;
    S why = S::NoneInArea;
    movable_ = area_.valid() ? int(placementMovable(b, area_, &why).size()) : 0;
    can = why == S::Ok;
    sign = QStyle::SP_MessageBoxCritical;
    switch (why) {
      case S::NoNets: text = tr("Авторазмещение не может быть запущено. Отсутствуют цепи"); break;
      case S::NoneInArea: text = tr("В области размещения нет ни одного компонента"); break;
      case S::LockedInArea: text = tr("В области размещения зафиксированы все компоненты"); break;
      case S::AllLocked: text = tr("Все компоненты на плате зафиксированы"); break;
      case S::Ok:
        if (measured_ && rounds_ > 0 && now_.faults > 0) {
          text = tr("Компонентов без места по правилам: %1 (мала область или велики зазоры)").arg(now_.faults);
          sign = QStyle::SP_MessageBoxWarning;
        } else if (!b.tracks.empty() || !b.vias.empty()) {
          text = tr("При запуске вся имеющаяся разводка будет удалена");
          sign = QStyle::SP_MessageBoxWarning;
        } else if (measured_ && rounds_ > 0 && now_.length == before_.length && now_.crossings == before_.crossings) {
          text = tr("Размещения лучше исходного не найдено");
          sign = QStyle::SP_MessageBoxInformation;
        }
        break;
    }
    if (can && !measured_) {
      now_ = measurePlacement(b, area_);
      before_ = now_;
      rounds_ = 0;
      worked_ = 0;
      measured_ = true;
    }
  }
  message_->setText(text);
  icon_->setPixmap(text.isEmpty() ? QPixmap() : style()->standardIcon(sign).pixmap(16, 16));
  run_->setEnabled(running() || can);
  run_->setText(running() ? tr("Остановить") : rounds_ > 0 ? tr("Продолжить") : tr("Запустить"));
  turn_->setEnabled(!running());
  groups_->setEnabled(!running());
  for (QPushButton* b : actions_) b->setEnabled(open && !running());
  if (open && !running()) {
    const Board& b = *doc_->board();
    actions_[1]->setEnabled(area_.valid());
    actions_[2]->setEnabled(!b.tracks.empty() || !b.vias.empty());
    actions_[3]->setEnabled(r::any_of(b.zones, [](const Zone& z) { return !z.filled.empty() && !z.alwaysCopper(); }));
  }
  const Unit u = doc_->unit();
  areaText_->setText(area_.valid() ? tr("Область размещения: размеры: %1 x %2 [%3]").arg(formatLength(area_.width(), u, 2), formatLength(area_.height(), u, 2), unitName(u))
                                   : tr("Область размещения: не задана (задать - левая кнопка мыши)"));
  refreshNumbers();
}

void AutoplaceWindow::refreshNumbers() {
  const Unit u = doc_->unit();
  auto len = [&](double nm) { return formatLength(nm, u, 1); };
  if (!measured_) {
    length_->clear(), crossings_->clear(), time_->clear();
    return;
  }
  const double less = now_.length - before_.length;
  const QString change = std::abs(less) < 1e4 ? QString() : QString(" (%1%2)").arg(less > 0 ? "+" : "−", len(std::abs(less)));
  length_->setText(len(now_.length) + " " + unitName(u) + change);
  const int fewer = now_.crossings - before_.crossings;
  crossings_->setText(QString::number(now_.crossings) + (fewer ? QString(" (%1%2)").arg(fewer > 0 ? "+" : "−").arg(std::abs(fewer)) : QString()));
  const qint64 s = (worked_ + (running() ? clock_.elapsed() : 0)) / 1000;
  time_->setText(QString("%1:%2:%3").arg(s / 3600, 2, 10, QChar('0')).arg(s / 60 % 60, 2, 10, QChar('0')).arg(s % 60, 2, 10, QChar('0')));
  if (running())
    emit status(tr("Авторазмещение: исходная длина %1/ текущая длина %2 %3").arg(len(before_.length), len(now_.length), unitName(u)));
}

void AutoplaceWindow::computeArea() {
  if (running() || !doc_->hasBoard()) return;
  const Board& b = *doc_->board();
  BBox box;
  for (int c = 0; c < int(b.components.size()); ++c)
    if (!b.components[size_t(c)].locked) box.add(componentBody(b, c));
  if (!box.valid()) {
    message_->setText(tr("Невозможно рассчитать область размещения, пока все компоненты зафиксированы"));
    icon_->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxCritical).pixmap(16, 16));
    return;
  }
  setArea(box);
}

void AutoplaceWindow::bringAll() {
  if (running() || !doc_->hasBoard() || !area_.valid()) return;
  auto before = doc_->beginEdit();
  const int n = bringIntoArea(*doc_->board(), area_);
  if (n) doc_->commitEdit(before, tr("Перенести все компоненты в область размещения"));
  emit status(tr("Перенесено компонентов: %1").arg(n));
}

void AutoplaceWindow::removeRouting() {
  if (running() || !doc_->hasBoard()) return;
  auto before = doc_->beginEdit();
  Board& b = *doc_->board();
  b.tracks.clear(), b.vias.clear(), b.zips.clear(), b.serpents.clear();
  doc_->clearSelection();
  doc_->commitEdit(before, tr("Удалить разводку"));
}

void AutoplaceWindow::removePours() {
  if (running() || !doc_->hasBoard()) return;
  auto before = doc_->beginEdit();
  clearZoneFills(*doc_->board());
  doc_->commitEdit(before, tr("Удалить заливку областей металлизации"));
}

bool AutoplaceWindow::start(double seconds) {
  if (running() || !doc_->hasBoard()) return false;
  refresh();
  if (!run_->isEnabled()) return false;
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  auto* watcher = new QFutureWatcher<PlacementResult>(this);
  if (gate_ && !gate_(cancel, watcher)) {
    delete watcher;
    return false;
  }
  cancel_ = cancel;
  undo_ = doc_->beginEdit();
  doc_->clearSelection();
  own_ = true;
  removeRoutingAndPours(*doc_->board());
  doc_->invalidate();
  emit doc_->boardChanged();
  own_ = false;
  base_ = std::make_shared<const Board>(*doc_->board());
  PlacementOptions o;
  o.area = area_;
  o.turn = turn_->isChecked();
  o.groups = groups_->isChecked();
  o.seed = seed_++;
  o.seconds = seconds;
  // The placer leaves its latest best here and posts one call to show it while none is waiting.
  struct Latest {
    std::mutex m;
    PlacementState state;
    bool posted = false;
  };
  auto latest = std::make_shared<Latest>();
  QPointer<AutoplaceWindow> self(this);
  auto base = base_;
  watcher_ = watcher;
  clock_.start();
  tick_->start();
  connect(watcher, &QFutureWatcherBase::finished, this, &AutoplaceWindow::ran);
  refresh();
  emit runningChanged(true);
  watcher->setFuture(QtConcurrent::run([self, base, o, cancel, latest]() mutable {
    o.cancel = cancel.get();
    o.progress = [&](const PlacementState& s) {
      {
        std::lock_guard lock(latest->m);
        latest->state = s;
        if (std::exchange(latest->posted, true)) return;
      }
      QMetaObject::invokeMethod(qApp, [self, base, latest] {
        PlacementState now;
        {
          std::lock_guard lock(latest->m);
          now = latest->state;
          latest->posted = false;
        }
        if (self && self->running() && self->base_ == base) self->take(now);
      }, Qt::QueuedConnection);
    };
    return placeComponents(*base, o);
  }));
  return true;
}

void AutoplaceWindow::stop() {
  if (cancel_) cancel_->store(true);
}

void AutoplaceWindow::finishNow() {
  if (!running()) return;
  stop();
  watcher_->waitForFinished();
  ran();
}

void AutoplaceWindow::ran() {
  if (!watcher_) return;
  QFutureWatcher<PlacementResult>* watcher = std::exchange(watcher_, nullptr);
  watcher->disconnect(this);
  watcher->deleteLater();
  tick_->stop();
  worked_ += clock_.elapsed();
  if (base_) settle(watcher->result());  // (none: the design is another by now)
  refresh();
  emit runningChanged(false);
  emit finished();
}

void AutoplaceWindow::take(const PlacementState& s) {
  Board& b = *doc_->board();
  now_ = s.measure;
  const bool moved = placementOf(b).pos != s.poses.pos || placementOf(b).angle != s.poses.angle;
  if (moved) {
    // (From where they stood as it began: a drawing turned again and again would gather the rounding.)
    b.components = base_->components;
    b.pads = base_->pads;
    b.texts = base_->texts;
    applyPlacement(b, s.poses);
    own_ = true;
    doc_->invalidate();
    emit doc_->boardChanged();
    own_ = false;
    emit placed();
  }
  refreshNumbers();
}

void AutoplaceWindow::settle(const PlacementResult& r) {
  take(r.best);
  rounds_ += std::max(1, r.best.round);
  own_ = true;
  doc_->commitEdit(*undo_, tr("Автоматическое размещение"));
  own_ = false;
  undo_.reset();
  base_.reset();
  emit placed();
  const Unit u = doc_->unit();
  const QString text = tr("Длина связей: %1 → %2 %3, пересечений: %4 → %5")
                           .arg(formatLength(before_.length, u, 1), formatLength(now_.length, u, 1), unitName(u))
                           .arg(before_.crossings)
                           .arg(now_.crossings);
  doc_->addLog({LogMessage::Kind::Info, tr("Автоматическое размещение"), text});
  if (now_.faults > 0)
    doc_->addLog({LogMessage::Kind::Warning, tr("Автоматическое размещение"),
                  tr("Компонентов без места по правилам: %1 (мала область или велики зазоры)").arg(now_.faults)});
  emit status(text);
}

}  // namespace xr::gui
