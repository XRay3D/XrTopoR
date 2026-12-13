#pragma once
// TopoR's «Восстановление данных»: the open design, while it has unsaved changes, is written now and then to a copy
// of its own beside the program's settings; a normal end of the work with it (saved, closed, another opened, the
// program quit) takes the copy away. Left by a crash, the copy is found when the design is opened next — newer than
// the file, it is offered instead.
//
// The copy is the file as «Сохранить» would write it (same format, its model file beside it), in a folder of its
// own for each design: recovery/<hash of the path>/<file name>. The folder is locked by the editor that has the
// design open: a second editor with the same design neither writes nor offers its copy.

#include <QFuture>
#include <QObject>
#include <QString>
#include <QTimer>
#include <memory>

class QLockFile;

namespace xr::gui {

class Document;

class Recovery : public QObject {
  Q_OBJECT
 public:
  explicit Recovery(Document* doc, QObject* parent = nullptr);
  ~Recovery() override;  // a normal end: the copy of the open design goes

  // The copy of `file` a session that ended abnormally left, newer than the file; empty: none — or the design is
  // open here, or in another editor. An older copy is removed (the file was saved since).
  QString leftOver(const QString& file);
  void drop(const QString& file);  // the copy of `file` is not wanted
  static QString folderOf(const QString& file);

  void writeNow();  // the copy written at once (when there is anything to write)
  bool writing() const { return writing_; }
  static constexpr int kIntervalMs = 60'000;

 signals:
  void written(const QString& copy);

 private:
  void follow();  // another design opened (or none): the copy of the one before goes, the new one's folder locked
  void tick();
  void finished();
  void removeCopy();
  static void removeFiles(const QString& folder);  // all but the lock

  Document* doc_;
  QTimer timer_;
  QString folder_;                       // of the design open here
  std::unique_ptr<QLockFile> lock_;      // ... held while it is (none: another editor has it)
  std::unique_ptr<QLockFile> pending_;   // taken by leftOver() for the design about to open
  quint64 writtenRevision_ = 0;          // the board as the copy has it
  quint64 generation_ = 0;               // a write begun before the copy was removed is thrown away
  bool writing_ = false;
  struct Write {
    QFuture<bool> future;
    QString tmp;  // the folder it writes in, moved over the copy when done
    quint64 revision = 0, generation = 0;
  } write_;
};

}  // namespace xr::gui
