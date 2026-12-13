#include "gui/Recovery.h"

#include <QCryptographicHash>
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

}  // namespace

Recovery::Recovery(Document* doc, QObject* parent) : QObject(parent), doc_(doc) {
  connect(doc_, &Document::boardReplaced, this, &Recovery::follow);
  // Saved, or undone back to the file: nothing to recover.
  connect(doc_->undoStack(), &QUndoStack::cleanChanged, this, [this](bool clean) {
    if (clean) removeCopy();
  });
  connect(&timer_, &QTimer::timeout, this, &Recovery::tick);
  timer_.start(kIntervalMs);
  follow();
}

Recovery::~Recovery() {
  // (a write under way would leave a copy behind that looks like a crash's)
  write_.future.waitForFinished();
  if (!lock_) return;
  removeFiles(folder_);
  QDir(folder_ + "/" + kTmp).removeRecursively();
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

void Recovery::removeFiles(const QString& folder) {
  for (const QFileInfo& f : QDir(folder).entryInfoList(QDir::Files | QDir::Hidden))
    if (f.fileName() != kLock) QFile::remove(f.absoluteFilePath());
}

QString Recovery::leftOver(const QString& file) {
  const QString folder = folderOf(file);
  if (folder == folder_) return {};  // open here: the copy is this session's
  const QString copy = folder + "/" + copyName(file);
  if (!QFileInfo::exists(copy)) return {};
  pending_ = lockOf(folder);
  if (!pending_) return {};  // open in another editor
  if (QFileInfo(copy).lastModified() <= QFileInfo(file).lastModified()) {  // the file was saved after it
    removeFiles(folder);
    return {};
  }
  return copy;
}

void Recovery::drop(const QString& file) {
  const QString folder = folderOf(file);
  if (folder == folder_) removeCopy();
  else if (pending_ && QFileInfo(pending_->fileName()).absolutePath() == folder) removeFiles(folder);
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
  if (pending_ && QFileInfo(pending_->fileName()).absolutePath() == folder_) lock_ = std::move(pending_);
  else lock_ = lockOf(folder_);
  pending_.reset();
}

void Recovery::removeCopy() {
  ++generation_;
  if (lock_) removeFiles(folder_);
}

void Recovery::tick() {
  if (writing_ || !lock_ || !doc_->hasBoard() || doc_->undoStack()->isClean() || doc_->revision() == writtenRevision_) return;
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
  QDir(write_.tmp).removeRecursively();
  QDir().mkpath(write_.tmp);
  const std::string path = (write_.tmp + "/" + copyName(doc_->path())).toStdString();
  writing_ = true;
  write_.future = QtConcurrent::run([board, model, path] {
    if (!io::saveBoard(*board, path)) return false;
    return !model || bool(topo::saveTopology(*model, *board, topo::sidecarPath(path)));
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
  const QString tmp = write_.tmp;
  const bool wanted = write_.future.result() && write_.generation == generation_ && lock_ && tmp.startsWith(folder_ + "/");
  if (wanted) {
    // The copy replaced whole: a model file of a copy before does not outlive it.
    removeFiles(folder_);
    for (const QFileInfo& f : QDir(tmp).entryInfoList(QDir::Files | QDir::Hidden))
      QFile::rename(f.absoluteFilePath(), folder_ + "/" + f.fileName());
    writtenRevision_ = write_.revision;
  }
  QDir(tmp).removeRecursively();
  if (!tmp.startsWith(folder_ + "/")) QDir().rmdir(QFileInfo(tmp).absolutePath());  // a design closed meanwhile
  if (wanted) emit written(folder_ + "/" + copyName(doc_->path()));
}

}  // namespace xr::gui
