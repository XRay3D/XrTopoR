#pragma once
// TopoR's «Восстановление данных»: the open design, while it has unsaved changes, is written now and then to a copy
// of its own beside the program's settings; a normal end of the work with it (saved, closed, another opened, the
// program quit) takes the copy away. Left by a crash, the copy is found when the design is opened next — newer than
// the file, it is offered instead.
//
// The copy is the file as «Сохранить» would write it (same format, its model file beside it), in a folder of its
// own for each design: recovery/<hash of the path>/copy/<file name>. The folder is locked by the editor that has the
// design open: a second editor with the same design neither writes nor offers its copy. A new copy is written into
// writing/ and takes the place of the one before whole (previous/ while it does): a failure leaves the older one.
// A crash's copy nobody was asked about (the design opened by an MCP client) is set aside in kept-<time>/ and offered
// when the user opens the design, whatever was saved since.

#include <QFuture>
#include <QObject>
#include <QString>
#include <QTimer>
#include <functional>
#include <memory>

class QLockFile;

namespace xr::gui {

class Document;

class Recovery : public QObject {
  Q_OBJECT
 public:
  explicit Recovery(Document* doc, QObject* parent = nullptr);
  ~Recovery() override;  // a normal end: the copy of the open design goes

  // The copy of `file` a session that ended abnormally left, newer than the file, or one set aside; empty: none — or
  // the design is open here, or in another editor. An older copy is removed (the file was saved since). Its folder
  // stays locked until the design is opened, or letGo().
  QString leftOver(const QString& file);
  void take(const QString& copy);  // the copy leftOver() gave is what is opened next: this session's from then on
  bool drop(const QString& copy);  // ... is not wanted: removed (false: it could not be)
  void letGo();                    // the design was not opened after all: what is left stays for the next time
  static QString folderOf(const QString& file);

  // While it says so (an object dragged: the board is between two states) no copy is made.
  void setBusy(std::function<bool()> busy) { busy_ = std::move(busy); }

  void writeNow();  // the copy written at once (when there is anything to write)
  bool writing() const { return writing_; }
  static constexpr int kIntervalMs = 60'000;
  static constexpr int kBusyMs = 2'000;  // busy: tried again after this

 signals:
  void written(const QString& copy);

 private:
  void follow();  // another design opened (or none): the copy of the one before goes, the new one's folder locked
  void tick();
  void finished();
  void removeCopy();
  void settle();  // what is in the folder just locked: the copy taken stays, another is set aside

  Document* doc_;
  QTimer timer_, retry_;
  QString folder_;                       // of the design open here
  std::unique_ptr<QLockFile> lock_;      // ... held while it is (none: another editor has it)
  std::unique_ptr<QLockFile> pending_;   // taken by leftOver() for the design about to open
  QString pendingFolder_;                // ... its folder
  QString taken_;                        // the folder of the copy being opened
  std::function<bool()> busy_;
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
