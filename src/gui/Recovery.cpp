#include "gui/Recovery.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLockFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUndoStack>
#include <QtConcurrent/QtConcurrentRun>

#include "gui/Document.h"
#include "io/BoardIO.h"
#include "topo/Sidecar.h"
#include "topo/Topology.h"

namespace xr::gui {

namespace {

const QString kLock = QStringLiteral("lock");
const QString kTmp = QStringLiteral("writing");
const QString kCopy = QStringLiteral("copy");
const QString kPrevious = QStringLiteral("previous");
const QString kKept = QStringLiteral("kept-");

// The copy's name: the file's own, so its format is the file's (a format the editor does not write: .fst beside it).
QString copyName(const QString& file) {
  const QString name = QFileInfo(file).fileName();
  return io::detectFormat(name.toStdString()) == io::Format::Unknown ? name + ".fst" : name;
}

std::unique_ptr<QLockFile> lockOf(const QString& folder) {
  QDir().mkpath(folder);
  auto lock = std::make_unique<QLockFile>(folder + "/" + kLock);
  if (!lock->tryLock(0)) return nullptr;  // (a lock of an editor that is gone is stale, and taken over)
  return lock;
}

bool removeFolder(const QString& f) { return !QFileInfo::exists(f) || QDir(f).removeRecursively(); }

// Stopped between the copy before put away and the new one put in its place: the one before is the copy.
void restorePrevious(const QString& folder) {
  const QString copy = folder + "/" + kCopy, previous = folder + "/" + kPrevious;
  if (!QFileInfo::exists(previous)) return;
  if (QFileInfo::exists(copy)) removeFolder(previous);
  else QDir().rename(previous, copy);
}

bool newer(const QString& copy, const QString& file) { return QFileInfo(copy).lastModified() > QFileInfo(file).lastModified(); }

}  // namespace

Recovery::Recovery(Document* doc, QObject* parent) : QObject(parent), doc_(doc) {
  connect(doc_, &Document::boardReplaced, this, &Recovery::follow);
  // «Сохранить как», the open file renamed: the copy goes by the new path.
  connect(doc_, &Document::pathChanged, this, [this] {
    follow();
    if (!doc_->undoStack()->isClean()) writtenRevision_ = ~quint64(0);  // (nothing of it is copied there yet)
  });
  // Saved, or undone back to the file: nothing to recover.
  connect(doc_->undoStack(), &QUndoStack::cleanChanged, this, [this](bool clean) {
    if (clean) removeCopy();
  });
  connect(&timer_, &QTimer::timeout, this, &Recovery::tick);
  timer_.start(kIntervalMs);
  retry_.setSingleShot(true);
  connect(&retry_, &QTimer::timeout, this, &Recovery::tick);
  follow();
}

Recovery::~Recovery() {
  // (a write under way would leave a copy behind that looks like a crash's)
  write_.future.waitForFinished();
  letGo();
  if (!lock_) return;
  removeCopy();
  removeFolder(folder_ + "/" + kTmp);
  lock_.reset();
  QDir().rmdir(folder_);
}

QString Recovery::folderOf(const QString& file) {
  // Beside the program's settings (the tests' settings are their own: so is their recovery); settings in the registry:
  // the program's local data.
  const QSettings settings;
  QString root = QFileInfo(settings.fileName()).absolutePath() + "/recovery";
#ifdef Q_OS_WIN
  if (settings.format() == QSettings::NativeFormat)
    root = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/recovery";
#endif
  const QByteArray key = QCryptographicHash::hash(QFileInfo(file).absoluteFilePath().toUtf8(), QCryptographicHash::Sha1);
  return root + "/" + QString::fromLatin1(key.toHex().left(16));
}

QString Recovery::leftOver(const QString& file) {
  const QString folder = folderOf(file);
  if (folder == folder_ || !QFileInfo::exists(folder)) return {};  // open here: the copy is this session's
  if (!pending_ || pendingFolder_ != folder) {
    letGo();
    pending_ = lockOf(folder);
    if (!pending_) return {};  // open in another editor
    pendingFolder_ = folder;
  }
  taken_.clear();
  restorePrevious(folder);
  const QString name = "/" + copyName(file), copy = folder + "/" + kCopy;
  if (QFileInfo::exists(copy + name)) {
    if (newer(copy + name, file)) return copy + name;
    removeFolder(copy);  // the file was saved after it
  }
  for (const QString& kept : QDir(folder).entryList({kKept + "*"}, QDir::Dirs, QDir::Name | QDir::Reversed))
    if (const QString f = folder + "/" + kept + name; QFileInfo::exists(f)) return f;
  return {};
}

void Recovery::take(const QString& copy) { taken_ = QFileInfo(copy).absolutePath(); }

bool Recovery::drop(const QString& copy) {
  const QString folder = QFileInfo(copy).absolutePath();
  return pending_ && folder.startsWith(pendingFolder_ + "/") && removeFolder(folder);
}

void Recovery::letGo() {
  taken_.clear();
  if (!pending_) return;
  pending_.reset();
  QDir().rmdir(pendingFolder_);  // (when nothing is left there)
}

void Recovery::follow() {
  const QString folder = doc_->hasBoard() && !doc_->path().isEmpty() ? folderOf(doc_->path()) : QString();
  writtenRevision_ = doc_->revision();  // the design as opened is its file
  if (folder == folder_) return;
  if (lock_) {  // the design before: its work ended normally (kept, or let go when asked)
    removeCopy();
    lock_.reset();
    QDir().rmdir(folder_);
  }
  ++generation_;
  folder_ = folder;
  if (folder_.isEmpty()) return;
  if (pending_ && pendingFolder_ == folder_) lock_ = std::move(pending_);
  else lock_ = lockOf(folder_);
  if (lock_) settle();
  letGo();
}

void Recovery::settle() {
  restorePrevious(folder_);
  const QString copy = folder_ + "/" + kCopy;
  if (taken_ == copy) return;
  if (QFileInfo::exists(copy)) {
    // Nobody was asked about it: it stays for the user, unless the file was saved after it.
    const QString kept = folder_ + "/" + kKept + QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz");
    const bool gone = newer(copy + "/" + copyName(doc_->path()), doc_->path()) ? QDir().rename(copy, kept) : removeFolder(copy);
    if (!gone) return lock_.reset();  // not to be written over: this session keeps no copy
  }
  if (taken_.startsWith(folder_ + "/") && QDir().rename(taken_, copy))
    writtenRevision_ = ~quint64(0);  // (older than the file, it may be: written anew at the next tick)
}

void Recovery::removeCopy() {
  ++generation_;
  if (!lock_) return;
  removeFolder(folder_ + "/" + kCopy);
  removeFolder(folder_ + "/" + kPrevious);
}

void Recovery::tick() {
  if (writing_ || !lock_ || !doc_->hasBoard() || doc_->undoStack()->isClean() || doc_->revision() == writtenRevision_) return;
  if (busy_ && busy_()) return retry_.start(kBusyMs);
  writeNow();
}

void Recovery::writeNow() {
  if (writing_ || !lock_ || !doc_->hasBoard() || doc_->undoStack()->isClean()) return;
  // Copies of the board and of its model (when it is the board's: else it is built anew from the tracks on recovery)
  // written in the background.
  auto board = std::make_shared<const Board>(*doc_->board());
  std::shared_ptr<topo::Topology> model;
  if (doc_->topologyFresh()) model = std::make_shared<topo::Topology>(doc_->topology());
  write_.tmp = folder_ + "/" + kTmp;
  write_.revision = doc_->revision();
  write_.generation = generation_;
  removeFolder(write_.tmp);
  QDir().mkpath(write_.tmp);
  const std::string path = (write_.tmp + "/" + copyName(doc_->path())).toStdString();
  writing_ = true;
  write_.future = QtConcurrent::run([board, model, path] {
    try {
      if (!io::saveBoard(*board, path)) return false;
      // (a model that is not of this very board — an edit under way — would be taken for its own on recovery)
      if (!model || model->boardHash != topo::boardHashOf(*board)) return true;
      return bool(topo::saveTopology(*model, *board, topo::sidecarPath(path)));
    } catch (const std::exception&) {
      return false;
    }
  });
  auto* watcher = new QFutureWatcher<bool>(this);
  connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher] {
    watcher->deleteLater();
    finished();
  });
  watcher->setFuture(write_.future);
}

void Recovery::finished() {
  writing_ = false;
  const QString tmp = write_.tmp, copy = folder_ + "/" + kCopy, previous = folder_ + "/" + kPrevious;
  bool done = write_.future.result() && write_.generation == generation_ && lock_ && tmp.startsWith(folder_ + "/");
  if (done) {
    // The copy replaced whole; when that fails the one before stays, and the next tick tries again.
    const bool had = QFileInfo::exists(copy);
    done = removeFolder(previous) && (!had || QDir().rename(copy, previous));
    if (done && !QDir().rename(tmp, copy)) {
      done = false;
      if (had) QDir().rename(previous, copy);
    }
    if (done) {
      removeFolder(previous);
      writtenRevision_ = write_.revision;
    }
  }
  removeFolder(tmp);
  if (!tmp.startsWith(folder_ + "/")) QDir().rmdir(QFileInfo(tmp).absolutePath());  // a design closed meanwhile
  if (done) emit written(copy + "/" + copyName(doc_->path()));
}

}  // namespace xr::gui
